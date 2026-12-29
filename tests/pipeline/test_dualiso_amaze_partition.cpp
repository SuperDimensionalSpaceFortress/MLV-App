/*!
 * \file test_dualiso_amaze_partition.cpp
 * \brief DUALISO-AMAZE-CHUNK-PARTITION-DETERMINISM-1: the CPU Dual-ISO AMaZE
 *        reconstruction must not depend on how many row chunks (threads) it runs on.
 *
 * amaze_interpolate (src/mlv/llrawproc/dualiso.c) used to split the squeezed frame
 * into `threads` horizontal chunks with one AMaZE worker per chunk. AMaZE fills the
 * 16-row tile border above and below its window by reflection
 * (src/debayer/amaze_demosaic.c, "fill borders") and its Nyquist smoothing updates in
 * place, so a result depends on where its tile starts: the rows near every seam came
 * out partition dependent (DUALISO-GPU-AMAZE-INTERP-EXPORT-1 r1 T5: 861 pixels between
 * threads=1 and threads=4). A bit-exact GPU port needs one CPU answer, so every
 * partition must give the bytes threads=1 gives. The workers now share the tiles of one
 * full-frame grid (amazeinfo_t tile_first / tile_stride).
 *
 * Scope: the AMaZE partition (the `threads` argument) and, from r2, the OpenMP team:
 * the squeeze copy before AMaZE raced on the squeezed rows the last dark rows and the
 * first bright rows share (hosted CI: 1299 px at team 16), so it now writes each of
 * them from the last row in row order only. DualIsoPipeline.
 * Full20OutputIsByteIdenticalAcrossPartitionTeams pins the team on the fixture clips.
 */

#include "../common/minitest.h"
#include "mlv_pipeline_fixture.h"

#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/llrawproc/dualiso.h"
extern "C" {
#include "../../src/debayer/debayer.h"
#include "../../src/debayer/wb_conversion.h"
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <omp.h>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QString>

namespace {

class AmazePartitionOmpScope
{
public:
    explicit AmazePartitionOmpScope(int threads)
        : previous_(omp_get_max_threads())
    {
        omp_set_num_threads(threads);
    }
    ~AmazePartitionOmpScope() { omp_set_num_threads(previous_); }

private:
    int previous_;
};

struct raw_info amaze_partition_synthetic_raw_info(int width, int height)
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

// The oracle closed form (tools/gpu/oracle/vectors/README.txt): gradient plus a
// diagonal sine texture, is_bright {1,1,0,0}, the dark field at 1/8 of the span.
// A fine checker term near the seams' rows gives AMaZE's Nyquist and
// diagonal stages something to resolve.
std::vector<uint16_t> amaze_partition_synthetic_frame(const struct raw_info & raw)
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
            const double fine = ((x / 3 + y / 5) & 1) ? 0.04 : -0.04;
            const double s = std::min(1.0, std::max(0.0, grad + tex + fine));
            const double v = kIsBright[y & 3] ? black + s * span : black + s * (span / 8.0);
            const double p = std::min(static_cast<double>(white),
                                      std::max(static_cast<double>(black), std::floor(v + 0.5)));
            frame[static_cast<size_t>(y) * static_cast<size_t>(raw.width) + static_cast<size_t>(x)] =
                static_cast<uint16_t>(p);
        }
    }
    return frame;
}

bool amaze_partition_run(const struct raw_info & raw,
                         const std::vector<uint16_t> & source,
                         int threads,
                         int iso2,
                         std::vector<uint16_t> * out,
                         double * elapsed_ms = nullptr)
{
    *out = source;
    dualiso_full20bit_scratch_t scratch = {};
    int iso_pattern = 0;
    int auto_correction = -1;
    double ev_correction = 1.0;
    int black_delta = -1;
    const auto start = std::chrono::steady_clock::now();
    const int rc = diso_get_full20bit(raw,
                                      out->data(),
                                      0,
                                      100,
                                      iso2,
                                      &iso_pattern,
                                      &auto_correction,
                                      &ev_correction,
                                      &black_delta,
                                      DISOI_AMAZE,
                                      1,   /* use_alias_map */
                                      1,   /* use_fullres */
                                      CS_OFF,
                                      0,   /* playback_preview_scale_factor */
                                      threads,
                                      &scratch);
    if (elapsed_ms)
        *elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    free_dualiso_full20bit_scratch(&scratch);
    return rc == 1;
}

size_t amaze_partition_count_differing(const std::vector<uint16_t> & a, const std::vector<uint16_t> & b)
{
    size_t n = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); i++)
        if (a[i] != b[i]) n++;
    return n;
}

void amaze_partition_assert_independent(int w, int h, const int * partitions, int partition_count)
{
    AmazePartitionOmpScope omp_scope(1);
    const struct raw_info raw = amaze_partition_synthetic_raw_info(w, h);
    const std::vector<uint16_t> source = amaze_partition_synthetic_frame(raw);
    std::vector<uint16_t> reference;
    ASSERT_TRUE(amaze_partition_run(raw, source, 1, 800, &reference));
    ASSERT_EQ(source.size(), reference.size());
    ASSERT_TRUE(reference != source);  // the reconstruction ran and changed the frame
    size_t total_differing = 0;
    for (int i = 0; i < partition_count; i++)
    {
        std::vector<uint16_t> out;
        ASSERT_TRUE(amaze_partition_run(raw, source, partitions[i], 800, &out));
        ASSERT_EQ(reference.size(), out.size());
        const size_t differing = amaze_partition_count_differing(reference, out);
        std::fprintf(stderr, "[amaze-partition] w=%d h=%d threads=%d differing_vs_threads1=%zu\n",
                     w, h, partitions[i], differing);
        total_differing += differing;
    }
    ASSERT_EQ(static_cast<size_t>(0), total_differing);
}

// r6 (sol r5 AMAZE-TILE-SHARE-FIRST-RANGE-REFUSE-1): direct demosaic() calls with
// output planes preset to -1, so a tile the selector skipped stays visibly -1.
struct AmazeTilePlanes
{
    int w;
    int h;
    std::vector<float> raw;
    std::vector<float> red;
    std::vector<float> green;
    std::vector<float> blue;
    std::vector<float *> raw_rows;
    std::vector<float *> red_rows;
    std::vector<float *> green_rows;
    std::vector<float *> blue_rows;

    AmazeTilePlanes(int width, int height)
        : w(width), h(height),
          raw(static_cast<size_t>(width) * static_cast<size_t>(height)),
          red(raw.size(), -1.0f), green(raw.size(), -1.0f), blue(raw.size(), -1.0f),
          raw_rows(height), red_rows(height), green_rows(height), blue_rows(height)
    {
        const double pi = 3.14159265358979323846;
        for (int y = 0; y < h; y++)
        {
            for (int x = 0; x < w; x++)
            {
                const double s = 0.5 + 0.3 * std::sin(x * (2.0 * pi / 37.0) + y * (2.0 * pi / 53.0))
                               + (((x / 3 + y / 5) & 1) ? 0.05 : -0.05);
                const double cfa_gain = ((y & 1) == 0 && (x & 1) == 0) ? 0.7 : (((y & 1) && (x & 1)) ? 0.5 : 1.0);
                raw[static_cast<size_t>(y) * w + x] = static_cast<float>(std::floor(1000.0 + 50000.0 * s * cfa_gain));
            }
            raw_rows[y] = &raw[static_cast<size_t>(y) * w];
            red_rows[y] = &red[static_cast<size_t>(y) * w];
            green_rows[y] = &green[static_cast<size_t>(y) * w];
            blue_rows[y] = &blue[static_cast<size_t>(y) * w];
        }
    }

    int run(int tile_first, int tile_stride)
    {
        amazeinfo_t info = {};
        info.rawData = raw_rows.data();
        info.red = red_rows.data();
        info.green = green_rows.data();
        info.blue = blue_rows.data();
        info.winx = 0;
        info.winy = 0;
        info.winw = w;
        info.winh = h;
        info.cfa = 0;
        info.blacklevel = 0;
        info.tile_first = tile_first;
        info.tile_stride = tile_stride;
        return demosaic(&info);
    }

    void reset_outputs()
    {
        std::fill(red.begin(), red.end(), -1.0f);
        std::fill(green.begin(), green.end(), -1.0f);
        std::fill(blue.begin(), blue.end(), -1.0f);
    }

    size_t untouched() const
    {
        size_t n = 0;
        for (size_t i = 0; i < red.size(); i++)
            if (red[i] == -1.0f && green[i] == -1.0f && blue[i] == -1.0f) n++;
        return n;
    }

    bool same_bytes(const AmazeTilePlanes & o) const
    {
        const size_t bytes = red.size() * sizeof(float);
        return std::memcmp(red.data(), o.red.data(), bytes) == 0
            && std::memcmp(green.data(), o.green.data(), bytes) == 0
            && std::memcmp(blue.data(), o.blue.data(), bytes) == 0;
    }
};

} // namespace

// debayer.h documents tile_first=F, tile_stride=S as tiles F, F+S, F+2S, ... The 512x512
// window has a 5x5 = 25 tile grid. F >= S used to select no tile (tile_index % S == F
// never holds) and still return success with the output untouched. Each F >= S share
// must compute its tiles, and together with shares that cover the rest the bytes must
// equal one select-all call.
TEST(DualIsoAmazePartition, TileShareFirstAtOrBeyondStrideComputesDocumentedTiles)
{
    const int w = 512;
    const int h = 512;
    AmazeTilePlanes reference(w, h);
    ASSERT_EQ(1, reference.run(0, 0));
    std::fprintf(stderr, "[amaze-tile-share] reference untouched=%zu of %zu\n",
                 reference.untouched(), reference.red.size());
    ASSERT_EQ(static_cast<size_t>(0), reference.untouched());

    // {F >= S share, cover}: F=2,S=2 is tiles 2,4,..,24; tile 0 (F=0,S=25) and the odd
    // tiles (F=1,S=2) complete the grid. F=3,S=2 is tiles 3,5,..,23; tile 1 (F=1,S=25)
    // and the even tiles (F=0,S=2) complete it.
    struct Case { int first; int stride; int cover_a_first; int cover_a_stride; int cover_b_first; int cover_b_stride; };
    static const Case kCases[] = { { 2, 2, 0, 25, 1, 2 }, { 3, 2, 1, 25, 0, 2 } };
    for (const Case & c : kCases)
    {
        AmazeTilePlanes share(w, h);
        const size_t before = share.untouched();
        ASSERT_EQ(1, share.run(c.first, c.stride));
        const size_t after_share = share.untouched();
        std::fprintf(stderr, "[amaze-tile-share] F=%d S=%d computed=%zu untouched=%zu\n",
                     c.first, c.stride, before - after_share, after_share);
        ASSERT_TRUE(after_share < before);
        ASSERT_EQ(1, share.run(c.cover_a_first, c.cover_a_stride));
        ASSERT_EQ(1, share.run(c.cover_b_first, c.cover_b_stride));
        std::fprintf(stderr, "[amaze-tile-share] F=%d S=%d + covers untouched=%zu same_as_select_all=%d\n",
                     c.first, c.stride, share.untouched(), share.same_bytes(reference) ? 1 : 0);
        ASSERT_EQ(static_cast<size_t>(0), share.untouched());
        ASSERT_TRUE(share.same_bytes(reference));
    }

    // A share that names no tile of the 25-tile grid writes nothing and must fail, never
    // report success over the untouched output.
    static const int kEmpty[][2] = { { 25, 2 }, { 100, 3 }, { 2147483647, 2 } };
    for (const auto & e : kEmpty)
    {
        AmazeTilePlanes empty(w, h);
        const int rc = empty.run(e[0], e[1]);
        std::fprintf(stderr, "[amaze-tile-share] empty F=%d S=%d rc=%d untouched=%zu\n",
                     e[0], e[1], rc, empty.untouched());
        ASSERT_EQ(0, rc);
        ASSERT_EQ(empty.red.size(), empty.untouched());
    }
}

// Differential oracle: over generated (tile_first, tile_stride) pairs, including
// negative and INT_MIN/INT_MAX values, the tiles demosaic computes are exactly the
// documented sequence F, F+S, F+2S, ... enumerated independently (S <= 1: every tile),
// and the return value is 1 iff that sequence names a tile of the grid. A 400x400
// window has a 4x4 grid whose every tile writes a 128x128 (last row/col 16) region.
TEST(DualIsoAmazePartition, TileShareSelectionMatchesDocumentedSequenceOracle)
{
    const int w = 400;
    const int h = 400;
    const int grid = 4;
    const int tile_count = grid * grid;
    static const int kFirsts[] = { -2147483647 - 1, -40, -17, -16, -15, -3, -2, -1, 0, 1, 2, 3, 4, 5, 7,
                                   8, 14, 15, 16, 17, 30, 40, 2147483647 };
    static const int kStrides[] = { -5, 0, 1, 2, 3, 4, 5, 7, 15, 16, 17, 40, 2147483647 };
    AmazeTilePlanes planes(w, h);
    size_t cases = 0;
    size_t mismatches = 0;
    for (int first : kFirsts)
    {
        for (int stride : kStrides)
        {
            bool expect[16] = {};
            bool expect_any = false;
            if (stride <= 1)
            {
                for (int i = 0; i < tile_count; i++) expect[i] = true;
                expect_any = true;
            }
            else
            {
                // First k with F + k*S >= 0, then walk the sequence over the grid.
                long long k = 0;
                if (first < 0)
                    k = (-static_cast<long long>(first) + stride - 1) / stride;
                for (long long t = first + k * static_cast<long long>(stride); t < tile_count; t += stride)
                {
                    expect[t] = true;
                    expect_any = true;
                }
            }
            planes.reset_outputs();
            const int rc = planes.run(first, stride);
            cases++;
            bool ok = rc == (expect_any ? 1 : 0);
            for (int i = 0; i < tile_count; i++)
            {
                const int r = i / grid;
                const int c = i % grid;
                const int y = std::min(h - 1, 128 * r + 8);
                const int x = std::min(w - 1, 128 * c + 8);
                const bool written = planes.green[static_cast<size_t>(y) * w + x] != -1.0f;
                if (written != expect[i]) ok = false;
            }
            if (!ok)
            {
                mismatches++;
                std::fprintf(stderr, "[amaze-tile-oracle] MISMATCH F=%d S=%d rc=%d expect_any=%d\n",
                             first, stride, rc, expect_any ? 1 : 0);
            }
        }
    }
    std::fprintf(stderr, "[amaze-tile-oracle] cases=%zu mismatches=%zu\n", cases, mismatches);
    ASSERT_EQ(static_cast<size_t>(0), mismatches);
}

// Every AMaZE chunk partition gives the threads=1 bytes (OpenMP team pinned to 1, so
// only the AMaZE pthread partition varies).
TEST(DualIsoAmazePartition, SyntheticFrameIsPartitionIndependent)
{
    static const int kPartitions[] = { 2, 3, 4, 5, 7, 16 };
    amaze_partition_assert_independent(512, 512, kPartitions, static_cast<int>(sizeof(kPartitions) / sizeof(kPartitions[0])));
}

// A height that is not a multiple of the tile step or of any partition, so the last
// chunk is taller than the rest and seams land at odd tile offsets.
TEST(DualIsoAmazePartition, SyntheticOddGeometryIsPartitionIndependent)
{
    static const int kPartitions[] = { 2, 3, 6, 9 };
    amaze_partition_assert_independent(360, 404, kPartitions, static_cast<int>(sizeof(kPartitions) / sizeof(kPartitions[0])));
}

// Under a 16-wide OpenMP team (the export shape on this host) the AMaZE partition
// still does not matter: threads=16 gives the threads=1 bytes.
TEST(DualIsoAmazePartition, SyntheticFrameIsPartitionIndependentUnderWideOmpTeam)
{
    const struct raw_info raw = amaze_partition_synthetic_raw_info(512, 512);
    const std::vector<uint16_t> source = amaze_partition_synthetic_frame(raw);
    AmazePartitionOmpScope omp_scope(16);
    std::fprintf(stderr, "[amaze-partition] omp16 entry omp_get_max_threads=%d omp_get_num_procs=%d OMP_NUM_THREADS=%s\n",
                 omp_get_max_threads(), omp_get_num_procs(), qgetenv("OMP_NUM_THREADS").constData());
    std::vector<uint16_t> one;
    std::vector<uint16_t> sixteen;
    ASSERT_TRUE(amaze_partition_run(raw, source, 1, 800, &one));
    ASSERT_TRUE(amaze_partition_run(raw, source, 16, 800, &sixteen));
    const size_t differing = amaze_partition_count_differing(one, sixteen);
    std::fprintf(stderr, "[amaze-partition] omp16: threads16 differing_vs_threads1=%zu\n", differing);
    ASSERT_EQ(static_cast<size_t>(0), differing);
}

// r2 (hosted CI run 46717099963: the wide-team test above saw 1299 px): the squeeze
// copy in amaze_interpolate wrote the squeezed rows the last dark rows and the first
// bright rows share from both rows at once, so under an OpenMP team of 8 or more the
// output flipped from run to run. Every team size, at threads 1 and 16, repeated, must
// give the team-1 threads=1 bytes. The rows that differ are printed so a failure names
// the squeezed seam it came from.
TEST(DualIsoAmazePartition, SyntheticFrameIsOmpTeamIndependent)
{
    const struct raw_info raw = amaze_partition_synthetic_raw_info(512, 512);
    const std::vector<uint16_t> source = amaze_partition_synthetic_frame(raw);
    std::fprintf(stderr, "[amaze-omp-team] entry omp_get_max_threads=%d omp_get_num_procs=%d omp_get_dynamic=%d "
                         "omp_get_thread_limit=%d OMP_NUM_THREADS=%s OMP_DYNAMIC=%s OMP_WAIT_POLICY=%s\n",
                 omp_get_max_threads(), omp_get_num_procs(), omp_get_dynamic(), omp_get_thread_limit(),
                 qgetenv("OMP_NUM_THREADS").constData(), qgetenv("OMP_DYNAMIC").constData(),
                 qgetenv("OMP_WAIT_POLICY").constData());
    std::vector<uint16_t> reference;
    {
        AmazePartitionOmpScope omp_scope(1);
        ASSERT_TRUE(amaze_partition_run(raw, source, 1, 800, &reference));
    }
    const int teams[] = { 2, 3, 4, 8, 16, std::max(1, omp_get_num_procs()) };
    // MLVAPP_AMAZE_OMP_SWEEP=1 widens the partitions to every threads 1..16 (evidence).
    std::vector<int> partitions = { 1, 3, 7, 16 };
    if (!qgetenv("MLVAPP_AMAZE_OMP_SWEEP").isEmpty())
    {
        partitions.clear();
        for (int t = 1; t <= 16; t++) partitions.push_back(t);
    }
    static const int kRepeats = 4;
    size_t total_differing = 0;
    for (int team : teams)
    {
        AmazePartitionOmpScope omp_scope(team);
        for (int threads : partitions)
        {
            for (int r = 0; r < kRepeats; r++)
            {
                std::vector<uint16_t> out;
                ASSERT_TRUE(amaze_partition_run(raw, source, threads, 800, &out));
                ASSERT_EQ(reference.size(), out.size());
                size_t differing = 0;
                std::string rows;
                int last_row = -1;
                for (size_t i = 0; i < out.size(); i++)
                {
                    if (out[i] == reference[i]) continue;
                    differing++;
                    const int row = static_cast<int>(i / static_cast<size_t>(raw.width));
                    if (row != last_row && rows.size() < 200) { rows += std::to_string(row) + ","; last_row = row; }
                }
                if (differing != 0 || r == 0)
                    std::fprintf(stderr, "[amaze-omp-team] team=%d threads=%d repeat=%d differing_vs_team1_threads1=%zu rows=%s\n",
                                 team, threads, r, differing, rows.c_str());
                total_differing += differing;
            }
        }
    }
    ASSERT_EQ(static_cast<size_t>(0), total_differing);
}

// Evidence for the PR, opt-in: MLVAPP_AMAZE_PARTITION_CLIP=<clip path> runs frame 0 of a
// real Dual-ISO clip (raw frame, the HQ receipt's ISO pair is not needed: iso 100/800 as
// the oracle) at threads 1, 3, 16 (OpenMP team = threads), prints the differing pixel
// counts and, with MLVAPP_AMAZE_PARTITION_DUMP_DIR set, writes each output so two builds
// can be byte-compared. MLVAPP_AMAZE_PARTITION_RUNS=<n> times n runs per thread count.
TEST(DualIsoAmazePartition, RealFrameEvidenceOptIn)
{
    const QByteArray clip = qgetenv("MLVAPP_AMAZE_PARTITION_CLIP");
    if (clip.isEmpty())
    {
        SKIP_TEST("Set MLVAPP_AMAZE_PARTITION_CLIP=<clip path> to run the real-frame partition evidence.");
        return;
    }
    MlvPipelineFixture fixture;
    QString error_message;
    ASSERT_TRUE(fixture.openClipFile(QString::fromLocal8Bit(clip), &error_message));
    struct raw_info raw = fixture.video()->RAWI.raw_info;
    raw.width = fixture.width();
    raw.height = fixture.height();
    raw.pitch = raw.width;
    raw.active_area.x1 = 0;
    raw.active_area.y1 = 0;
    raw.active_area.x2 = raw.width;
    raw.active_area.y2 = raw.height;
    std::vector<uint16_t> source(static_cast<size_t>(raw.width) * static_cast<size_t>(raw.height));
    ASSERT_EQ(0, getMlvRawFrameUint16(fixture.video(), 0, source.data()));

    const int runs = std::max(1, qgetenv("MLVAPP_AMAZE_PARTITION_RUNS").toInt());
    const QByteArray dump_dir = qgetenv("MLVAPP_AMAZE_PARTITION_DUMP_DIR");
    static const int kThreads[] = { 1, 3, 16 };
    std::vector<uint16_t> reference;
    for (int threads : kThreads)
    {
        AmazePartitionOmpScope omp_scope(threads);
        std::vector<uint16_t> out;
        std::vector<double> ms;
        for (int r = 0; r < runs + 1; r++)
        {
            double elapsed = 0.0;
            ASSERT_TRUE(amaze_partition_run(raw, source, threads, 800, &out, &elapsed));
            if (r > 0 || runs == 1) ms.push_back(elapsed);
        }
        std::sort(ms.begin(), ms.end());
        if (reference.empty()) reference = out;
        std::fprintf(stderr,
                     "[amaze-partition-real] w=%d h=%d threads=%d runs=%d median_ms=%.3f min_ms=%.3f differing_vs_threads1=%zu\n",
                     raw.width, raw.height, threads, static_cast<int>(ms.size()), ms[ms.size() / 2], ms.front(),
                     amaze_partition_count_differing(reference, out));
        if (!dump_dir.isEmpty())
        {
            QFile f(QDir(QString::fromLocal8Bit(dump_dir)).filePath(QStringLiteral("amaze-real-threads%1.u16").arg(threads)));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const qint64 bytes = static_cast<qint64>(out.size() * sizeof(uint16_t));
            ASSERT_EQ(bytes, f.write(reinterpret_cast<const char *>(out.data()), bytes));
        }
    }
}

TEST(DualIsoPipeline, CpuScale1AmazeAndWbProductionParityAndFailure)
{
    auto makeBayer = [](int w, int h) {
        std::vector<float> buf(static_cast<size_t>(w) * static_cast<size_t>(h));
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                buf[static_cast<size_t>(y) * w + x] = static_cast<float>(900 + ((x * 37 + y * 53) & 0x3FF));
        return buf;
    };

    // 1. Alternating dimensions + constrained OpenMP team byte-exact parity in debayerAmaze
    struct ScopedCpu1xHooksAndOmp
    {
        int prev_max_levels;
        ScopedCpu1xHooksAndOmp()
            : prev_max_levels(omp_get_max_active_levels())
        {
            omp_set_max_active_levels(1);
        }
        ~ScopedCpu1xHooksAndOmp()
        {
            omp_set_max_active_levels(prev_max_levels);
            debayerAmazeSetAuxAllocationFailureForTesting(-1);
            amazeDemosaicSetAllocationFailureForTesting(0);
        }
    } scoped_hooks_and_omp;
    const int dims[][2] = { {128, 160}, {192, 192}, {128, 160} };
    for (const auto & d : dims)
    {
        const int w = d[0], h = d[1];
        std::vector<float> bayer4 = makeBayer(w, h);
        std::vector<float> bayer_constrained = bayer4;
        std::vector<uint16_t> out4(static_cast<size_t>(w) * h * 3, 0);
        std::vector<uint16_t> out_constrained(static_cast<size_t>(w) * h * 3, 0);

        {
            AmazePartitionOmpScope s4(4);
            int probe_team = 0;
            #pragma omp parallel num_threads(4)
            {
                if (omp_get_thread_num() == 0) probe_team = omp_get_num_threads();
            }
            ASSERT_EQ(4, probe_team);
            ASSERT_EQ(1, debayerAmaze(out4.data(), bayer4.data(), w, h, 4, 800));
        }
        {
            // Outer active (>1 thread) parallel region with max_active_levels=1 constrains
            // inner `#pragma omp parallel for num_threads(4)` to 1 worker while keeping 4 stripes.
            int inner_team = 0;
            int ok_constrained = 0;
            #pragma omp parallel num_threads(2)
            {
                if (omp_get_thread_num() == 0)
                {
                    #pragma omp parallel num_threads(4)
                    {
                        if (omp_get_thread_num() == 0) inner_team = omp_get_num_threads();
                    }
                    ok_constrained = debayerAmaze(out_constrained.data(), bayer_constrained.data(), w, h, 4, 800);
                }
            }
            ASSERT_EQ(1, inner_team);
            ASSERT_EQ(1, ok_constrained);
        }
        ASSERT_EQ(0u, amaze_partition_count_differing(out4, out_constrained));

        // G7: OpenMP vs pthread golden check (aux hook 99 routes to pthread without failing any alloc)
        std::vector<float> bayer_pthread = bayer4;
        std::vector<uint16_t> out_pthread(static_cast<size_t>(w) * h * 3, 0);
        debayerAmazeSetAuxAllocationFailureForTesting(99);
        const int ok_pthread = debayerAmaze(out_pthread.data(), bayer_pthread.data(), w, h, 4, 800);
        debayerAmazeSetAuxAllocationFailureForTesting(-1);
        ASSERT_EQ(1, ok_pthread);
        ASSERT_EQ(0u, amaze_partition_count_differing(out4, out_pthread));
    }

    // 2. G8: Single OpenMP worker failure (enabled=3 fails only 2nd worker) in BOTH debayerAmaze
    //    and dualiso amaze_plane_stage leaves output untouched and recovers cleanly.
    {
        // Direct demosaic() sequence with enabled=3 (no reset between calls) proves
        // single-call failure (1st succeeds, 2nd fails, 3rd succeeds) vs fail-all.
        const int w = 64, h = 64;
        std::vector<float> rawBuf(static_cast<size_t>(w) * h, 1000.0f);
        std::vector<float> rBuf(static_cast<size_t>(w) * h, 0.0f);
        std::vector<float> gBuf(static_cast<size_t>(w) * h, 0.0f);
        std::vector<float> bBuf(static_cast<size_t>(w) * h, 0.0f);
        std::vector<float *> rawRows(h), rRows(h), gRows(h), bRows(h);
        for (int y = 0; y < h; ++y) {
            rawRows[y] = rawBuf.data() + static_cast<size_t>(y) * w;
            rRows[y] = rBuf.data() + static_cast<size_t>(y) * w;
            gRows[y] = gBuf.data() + static_cast<size_t>(y) * w;
            bRows[y] = bBuf.data() + static_cast<size_t>(y) * w;
        }
        amazeinfo_t info = { rawRows.data(), rRows.data(), gRows.data(), bRows.data(), 0, 0, w, h, 0, 0, 0, 1 };
        amazeDemosaicSetAllocationFailureForTesting(3);
        ASSERT_EQ(1, demosaic(&info));
        ASSERT_EQ(0, demosaic(&info));
        ASSERT_EQ(1, demosaic(&info));
        amazeDemosaicSetAllocationFailureForTesting(0);
    }
    {
        const int w = 128, h = 160;
        std::vector<float> bayer = makeBayer(w, h);
        std::vector<uint16_t> clean(static_cast<size_t>(w) * h * 3, 0);
        {
            AmazePartitionOmpScope s4(4);
            std::vector<float> bayer_clean = bayer;
            ASSERT_EQ(1, debayerAmaze(clean.data(), bayer_clean.data(), w, h, 4, 800));
        }

        std::vector<uint16_t> sentinel(static_cast<size_t>(w) * h * 3, 0xA55Au);
        std::vector<uint16_t> out = sentinel;
        AmazePartitionOmpScope s4(4);
        amazeDemosaicSetAllocationFailureForTesting(3);
        const int ok = debayerAmaze(out.data(), bayer.data(), w, h, 4, 800);
        amazeDemosaicSetAllocationFailureForTesting(0);
        ASSERT_EQ(0, ok);
        ASSERT_EQ(0u, amaze_partition_count_differing(sentinel, out));

        std::vector<uint16_t> recovered(static_cast<size_t>(w) * h * 3, 0);
        ASSERT_EQ(1, debayerAmaze(recovered.data(), bayer.data(), w, h, 4, 800));
        ASSERT_EQ(0u, amaze_partition_count_differing(clean, recovered));
    }
    {
        struct raw_info raw = amaze_partition_synthetic_raw_info(256, 256);
        const std::vector<uint16_t> source = amaze_partition_synthetic_frame(raw);
        std::vector<uint16_t> clean;
        std::vector<uint16_t> out;
        std::vector<uint16_t> recovered;

        AmazePartitionOmpScope s4(4);
        ASSERT_TRUE(amaze_partition_run(raw, source, 4, 800, &clean));
        amazeDemosaicSetAllocationFailureForTesting(3);
        const bool ok = amaze_partition_run(raw, source, 4, 800, &out);
        amazeDemosaicSetAllocationFailureForTesting(0);
        ASSERT_FALSE(ok);
        ASSERT_EQ(0u, amaze_partition_count_differing(source, out));
        ASSERT_TRUE(amaze_partition_run(raw, source, 4, 800, &recovered));
        ASSERT_EQ(0u, amaze_partition_count_differing(clean, recovered));
    }

    // 3. wb_convert + wb_undo OpenMP team parity
    {
        const int w = 128, h = 96;
        std::vector<float> f1 = makeBayer(w, h);
        std::vector<float> f4 = f1;
        wb_convert_info_t wb1{ 1.85f, 1.0f, 1.42f };
        wb_convert_info_t wb4 = wb1;
        {
            AmazePartitionOmpScope s1(1);
            wb_convert(&wb1, f1.data(), w, h, 800);
        }
        {
            AmazePartitionOmpScope s4(4);
            wb_convert(&wb4, f4.data(), w, h, 800);
        }
        ASSERT_EQ(0, std::memcmp(f1.data(), f4.data(), f1.size() * sizeof(float)));

        std::vector<uint16_t> u1(static_cast<size_t>(w) * h * 3);
        std::vector<uint16_t> u4(static_cast<size_t>(w) * h * 3);
        for (size_t i = 0; i < u1.size(); ++i) {
            u1[i] = u4[i] = static_cast<uint16_t>(1000 + (i % 50000));
        }
        {
            AmazePartitionOmpScope s1(1);
            wb_undo(&wb1, u1.data(), w, h, 800);
        }
        {
            AmazePartitionOmpScope s4(4);
            wb_undo(&wb4, u4.data(), w, h, 800);
        }
        ASSERT_EQ(0u, amaze_partition_count_differing(u1, u4));
    }
}
