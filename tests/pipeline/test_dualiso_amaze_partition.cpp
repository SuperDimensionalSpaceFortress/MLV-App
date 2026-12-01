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

} // namespace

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
