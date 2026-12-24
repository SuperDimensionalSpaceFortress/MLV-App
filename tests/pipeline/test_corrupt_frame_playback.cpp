// PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: a clip with damaged frames must open, play and seek anywhere.
// Every damaged clip is built here at runtime, in a temp dir, from tests/fixtures/clips/large_dual_iso.mlv: an LJ92
// copy is exported with saveMlvHeaders/saveMlvAVFrame (that fixture is already LJ92, so the copy is MLV_FAST_PASS;
// MLV_LJ92 refuses an already compressed source), then the copy's bytes are damaged. No binary fixture is committed.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/BadFramePlaybackPolicy.h"
#include "../../platform/qt/ExportCodecIds.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "corrupt_clip_fixture.h"
#include "mlv_pipeline_fixture.h"
#include "r4_trial_policy.h"
extern "C" {
#include "../../src/debayer/debayer.h"
}

#include <QFile>
#include <QString>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

extern "C" long lj92_live_handles_for_testing( void );

namespace
{

using corrupt_clip::Damage;
using corrupt_clip::Workspace;

double msSince( std::chrono::steady_clock::time_point start )
{
    return std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - start ).count();
}

bool openDamaged( MlvPipelineFixture *fixture, const std::string &path )
{
    QString error_message;
    const bool ok = fixture->openClipFile( QString::fromStdString( path ), &error_message );
    if( !ok ) std::fprintf( stderr, "open failed: %s\n", error_message.toLocal8Bit().constData() );
    return ok;
}

// Cache on, `cores` workers, nothing cached yet.
void enableCache( mlvObject_t *video, int cores )
{
    setMlvCpuCores( video, cores );
    video->cache_limit_mb = 1024;
    enableMlvCaching( video );
}

// r5 (Sol pass-8 hardening): an idle first observed after the deadline is a timeout (r4policy::waitUntilIdle).
bool waitCacheIdle( mlvObject_t *video, int timeoutMs )
{
    const auto start = std::chrono::steady_clock::now();
    return r4policy::waitUntilIdle( [&] { return mlvCacheWorkerCount( video ) == 0; }, [&] { return msSince( start ); },
                                    [] { std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) ); },
                                    (double)timeoutMs );
}

// CI-FLAKE-CORRUPT-FRAME-R4-WORSTGOOD-TIMING-1: the R4 rows compare wall-clock renders against ONE clean render taken
// before the cache workers start. On a shared hosted runner that one sample can be unrepresentative of the contended
// renders that follow (run 48969435963 job 150617461263: clean 356.6 ms, worst good frame 774.9 ms against a bound of
// 754.9 ms; green runs read ratios of 1.83 and 1.95 against the same 2.0x). The budgets below are unchanged; what
// changed is that a row measures up to kR4Trials independent trials (each a fresh open: fresh registry, fresh cache)
// and passes when ONE trial holds every bound, against the LOWEST clean render of that trial and every earlier one, so
// a retry can only tighten the reference. A stall is a code path, so it recurs in every trial and still fails the row;
// a contention spike on one trial does not. A trial that did not exercise the cache path or the known-bad path is
// refused outright, and a retry whose bad frame was already known bad before its timed first visit when the first
// trial's was not (or the reverse) is not counted (r4_trial_policy.h; adversary A1-A3 on 5c647142, A1-A4 on b21ab6aa).
// Only a GOOD frame, or the SECOND visit to the known-bad frame (about 3 ms against 41.7, so one 40 ms pause reads as a
// stall: pass-8 A1 on f39771c6), is retried when it is past its bound; a FIRST visit to a bad frame or a damaged-span visit
// past its bound is a stall and fails the row at once (pass-3 A2/A3 on 93fb8829). A good visit counts as cache-served only
// from that visit's own result (A4), and a failed clean render is not counted and never becomes the reference (A5).
// The first visit's budget is the unchanged R4 one: at most one clean render plus 41.7 ms (the failed decode of a bad
// frame may cost a render), so an extra 100 ms inside it is not a stall of the contract (pass-8 A2 on f39771c6; the PR
// comment carries the reasoning).
// The budget is a constant: the env override r1 had (MLV_R4_TRIALS) made the recorded-sample row fail by construction
// (pass-2 A3 on b21ab6aa) and is gone; the one-trial RED lives in the run dir's standalone driver.
// CI-FLAKE-CORRUPT-FRAME-R4-THREE-TRIALS-1: three trials answer a slow moment, not a load that is there in every trial: two
// workers of two threads and the polling reader on the few CPUs of a hosted runner. A good frame's wait is therefore held
// to the clean render scaled by how much slower the same work ran DURING the wait (LoadCompanion, r4policy::loadDuring),
// still at most two of them.
const int kR4Trials = 3;
using r4policy::entryBoundsHold;
using r4policy::spanBoundsHold;

// One clock (ms) for the visits and the companion's marks.
double r4Now()
{
    static const std::chrono::steady_clock::time_point origin = std::chrono::steady_clock::now();
    return msSince( origin );
}

// The reference under load: r4policy::LoadLoop over the AMaZE of one frame of the undamaged clip, cut into kUnits tile
// shares (debayer.h), one thread, on buffers of its own. The clip is closed before the loop runs: it never enters the reader
// or the cache code and takes no lock of the clip under test, so a worker that is held, gone or waiting cannot slow it; a
// held worker leaves it more CPU. Construct it with no cache worker running: that is when the units' clean times are taken.
class LoadCompanion
{
public:
    static constexpr size_t kUnits = 64;   // one is about 2 ms: a wait counts up to two it only touched
    explicit LoadCompanion( const std::string &cleanPath )
    {
        MlvPipelineFixture fixture;
        if( !openDamaged( &fixture, cleanPath ) ) return;
        m_width = fixture.width();
        m_height = fixture.height();
        const size_t width = (size_t)m_width, height = (size_t)m_height;
        for( size_t p = 0; p < 4; ++p )
        {
            m_plane[p].resize( width * height );
            for( size_t y = 0; y < height; ++y ) m_rows[p].push_back( &m_plane[p][y * width] );
        }
        getMlvRawFrameFloat( fixture.video(), 1, m_plane[0].data() );
        m_loop.reset( new r4policy::LoadLoop( kUnits, [this]( size_t unit ) { return demosaicShare( (int)unit ); }, r4Now ) );
    }
    bool start() { return m_loop != nullptr && m_loop->start(); }
    bool stop( r4policy::LoadTrace *trace ) { return m_loop != nullptr && m_loop->stop( trace ); }

private:
    bool demosaicShare( int unit )
    {
        amazeinfo_t info = {};
        info.rawData = m_rows[0].data();
        info.red = m_rows[1].data();
        info.green = m_rows[2].data();
        info.blue = m_rows[3].data();
        info.winw = m_width;
        info.winh = m_height;
        info.tile_first = unit;
        info.tile_stride = (int)kUnits;
        return demosaic( &info ) != 0;
    }
    int m_width = 0, m_height = 0;
    std::vector<float> m_plane[4];
    std::vector<float *> m_rows[4];
    std::unique_ptr<r4policy::LoadLoop> m_loop;   // last: its thread is joined before the buffers go
};
// The live reader behind r4policy::runEntryTrial / runSpanTrial: always-AMaZE debayered renders of one open clip.
struct LiveR4Ops
{
    explicit LiveR4Ops( MlvPipelineFixture *fixture, LoadCompanion *companion = nullptr )
        : video( fixture->video() ), out( (size_t)fixture->width() * (size_t)fixture->height() * 3u ), load( companion )
    {
        setMlvAlwaysUseAmaze( video );
    }
    ~LiveR4Ops() { stopLoad( nullptr ); }   // a trial that ended early must not leave the next clean render contended
    LiveR4Ops( const LiveR4Ops & ) = delete;
    LiveR4Ops &operator=( const LiveR4Ops & ) = delete;
    bool startLoad() { return load != nullptr && load->start(); }
    bool stopLoad( r4policy::LoadTrace *trace ) { return load != nullptr && load->stop( trace ); }
    r4policy::VisitSpan lastVisitSpan() { return lastSpan; }
    // One timed call into the debayered entry, classified afterwards (outside the timer) from the reader's own state,
    // never from a duration (pass-4 A1 on ed43b75e) and never from residency read later (pass-3 A4 on 93fb8829).
    // getMlvRawFrameDebayeredChecked (src/mlv/video_mlv.c) writes current_cached_frame{,_active} only on the
    // foreground's own paths: a fresh render sets (1, frame), a failed decode or allocation sets active 0, and a window
    // recentre sets active 0; the known-bad shortcut and a copy out of a worker's cache slot leave both untouched. So
    // before the call a sentinel (active 1, frame kSentinel, which no request can match: every index is checked below
    // the frame count) is planted, and read back after it. Pass-6 A1/A2 on 601fdca9: both are plain stores and loads on
    // this thread, never under g_mutexFind. Only the foreground touches these two fields (the reader, its window recentre
    // in frame_caching.c, the resetMlvCachedFrame setters); no cache worker reads or writes them, so the lock orders
    // nothing here, and taking it charged a worker's hold to a lock-free known-bad visit (inside the timer) or absorbed
    // it untimed between visits (outside it):
    //   still the sentinel                  -> the call took neither a fresh render nor a failed decode or recentre;
    //   (1, frame)                          -> the foreground rendered this frame itself;
    //   anything else                       -> a failed decode, allocation or recentre on the foreground.
    // A worker served the visit when the sentinel survived with a picture, or after a recentre with a picture (the
    // wait loop's copy). The picture bit is r4policy::PictureProbe's (pass-7 A1 on ff5d5d47: kWords canary words planted
    // inside the timer and read back after it, never a scan of the frame on every visit; pass-8 A3 on f39771c6: a
    // zero-fill, every sampled word 0, is scanned once, so a sparse picture is a picture). A visit took the known-bad
    // shortcut when the sentinel survived with a zeroed output (the shortcut
    // zeroes the output; the reader never copies a bad frame out of the cache, and a slow path always ends in the
    // foreground's own decode attempt). The clock starts before the sentinel is planted (r4policy::timedVisit, pass-5
    // A1), and the plant and read-back take no lock, so the timed interval is the reader's call and every wait in it is
    // one the reader itself made. Pass-8 A4 on f39771c6: the time of a visit's read-back and classification is carried
    // to the next visit's reading (r4policy::VisitChain), so none of the probe's work runs untimed between two calls;
    // a pause of the caller's between calls is not the probe's and is not charged (pass-9 A2 on 6677efd9).
    static constexpr uint64_t kSentinel = ~0ull;
    double visit( uint64_t frame )
    {
        bool active = false;
        uint64_t current = 0;
        const double ms = r4policy::timedVisit(
            [&] { return r4Now(); }, &chain,
            [&]
            {
                video->current_cached_frame_active = 1;
                video->current_cached_frame = kSentinel;
                probe.plant( out.data(), out.size() );
            },
            [&] { getMlvRawFrameDebayered( video, frame, out.data() ); },
            [&]
            {
                // The whole read-back is one carried step (pass-9 A5 on 80d82fd1: the flag updates after it were work
                // of the probe's that ran uncarried between two calls).
                active = video->current_cached_frame_active != 0;
                current = video->current_cached_frame;
                probe.classify( out.data(), out.size() );
                const bool picture = probe.picture;
                lastPicture = picture;
                lastRendered = active && current == frame && picture;
                // Pass-5 A3 on 6f72c6e5: the sentinel also survives a copy out of a worker's cache slot, which carries
                // a picture; the known-bad shortcut zeroes the output (video_mlv.c), so only a surviving sentinel with a
                // ZEROED output is a shortcut.
                lastShortcut = active && current == kSentinel && probe.zeroed;
                lastServed = picture && !( active && current == frame );
            },
            &lastCallMs, &lastSpan );
        return ms;
    }
    double lastVisitCallMs() { return lastCallMs; }   // r6: the reader's call alone (r4policy::timedVisit)
    bool lastVisitServedByCache() { return lastServed; }
    bool lastVisitTookShortcut() { return lastShortcut; }
    bool lastVisitHadPicture() { return lastPicture; }   // pass-7 A2: an expected-good visit with none is refused
    // One clean render (no cache yet), the trial's reference interval. It counts only when the foreground rendered
    // frame 1 itself and produced a picture (pass-3 A5: a failed render returns fast and must never become the
    // reference).
    bool cleanRender( double *ms )
    {
        visit( 1 );
        *ms = lastCallMs;   // r6 (sol r5 A2): probe time in the reference would widen every bound
        return lastRendered;
    }
    bool startCache()
    {
        enableCache( video, 2 );
        return video->cache_limit_frames > 0;
    }
    bool knownBad( uint64_t frame ) { return mlvFrameIsKnownBad( video, frame ) != 0; }
    uint64_t frames() { return getMlvFrames( video ); }
    mlvObject_t *video;
    std::vector<uint16_t> out;
    LoadCompanion *load = nullptr;   // the reference under load of the good frames (the row's, reused by every trial)
    r4policy::VisitSpan lastSpan;
    r4policy::VisitChain chain;    // pass-8 A4: the previous visit's read-back time, carried to this visit's reading
    r4policy::PictureProbe probe;   // pass-7 A1 / pass-8 A3: the picture bit, 64 canary words plus one scan of a zero-fill
    bool lastServed = false, lastShortcut = false, lastRendered = false, lastPicture = false;
    double lastCallMs = 0.0;
};

using FakeR4Ops = r4policy::FakeOps;

// The longest good wait in references timed during it (limit 2 plus 41.7 ms) and in clean renders, and the visit nearest its
// limit with the companion's own load reading, before the reference bounds it to 1..kMaxLoad.
std::string loadText( const r4policy::GoodWorst &good )
{
    if( !good.judged ) return std::string();
    char text[256];
    std::snprintf( text, sizeof text, " [longest good wait %.2f references timed during it, %.2f clean renders; nearest its "
                                      "limit: frame %llu, %.1f ms, load %.2f, reference %.1f ms]",
                   good.mostReferences, good.mostCleanRenders, (unsigned long long)good.visit.frame, good.visit.ms, good.load,
                   good.loadedRefMs );
    return text;
}

} // namespace

// R1 (index), C3/C4/C5/C7: every class opens, the frame count is the original one (the frameNumber and timestamp gap
// agree, so the missing frame is a placeholder), and every good frame decodes to the clean copy's hash AT THE SAME INDEX.
TEST(CorruptFramePlayback, R1_DamagedIndexKeepsEveryGoodFrameAtItsIndex)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const uint64_t frames = ws.cleanHashes().size();
    ASSERT_EQ( (uint64_t)16, frames );
    const Damage classes[] = { Damage::C3_SizePastEof, Damage::C4_ShrunkWithPlantedMagic, Damage::C5_HeaderZeroed,
                               Damage::C7_SizeBelowHeader };
    const uint64_t k = 6;
    for( Damage cls : classes )
    {
        const std::string path = ws.build( cls, k );
        ASSERT_TRUE( !path.empty() );
        MlvPipelineFixture fixture;
        std::fprintf( stderr, "R1 class %s\n", corrupt_clip::damageName( cls ) );
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        ASSERT_EQ( frames, getMlvFrames( fixture.video() ) );
        for( uint64_t i = 0; i < frames; ++i )
        {
            if( i == k ) continue;
            uint64_t hash = 0;
            ASSERT_EQ( 0, corrupt_clip::decodedHash( fixture.video(), i, &hash ) );
            ASSERT_EQ( ws.cleanHashes()[i], hash );
        }
    }
}

// R1, r1 adversary A1/A2: two damaged headers around one good frame (C5 on 4 and 6) keep good frame 5, and a lost
// FIRST frame (C5 on 0) keeps every later frame at its own index.
TEST(CorruptFramePlayback, R1_DamageAroundAGoodFrameAndALeadingLossKeepIndices)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    struct Case
    {
        std::vector<uint64_t> lost;
        const char *stem;
    };
    const Case cases[] = { { { 4, 6 }, "C5_4_6" }, { { 0 }, "C5_0" } };
    for( const Case &c : cases )
    {
        MlvPipelineFixture fixture;
        std::fprintf( stderr, "R1 %s\n", c.stem );
        ASSERT_TRUE( openDamaged( &fixture, ws.buildMany( Damage::C5_HeaderZeroed, c.lost, c.stem ) ) );
        ASSERT_EQ( (uint64_t)16, getMlvFrames( fixture.video() ) );
        ASSERT_EQ( (int64_t)c.lost.size(), mlvBadFrameCount( fixture.video() ) );
        for( uint64_t i = 0; i < 16; ++i )
        {
            bool lost = false;
            for( uint64_t k : c.lost ) lost = lost || k == i;
            ASSERT_EQ( lost ? 1 : 0, mlvFrameIsKnownBad( fixture.video(), i ) );
            if( lost ) continue;
            uint64_t hash = 0;
            ASSERT_EQ( 0, corrupt_clip::decodedHash( fixture.video(), i, &hash ) );
            ASSERT_EQ( ws.cleanHashes()[i], hash );
        }
    }
}

// R1, C6a/C6b: a truncated tail opens, and every whole frame before the cut keeps its index and its hash.
TEST(CorruptFramePlayback, R1_TruncatedTailOpens)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const Damage classes[] = { Damage::C6a_TruncatedMidPayload, Damage::C6b_TruncatedMidHeader };
    for( Damage cls : classes )
    {
        const std::string path = ws.build( cls, 15 );
        ASSERT_TRUE( !path.empty() );
        MlvPipelineFixture fixture;
        std::fprintf( stderr, "R1 class %s\n", corrupt_clip::damageName( cls ) );
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        ASSERT_TRUE( getMlvFrames( fixture.video() ) >= 15 );
        for( uint64_t i = 0; i < 15; ++i )
        {
            uint64_t hash = 0;
            ASSERT_EQ( 0, corrupt_clip::decodedHash( fixture.video(), i, &hash ) );
            ASSERT_EQ( ws.cleanHashes()[i], hash );
        }
    }
}

// R1, C4: the "VIDF" magic planted in a payload (with a plausible header that does not chain) is never indexed.
TEST(CorruptFramePlayback, R1_PlantedMagicIsNotIndexed)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string path = ws.build( Damage::C4_ShrunkWithPlantedMagic, 6 );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    for( uint64_t i = 0; i < getMlvFrames( fixture.video() ); ++i )
    {
        ASSERT_TRUE( fixture.video()->video_index[i].block_offset != ws.plantedMagicOffset() );
        ASSERT_TRUE( fixture.video()->video_index[i].frame_number != corrupt_clip::kPlantedFrameNumber );
    }
}

// R3 (cache), C1: with caching on, one preroll from frame 0 caches every good frame in the window within a bound.
// Before the fix the worker that met the bad frame left the loop, every other worker re-picked the same lowest
// NOT_CACHED frame and left too, so nothing after the bad frame was ever cached.
TEST(CorruptFramePlayback, R3_CachePrerollPassesABadFrame)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const uint64_t k = 4;
    const std::string path = ws.build( Damage::C1_SoiOverwritten, k );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    mlvObject_t *video = fixture.video();
    setMlvDontAlwaysUseAmaze( video );
    enableCache( video, 2 );
    const uint64_t frames = getMlvFrames( video );
    mlv_cache_request_playback_preroll( video, 0, frames - 1, frames - 1 );
    ASSERT_TRUE( waitCacheIdle( video, 20000 ) );
    uint64_t cachedGood = 0;
    for( uint64_t i = 0; i < frames; ++i )
    {
        if( i == k ) continue;
        if( video->cached_frames[i] == MLV_FRAME_IS_CACHED ) ++cachedGood;
    }
    std::fprintf( stderr, "R3 cached good frames %llu of %llu, bad frame state %u\n",
                  (unsigned long long)cachedGood, (unsigned long long)( frames - 1 ),
                  (unsigned)video->cached_frames[k] );
    ASSERT_EQ( frames - 1, cachedGood );
    disableMlvCaching( video );
}

// R4 (render-path stall), C1: with always-AMaZE and caching on, the debayered entry on the bad frame and on every frame
// after it returns within one clean-frame render plus 41.7 ms (a good frame behind it: two renders at most, of the
// reference timed while it waits). The bounds are r4policy::entryBoundsHold, run by r4policy::runEntryTrial; one trial of
// up to kR4Trials must hold all of them, every trial is held to the lowest clean render seen so far, and a trial that did
// not exercise the cache path or the known-bad path fails the row at once (CI-FLAKE-CORRUPT-FRAME-R4-WORSTGOOD-TIMING-1).
template <typename Ops = LiveR4Ops>
static r4policy::Outcome runLiveEntryTrial( const std::string &path, uint64_t k, LoadCompanion *companion,
                                            r4policy::Reference *reference, int trial,
                                            r4policy::EntrySample *sample = nullptr )
{
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    Ops ops( &fixture, companion );
    r4policy::EntrySample s;
    const r4policy::Outcome outcome = r4policy::runEntryTrial( ops, k, reference, &s );
    // Printed before the cache is disabled (which waits for every worker), so a measured failure is always logged.
    std::fprintf( stderr, "R4 clean %.1f ms, bad frame %s / %s, worst good frame after it %s "
                          "(reference %.1f ms, cached good frames %llu; trial %d of at most %d: %s)%s\n",
                  s.cleanMs, r4policy::visitText( s.badFirstRan, s.badFirstMs ).c_str(),
                  r4policy::visitText( s.badSecondRan, s.badSecondMs ).c_str(),
                  r4policy::visitText( s.goodRan, s.worstGoodMs ).c_str(), s.refMs, (unsigned long long)s.cachedGood,
                  trial + 1, kR4Trials, r4policy::outcomeName( outcome ), loadText( s.good ).c_str() );
    disableMlvCaching( ops.video );
    if( sample ) *sample = s;
    return outcome;
}

TEST(CorruptFramePlayback, R4_DebayeredEntryDoesNotStallOnABadFrame)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const uint64_t k = 4;
    const std::string path = ws.build( Damage::C1_SoiOverwritten, k );
    ASSERT_TRUE( !path.empty() );
    LoadCompanion companion( ws.cleanPath() );
    r4policy::Reference reference;
    // r4policy::runRow: the first Held trial passes the row; a refusal fails it at once (-2); a verdict that is not counted
    // runs the next trial (adversary A1 on 93fb8829: the old in-lambda assert failed the row on one).
    const int passingTrial = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        return runLiveEntryTrial( path, k, &companion, &reference, trial );
    } );
    ASSERT_TRUE( passingTrial >= 0 );
}

// CI-FLAKE-CORRUPT-FRAME-R4-THREE-TRIALS-1 (live stalls): the reference under load must not hide a stall. The frames after
// 6 are left out: each stall is in frame 4 or 5.
struct StalledWorkerOps : LiveR4Ops
{
    // The worker that renders frame 5 is held before it publishes, for longer than two renders at the most the load may
    // stretch one, while the reader waits for the frame.
    using LiveR4Ops::LiveR4Ops;
    double cleanMs = 0.0;
    uint64_t frames() { return 7; }
    bool cleanRender( double *ms )
    {
        const bool ok = LiveR4Ops::cleanRender( ms );
        cleanMs = *ms;
        return ok;
    }
    double visit( uint64_t frame )
    {
        if( frame != 5 ) return LiveR4Ops::visit( frame );
        return r4policy::visitDuringHold(
            [&]
            {
                // The first workers finish the window and leave; then frame 5 is asked for again of two new ones. So it
                // is a held worker the reader waits for however far the first ones had got (adversary A4 on 8374f490, a
                // frame 5 already published; A3 on 084cabcf, no worker left to hold).
                if( !waitCacheIdle( video, 20000 ) ) throw std::runtime_error( "the cache workers did not go idle" );
                pthread_mutex_lock( &video->g_mutexFind );
                video->cached_frames[frame] = MLV_FRAME_NOT_CACHED;
                pthread_mutex_unlock( &video->g_mutexFind );
                mlvCacheSetWorkerBeforePublishPauseForTesting( 1 );
                for( int i = 0; i < 2; ++i ) add_mlv_cache_thread( video );
            },
            [] { mlvCacheSetWorkerBeforePublishPauseForTesting( 0 ); },
            [&] { return LiveR4Ops::visit( frame ); },
            2.0 * r4policy::kMaxLoad * cleanMs + r4policy::kSlackMs + 100.0 );
    }
};

struct ShortcutOffOps : LiveR4Ops
{
    // The known-bad mark is gone before the second visit, so the bad frame is decoded again.
    using LiveR4Ops::LiveR4Ops;
    int badVisits = 0;
    uint64_t frames() { return 7; }
    double visit( uint64_t frame )
    {
        const bool second = frame == 4 && badVisits++ == 1;
        double ms = 0.0;
        // A worker may decode the frame and mark it again before this visit asks for it: the fault is then put in again
        // (adversary A10 on 8374f490).
        for( int attempt = 0; attempt < 100; ++attempt )
        {
            if( second )
            {
                pthread_mutex_lock( &video->g_mutexFind );
                __atomic_store_n( &video->frame_health[frame], (uint8_t)MLV_FRAME_HEALTH_UNKNOWN, __ATOMIC_RELEASE );
                video->cached_frames[frame] = MLV_FRAME_NOT_CACHED;
                pthread_mutex_unlock( &video->g_mutexFind );
            }
            ms = LiveR4Ops::visit( frame );
            if( !second || !lastShortcut ) break;
        }
        return ms;
    }
};

TEST(CorruptFramePlayback, R4_ZL1_AStallStillFailsTheRowUnderAReferenceTimedDuringTheWait)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string path = ws.build( Damage::C1_SoiOverwritten, 4 );
    ASSERT_TRUE( !path.empty() );
    LoadCompanion companion( ws.cleanPath() );
    struct Restore
    {
        ~Restore()
        {
            mlvCacheSetWorkerBeforePublishPauseForTesting( 0 );
            mlvResetRawUint16DecodeCountsForTesting( 0 );
        }
    } restore;
    // (a) and (c): workers held in every trial fail the row after all its trials, and the held frame is the one judged.
    r4policy::Reference reference;
    int trials = 0, stalledTrials = 0;
    const int held = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::EntrySample s;
        const r4policy::Outcome o = runLiveEntryTrial<StalledWorkerOps>( path, 4, &companion, &reference, trial, &s );
        ++trials;
        if( o == r4policy::Outcome::OutOfBounds && s.good.visit.frame == 5 &&
            s.good.visit.ms > 2.0 * s.good.loadedRefMs + 41.7 )
            ++stalledTrials;
        return o;
    } );
    ASSERT_EQ( -1, held );
    ASSERT_EQ( kR4Trials, trials );
    ASSERT_EQ( kR4Trials, stalledTrials );
    // (b): a bad frame decoded again on its second visit is refused at once, however fast.
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    r4policy::Reference shortcutReference;
    const r4policy::Outcome again =
        runLiveEntryTrial<ShortcutOffOps>( path, 4, &companion, &shortcutReference, 0 );
    const uint32_t decodes = mlvRawUint16DecodeCountForTesting( 4 );
    std::fprintf( stderr, "R4 ZL1: bad frame decoded %u times without its known-bad mark\n", (unsigned)decodes );
    ASSERT_TRUE( again == r4policy::Outcome::SecondVisitNotShortcut );
    ASSERT_TRUE( !r4policy::trialMayContinue( again ) );
    ASSERT_TRUE( decodes >= 2 );
}

// The companion's record of a host under a constant load: 40 units over each visit, so a mark falls on every visit's ends.
r4policy::LoadTrace steadyTrace( double startMs, const std::vector<double> &visitsMs, double load )
{
    r4policy::LoadTrace t;
    t.marks.push_back( startMs );
    double at = startMs;
    for( double ms : visitsMs )
    {
        for( int i = 1; i < 40; ++i ) t.marks.push_back( at + ms * i / 40.0 );
        at = at + ms;
        t.marks.push_back( at );
        t.cleanMs.insert( t.cleanMs.end(), 40, ms / 40.0 / load );
    }
    return t;
}

// CI-FLAKE-CORRUPT-FRAME-R4-THREE-TRIALS-1 (pure). Part 1: the three trials of the two red hosted jobs, as printed. Held to
// the clean render (the rule before this card) both rows fail. Those jobs had no companion, so its reading is not a
// recorded one: the samples need a load of 1.10 (first job) and 1.14 (second) during the wait. Part 2: a hold on top of a
// healthy wait, swept over loads, against the rule written out. Part 3: a stall that also blocks the companion. Part 4:
// each wait has its own reference, and a wait without one is not counted. Part 5: the companion's record outside a wait
// never loosens it, and cleanWorkDuring against another formula.
TEST(CorruptFramePlayback, R4_ZL2_AWaitIsJudgedByTheLoadDuringIt)
{
    using r4policy::LoadTrace;
    using r4policy::Outcome;
    struct Recorded { double clean, badFirst, badSecond, worstGood; };
    const Recorded jobs[2][3] = {
        { { 314.6, 1.3, 25.2, 732.1 }, { 307.0, 1.3, 18.7, 732.1 }, { 283.4, 1.2, 20.3, 723.9 } },     // 159552824022
        { { 308.2, 1.3, 22.9, 746.7 }, { 298.7, 1.4, 21.8, 686.3 }, { 307.1, 1.2, 24.6, 683.2 } } };   // 159352067250
    auto recordedRow = [&]( const Recorded *job, double load ) -> int
    {
        r4policy::Reference reference;
        return r4policy::runRow( kR4Trials, [&]( int trial ) -> Outcome
        {
            const Recorded &r = job[trial];
            FakeR4Ops ops;
            ops.clean = r.clean;
            ops.frameCount = 7;
            ops.visits = { r.badFirst, r.badSecond, r.worstGood, 100.0 };
            ops.damaged = { 4 };
            ops.traceOverride = steadyTrace( r.badFirst + r.badSecond, { r.worstGood, 100.0 }, load );
            r4policy::EntrySample s;
            return r4policy::runEntryTrial( ops, 4, &reference, &s );
        } );
    };
    for( const Recorded *job : { jobs[0], jobs[1] } )
    {
        ASSERT_EQ( -1, recordedRow( job, 0.5 ) );   // an unloaded companion: the clean render is the reference
        ASSERT_EQ( -1, recordedRow( job, 1.0 ) );
        ASSERT_EQ( 0, recordedRow( job, 1.93 ) );
    }
    ASSERT_EQ( 0, recordedRow( jobs[0], 1.10 ) );
    ASSERT_EQ( 0, recordedRow( jobs[1], 1.15 ) );

    int points = 0, mismatches = 0;
    auto check = [&]( const char *what, double load, double wait, Outcome got, Outcome want )
    {
        ++points;
        if( got != want && ++mismatches <= 10 )
            std::fprintf( stderr, "R4 ZL2 MISMATCH %s load %.2f wait %.6f: got %s, want %s\n", what, load, wait,
                          r4policy::outcomeName( got ), r4policy::outcomeName( want ) );
    };
    const double clean = 100.0;
    // where 0: the entry row's frame 5, 1: its last frame, 2: the frame before the span, 3: the seek past it. An empty
    // trace: the companion ran at `load` throughout.
    auto trial = [&]( int where, double wait, double load, const LoadTrace &trace ) -> Outcome
    {
        FakeR4Ops ops;
        ops.clean = clean;
        r4policy::Reference reference;
        std::vector<double> timed;
        if( where < 2 )
        {
            for( uint64_t f = 5; f < 16; ++f ) timed.push_back( f == ( where == 0 ? 5u : 15u ) ? wait : 100.0 );
            ops.damaged = { 4 };
            ops.visits = { 3.0, 3.2 };
            ops.visits.insert( ops.visits.end(), timed.begin(), timed.end() );
            ops.traceOverride = trace.marks.empty() ? steadyTrace( 3.0 + 3.2, timed, load ) : trace;
            r4policy::EntrySample s;
            return r4policy::runEntryTrial( ops, 4, &reference, &s );
        }
        timed = { where == 2 ? wait : 100.0, 3.0, 3.0, 3.0, 3.0, where == 3 ? wait : 100.0 };
        ops.damaged = { 4, 5, 6, 7 };
        ops.visits = timed;
        ops.traceOverride = trace.marks.empty() ? steadyTrace( 0.0, timed, load ) : trace;
        r4policy::SpanSample s;
        return r4policy::runSpanTrial( ops, 4, 7, 12, &reference, &s );
    };
    for( int where = 0; where < 4; ++where )
        for( double load : { 0.5, 0.99, 1.0, 1.2, 1.5, 1.93, 2.5, 3.0, 5.0, 40.0 } )
        {
            const double pinnedLoad = load < 1.0 ? 1.0 : load > 3.0 ? 3.0 : load;
            const double limit = 2.0 * pinnedLoad * clean + 41.7;
            for( double hold = 0.0; hold <= 1000.0; hold += 12.5 )
            {
                const double wait = 1.2 * pinnedLoad * clean + hold;   // a healthy wait, and a worker held in it
                check( "hold", load, wait, trial( where, wait, load, {} ), wait <= limit ? Outcome::Held : Outcome::OutOfBounds );
            }
            for( double d : { -1.0, -1e-6, 1e-6, 1.0 } )
                check( "limit", load, limit + d, trial( where, limit + d, load, {} ), d < 0 ? Outcome::Held : Outcome::OutOfBounds );
            check( "past every load", load, 641.8, trial( where, 641.8, load, {} ), Outcome::OutOfBounds );
        }

    // A stall that also blocks the companion: one unit of its as long as the whole trial. The cap (three clean renders)
    // still refuses every wait past 2 x 3 x 100 + 41.7 ms.
    for( int where = 0; where < 4; ++where )
        for( double wait : { 100.0, 241.6, 500.0, 641.6, 641.8, 700.0, 2400.0 } )
            check( "blocked companion", 0.0, wait, trial( where, wait, 1.0, { { 0.0, 1e6 }, { 100.0 } } ),
                   wait <= 641.7 ? Outcome::Held : Outcome::OutOfBounds );

    // A companion that is slow during ANOTHER wait does not loosen this one: frame 5 waits 300 ms from 6.2 ms on, the
    // companion takes 100 ms a unit then and 900 ms once while the later frames are visited.
    {
        FakeR4Ops ops;
        ops.clean = clean;
        ops.damaged = { 4 };
        ops.visits = { 3.0, 3.2, 300.0, 100.0 };
        ops.traceOverride = { { 6.0, 106.0, 206.0, 306.0, 406.0, 1306.0, 1406.0 }, { 100.0, 100.0, 100.0, 100.0, 100.0, 100.0 } };
        r4policy::Reference reference;
        r4policy::EntrySample s;
        const Outcome got = r4policy::runEntryTrial( ops, 4, &reference, &s );
        check( "another wait's reference", 0.0, 300.0, got, Outcome::OutOfBounds );
        ASSERT_EQ( (uint64_t)5, s.good.visit.frame );
        ASSERT_TRUE( std::abs( s.good.loadedRefMs - 100.0 ) < 1e-9 );
        ASSERT_TRUE( std::abs( s.good.mostReferences - 3.0 ) < 1e-9 );
    }

    // Adversary A2 on 8374f490 (its input): the good visit runs from 6 to 256 and the companion is descheduled from 306 to
    // 806, before it stamps the unit that ended at 306. The control stamps it at 306. Same verdict.
    for( double lastMark : { 306.0, 806.0 } )
    {
        FakeR4Ops ops;
        ops.clean = clean;
        ops.frameCount = 6;
        ops.damaged = { 4 };
        ops.visits = { 3.0, 3.0, 250.0 };
        ops.traceOverride = { { 6.0, 106.0, 206.0, lastMark }, { 100.0, 100.0, 100.0 } };
        r4policy::Reference reference;
        r4policy::EntrySample s;
        check( "descheduled after the wait", 0.0, lastMark, r4policy::runEntryTrial( ops, 4, &reference, &s ),
               Outcome::OutOfBounds );
        ASSERT_TRUE( std::abs( s.good.loadedRefMs - 100.0 ) < 1e-9 );
    }

    // Adversary A1 on 084cabcf (its input): a companion unit that runs faster than its clean time (256 to 306) and whose end
    // is stamped late. Same verdict as when it is stamped on time.
    for( double lastMark : { 306.0, 806.0 } )
    {
        FakeR4Ops ops;
        ops.clean = clean;
        ops.frameCount = 6;
        ops.damaged = { 4 };
        ops.visits = { 3.0, 3.0, 300.0 };
        ops.traceOverride = { { 6.0, 256.0, lastMark, lastMark + 100.0 }, { 150.0, 100.0, 100.0 } };
        r4policy::Reference reference;
        r4policy::EntrySample s;
        check( "a fast unit stamped late", 0.0, lastMark, r4policy::runEntryTrial( ops, 4, &reference, &s ),
               Outcome::OutOfBounds );
        ASSERT_TRUE( std::abs( s.good.load - 1.2 ) < 1e-9 );
    }

    // Adversary A8 on 8374f490 (its input): frame 5 is past its limit and frame 6 inside its own, with a larger rounded
    // margin. The visit judged is the one past its limit.
    {
        r4policy::GoodWorst worst;
        ASSERT_TRUE( r4policy::worstGoodVisit( 100.0, { { 5, 241.70000000000002, 0.0, 100.0 }, { 6, 512.2, 100.0, 335.25 } },
                                               { { 0.0, 100.0, 335.25 }, { 100.0, 100.0 } }, &worst ) );
        ASSERT_EQ( (uint64_t)5, worst.visit.frame );
        ASSERT_TRUE( !r4policy::goodVisitHolds( worst.loadedRefMs, worst.visit.ms ) );
    }
    // A7 (its input): two units in a one-reference wait. The printed load is the companion's own reading, and the wait is
    // printed in references, which the clean floor bounds.
    {
        r4policy::GoodWorst worst;
        ASSERT_TRUE( r4policy::worstGoodVisit( 100.0, { { 5, 100.0, 6.0, 106.0 } },
                                               { { 6.0, 56.0, 106.0, 156.0 }, { 100.0, 100.0, 100.0 } }, &worst ) );
        ASSERT_TRUE( std::abs( worst.load - 0.5 ) < 1e-9 && std::abs( worst.mostReferences - 1.0 ) < 1e-9 );
    }
    // A9 (its input: a companion whose units do not move the clock) and A11 (marks whose difference is not finite).
    {
        FakeR4Ops ops;
        ops.clean = clean;
        ops.frameCount = 6;
        ops.damaged = { 4 };
        ops.visits = { 3.0, 3.0, 1.0 };
        ops.load = std::numeric_limits<double>::min();
        r4policy::Reference reference;
        r4policy::EntrySample s;
        check( "a unit that takes no time", ops.load, 1.0, r4policy::runEntryTrial( ops, 4, &reference, &s ),
               Outcome::LoadReferenceFailed );
        const double most = std::numeric_limits<double>::max();
        ASSERT_TRUE( std::abs( r4policy::loadDuring( { { -most, most }, { 100.0 } }, 0.0, 100.0 ) - 1.0 ) < 1e-9 );
        ASSERT_TRUE( std::abs( r4policy::loadDuring( { { -most, most }, { 100.0 } }, 0.0, 250.0 ) - 2.5 ) < 1e-9 );
    }

    // No reference: the companion did not start, failed a unit, or its record does not cover the visits or is not times.
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const std::vector<LoadTrace> unusable = {
        { { 0.0, 50.0 }, { 50.0 } }, { { 0.0 }, {} }, { { 0.0, nan, 1e6 }, { 100.0, 100.0 } },
        { { 0.0, 1e6, 1e6 }, { 100.0, 100.0 } }, { { 0.0, 2e6, 1e6 }, { 100.0, 100.0 } }, { { 50.0, 1e6 }, { 100.0 } },
        { { nan, 1e6 }, { 100.0 } }, { { 0.0, 1e6 }, {} }, { { 0.0, 1e6 }, { 100.0, 100.0 } }, { { 0.0, 1e6 }, { 0.0 } },
        { { 0.0, 1e6 }, { -100.0 } }, { { 0.0, 1e6 }, { nan } } };
    for( int where = 0; where < 4; ++where )
        for( const LoadTrace &trace : unusable )
            check( "unusable record", 0.0, 100.0, trial( where, 100.0, 1.0, trace ), Outcome::LoadReferenceFailed );
    for( int kind = 0; kind < 2; ++kind )
    {
        FakeR4Ops ops[2];
        for( FakeR4Ops &o : ops )
        {
            o.clean = clean;
            o.damaged = { 4 };
            o.visits = { 3.0, 3.2, 100.0 };
        }
        ops[0].loadStarts = kind != 0;
        ops[0].loadOk = kind != 1;
        r4policy::Reference reference;
        std::vector<Outcome> outcomes;
        const int passing = r4policy::runRow( kR4Trials, [&]( int t ) -> Outcome
        {
            r4policy::EntrySample s;
            outcomes.push_back( r4policy::runEntryTrial( ops[t < 2 ? t : 1], 4, &reference, &s ) );
            return outcomes.back();
        } );
        check( "failed companion", 0.0, 100.0, outcomes[0], Outcome::LoadReferenceFailed );
        ASSERT_EQ( 1, passing );   // not counted: the next trial decides
    }

    // cleanWorkDuring: every unit from the one the wait starts in to the one it ends in, found by binary search. Moving the
    // marks outside the wait further out does not change the load.
    std::mt19937_64 rng( 20261224 );
    auto real = [&]( double from, double to ) { return from + ( to - from ) * (double)( rng() >> 11 ) / 9007199254740992.0; };
    for( int rep = 0; rep < 4000; ++rep )
    {
        LoadTrace t;
        t.marks = { real( 0.0, 100.0 ) };
        const int units = 1 + (int)( rng() % 8 );
        for( int i = 0; i < units; ++i )
        {
            t.cleanMs.push_back( real( 1.0, 200.0 ) );
            t.marks.push_back( t.marks.back() + t.cleanMs.back() * real( 0.8, 5.0 ) );
        }
        double a = real( t.marks.front(), t.marks.back() ), b = real( t.marks.front(), t.marks.back() );
        if( a > b ) std::swap( a, b );
        const size_t startsIn = std::upper_bound( t.marks.begin(), t.marks.end(), a ) - t.marks.begin() - 1;
        const size_t endsIn = std::lower_bound( t.marks.begin(), t.marks.end(), b ) - t.marks.begin() - 1;
        double want = 0.0;
        for( size_t i = startsIn; i <= endsIn; ++i ) want += t.cleanMs[i];
        points += 3;
        if( std::abs( r4policy::cleanWorkDuring( t, a, b ) - want ) > 1e-9 ) ++mismatches;
        LoadTrace late = t;
        const double pause = real( 0.0, 5000.0 );
        for( double &mark : late.marks )
        {
            if( mark < a ) mark -= pause;
            if( mark > b ) mark += pause;
        }
        if( std::abs( r4policy::loadDuring( late, a, b ) - r4policy::loadDuring( t, a, b ) ) > 1e-9 ) ++mismatches;
        const double before = r4policy::cleanWorkDuring( t, t.marks.front() - 1e-3, b );
        const double after = r4policy::cleanWorkDuring( t, a, t.marks.back() + 1e-3 );
        if( !std::isnan( before ) || !std::isnan( after ) ) ++mismatches;
    }
    std::fprintf( stderr, "R4 ZL2: %d points, %d mismatches\n", points, mismatches );
    ASSERT_EQ( 0, mismatches );
}

// CI-FLAKE-CORRUPT-FRAME-R4-THREE-TRIALS-1 (pure): the companion thread and the injected hold, driven with a fake unit.
// Adversary A3, A5 and A6 on 8374f490.
TEST(CorruptFramePlayback, R4_ZL3_ACompanionThatFailsIsNotCountedAndAHoldIsAlwaysReleased)
{
    using r4policy::LoadLoop;
    using r4policy::LoadTrace;
    using r4policy::Outcome;
    // A3: the first pass on any thread costs 50 ms more a unit (its scratch). No timed unit and no clean time carries it, in
    // any trial, because one warm thread does all of them.
    {
        std::atomic<double> clock( 0.0 );
        std::atomic<int> calls( 0 );
        std::mutex mutex;
        std::vector<std::thread::id> threads;
        LoadLoop loop( 4, [&]( size_t )
        {
            thread_local int onThisThread = 0;
            const double cold = onThisThread++ < 4 ? 50.0 : 0.0;
            clock = clock + 10.0 + cold;
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );   // or it could fill its record (A2 on 084cabcf)
            std::lock_guard<std::mutex> lock( mutex );
            if( threads.empty() || threads.back() != std::this_thread::get_id() ) threads.push_back( std::this_thread::get_id() );
            ++calls;
            return true;
        }, [&] { return clock.load(); } );
        for( int trial = 0; trial < kR4Trials; ++trial )
        {
            LoadTrace trace;
            const int before = calls;
            ASSERT_TRUE( loop.start() );
            ASSERT_TRUE( !loop.start() );   // already running
            while( calls < before + 3 ) std::this_thread::yield();
            ASSERT_TRUE( loop.stop( &trace ) );
            ASSERT_TRUE( !loop.stop( &trace ) );   // parked
            ASSERT_TRUE( trace.cleanMs.size() >= 3 );
            ASSERT_EQ( trace.cleanMs.size() + 1, trace.marks.size() );
            for( size_t i = 0; i < trace.cleanMs.size(); ++i )
            {
                ASSERT_TRUE( std::abs( trace.marks[i + 1] - trace.marks[i] - 10.0 ) < 1e-9 );
                ASSERT_TRUE( std::abs( trace.cleanMs[i] - 10.0 ) < 1e-9 );
            }
        }
        ASSERT_EQ( (size_t)1, threads.size() );
    }
    // A6: every way the companion can fail reaches the trial as LoadReferenceFailed, never as an exception.
    struct LoopOps : FakeR4Ops
    {
        LoadLoop *loop = nullptr;
        std::function<bool()> waitFor;
        bool startLoad()
        {
            const bool started = loop->start();
            while( started && waitFor && !waitFor() ) std::this_thread::yield();
            return started;
        }
        bool stopLoad( LoadTrace *trace ) { return loop->stop( trace ); }
    };
    const int warmCalls = 2 * ( LoadLoop::kWarmPasses + LoadLoop::kCleanPasses );
    struct Failure { const char *what; bool refuseThread; int failAt; int throwAt; size_t capacity; };
    const Failure failures[] = { { "no thread", true, -1, -1, 1000 },
                                 { "a unit fails while warming", false, 1, -1, 1000 },
                                 { "a unit throws while warming", false, -1, 1, 1000 },
                                 { "a unit fails", false, warmCalls + 3, -1, 1000 },
                                 { "a unit throws", false, -1, warmCalls + 3, 1000 },
                                 { "a full record", false, -1, -1, 3 },
                                 { "a record that cannot be allocated", false, -1, -1, std::numeric_limits<size_t>::max() / 2 } };
    for( const Failure &f : failures )
    {
        std::atomic<int> calls( 0 );
        std::atomic<bool> stopped( false );
        LoadLoop::Launch refuse = []( std::function<void()> ) -> std::thread
        { throw std::system_error( std::make_error_code( std::errc::resource_unavailable_try_again ) ); };
        LoadLoop loop( 2, [&]( size_t )
        {
            const int call = calls++;
            if( call >= warmCalls + 3 ) stopped = true;
            if( call == f.throwAt ) throw std::bad_alloc();
            return call != f.failAt;
        }, [&] { return (double)calls; }, f.refuseThread ? refuse : LoadLoop::Launch( LoadLoop::launchThread ), f.capacity );
        LoopOps ops;
        ops.clean = 100.0;
        ops.damaged = { 4 };
        ops.visits = { 3.0, 3.2, 100.0 };
        ops.loop = &loop;
        ops.waitFor = [&] { return stopped || calls >= warmCalls + 3; };
        r4policy::Reference reference;
        r4policy::EntrySample s;
        const Outcome got = r4policy::runEntryTrial( ops, 4, &reference, &s );
        if( got != Outcome::LoadReferenceFailed ) std::fprintf( stderr, "R4 ZL3 %s: %s\n", f.what, r4policy::outcomeName( got ) );
        ASSERT_TRUE( got == Outcome::LoadReferenceFailed );
        ASSERT_TRUE( r4policy::trialMayContinue( got ) );
    }
    // A5: a hold whose releasing thread the host refuses is never put in force, and a hold or a visit that throws is let go.
    for( int kind = 0; kind < 4; ++kind )
    {
        std::atomic<int> held( 0 ), letGo( 0 );
        bool threw = false, visited = false;
        try
        {
            const double ms = r4policy::visitDuringHold(
                [&]
                {
                    held = 1;
                    if( kind == 1 ) throw std::runtime_error( "hold" );
                },
                [&]
                {
                    held = 0;
                    ++letGo;
                },
                [&]
                {
                    visited = true;
                    if( kind == 2 ) throw std::runtime_error( "visit" );
                    while( held ) std::this_thread::yield();   // waits out the hold, as the reader does
                    return 7.0;
                },
                20.0,
                [&]( std::function<void()> body ) -> std::thread
                {
                    if( kind == 0 ) throw std::system_error( std::make_error_code( std::errc::resource_unavailable_try_again ) );
                    return std::thread( body );
                } );
            ASSERT_EQ( 7.0, ms );
        }
        catch( const std::runtime_error & )   // std::system_error is one
        {
            threw = true;
        }
        ASSERT_EQ( kind != 3, threw );
        ASSERT_EQ( 0, (int)held );
        ASSERT_EQ( kind == 0 ? 0 : 1, (int)letGo );
        ASSERT_EQ( kind >= 2, visited );
    }
}

// Adversary A2 on 5c647142 (live): a trial whose cache workers cannot allocate (mlvCacheSetAllocationFailureForTesting;
// the same outcome as both worker launches failing) renders every good frame on the foreground. Its timings may well
// fit the bounds, but it did not exercise the cache path R4 is about, so it is refused, never counted as a pass.
TEST(CorruptFramePlayback, R4_ZA2_ATrialWithoutCacheWorkersIsRefused)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string path = ws.build( Damage::C1_SoiOverwritten, 4 );
    ASSERT_TRUE( !path.empty() );
    struct Restore
    {
        ~Restore() { mlvCacheSetAllocationFailureForTesting( 0 ); }
    } restore;
    LoadCompanion companion( ws.cleanPath() );
    mlvCacheSetAllocationFailureForTesting( 1 );
    r4policy::Reference reference;
    const r4policy::Outcome outcome = runLiveEntryTrial( path, 4, &companion, &reference, 0 );
    mlvCacheSetAllocationFailureForTesting( 0 );
    ASSERT_TRUE( outcome == r4policy::Outcome::NoCache );
}

// R4 bound policy, pure (CI-FLAKE-CORRUPT-FRAME-R4-WORSTGOOD-TIMING-1 RED): the samples are the printed R4 lines of
// hosted runs. Trial 0 is the failing run 48969435963 job 150617461263 (clean 356.6, bad 3.0 / 3.2, worst good 774.9:
// out of the unchanged budget by 20 ms); trial 1 is green run 49154667604 (242.4, 2.1 / 1.8, 473.3). One contended
// trial must not fail the row when a later independent trial holds every bound.
TEST(CorruptFramePlayback, R4_ZBoundPolicy_AContendedTrialIsMeasuredAgain)
{
    // The budget is not widened: the failing sample is still out of bounds, and the green one is within them.
    ASSERT_TRUE( !entryBoundsHold( 356.6, 3.0, 3.2, 774.9 ) );
    ASSERT_TRUE( entryBoundsHold( 242.4, 2.1, 1.8, 473.3 ) );
    FakeR4Ops hosted[2];
    hosted[0].clean = 356.6;
    hosted[0].visits = { 3.0, 3.2, 774.9, 100.0 };
    hosted[1].clean = 242.4;
    hosted[1].visits = { 2.1, 1.8, 473.3, 100.0 };
    for( FakeR4Ops &h : hosted ) h.damaged = { 4 };
    r4policy::Reference reference;
    int calls = 0;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        ++calls;
        r4policy::EntrySample s;
        return r4policy::runEntryTrial( hosted[trial < 2 ? trial : 1], 4, &reference, &s );
    } );
    std::fprintf( stderr, "R4 policy: contended first trial, passing trial index %d after %d trial(s) (budget %d)\n",
                  passing, calls, kR4Trials );
    ASSERT_EQ( 1, passing );
    ASSERT_EQ( 2, calls );
}

// R4 bound policy, pure: what R4 proves is kept. A stall (every trial's worst good frame several renders long, or a
// bad frame that waits) fails every trial, so the row fails after exactly kR4Trials trials; so does a second visit to a
// known-bad frame that waits, and a span or seek past two renders.
TEST(CorruptFramePlayback, R4_ZBoundPolicy_AStallFailsEveryTrial)
{
    int calls = 0;
    const int stalled = r4policy::runRow( kR4Trials, [&]( int ) -> r4policy::Outcome
    {
        ++calls;
        return entryBoundsHold( 356.6, 3.0, 3.2, 2400.0 )   // waited out the whole cache window
                   ? r4policy::Outcome::Held
                   : r4policy::Outcome::OutOfBounds;
    } );
    ASSERT_EQ( -1, stalled );
    ASSERT_EQ( kR4Trials, calls );
    ASSERT_TRUE( kR4Trials >= 1 && kR4Trials <= 3 );   // the stated retry budget
    ASSERT_TRUE( !entryBoundsHold( 356.6, 3.0, 41.8, 400.0 ) );    // second visit to a known-bad frame waited
    ASSERT_TRUE( !entryBoundsHold( 356.6, 398.4, 3.2, 400.0 ) );   // first visit past one clean render
    ASSERT_TRUE( !spanBoundsHold( 391.8, 825.4, 475.5 ) );         // a call into the span past two renders
    ASSERT_TRUE( !spanBoundsHold( 391.8, 416.6, 825.4 ) );         // the seek past two renders
    ASSERT_TRUE( spanBoundsHold( 391.8, 416.6, 475.5 ) );          // the failing run's own span row, within bounds
}

// Adversary A1 on 5c647142 (pure, its input): the same 2400 ms stall in both trials, the retry measuring a slow
// (1300 ms) clean render. Held to its own clean render the retry passed (bound 2641.7 ms); every trial is now held to
// the lowest clean render seen so far (356.6 ms: bound 754.9 ms), so the stall fails both trials. The span row's
// sibling input (the same reference rule, a 900 ms seek in both trials, the retry's clean render 1300 ms) too.
TEST(CorruptFramePlayback, R4_ZA1_ASlowCleanRenderOnARetryDoesNotLoosenTheBound)
{
    FakeR4Ops trials[2];
    trials[0].clean = 356.6;
    trials[1].clean = 1300.0;
    for( FakeR4Ops &t : trials )
    {
        t.visits = { 3.0, 3.2, 2400.0 };
        t.damaged = { 4 };
    }
    r4policy::Reference reference;
    const int entry = r4policy::runRow( 2, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::EntrySample s;
        return r4policy::runEntryTrial( trials[trial], 4, &reference, &s );
    } );
    std::fprintf( stderr, "R4 A1 entry: passing trial %d, reference %.1f ms\n", entry, reference.ms );
    ASSERT_EQ( -1, entry );

    FakeR4Ops spans[2];
    spans[0].clean = 391.8;
    spans[1].clean = 1300.0;
    for( FakeR4Ops &t : spans )
    {
        t.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 900.0 };   // frames 3..7, then the seek
        t.damaged = { 4, 5, 6, 7 };
    }
    r4policy::Reference spanReference;
    const int span = r4policy::runRow( 2, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::SpanSample s;
        return r4policy::runSpanTrial( spans[trial], 4, 7, 12, &spanReference, &s );
    } );
    std::fprintf( stderr, "R4 A1 span: passing trial %d, reference %.1f ms\n", span, spanReference.ms );
    ASSERT_EQ( -1, span );
}

// Adversary A2 on 5c647142 (pure): a trial in which the cache never held a frame (the replacement malloc failed) or no
// good frame came from a cache worker is refused, whatever its timings (here [356.6, 3, 3.2, 400], within bounds).
TEST(CorruptFramePlayback, R4_ZA2_ATrialThatDidNotExerciseTheCacheIsRefused)
{
    FakeR4Ops noBlock;
    noBlock.clean = 356.6;
    noBlock.visits = { 3.0, 3.2, 400.0 };
    noBlock.damaged = { 4 };
    noBlock.cacheHolds = false;
    r4policy::Reference reference;
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( noBlock, 4, &reference, &s ) == r4policy::Outcome::NoCache );

    FakeR4Ops noWorkers = noBlock;
    noWorkers.cacheHolds = true;
    noWorkers.cacheEverything = false;
    noWorkers.next = 0;
    noWorkers.visitsToBad.clear();
    ASSERT_TRUE( r4policy::runEntryTrial( noWorkers, 4, &reference, &s ) == r4policy::Outcome::NoCache );

    FakeR4Ops spanNoWorkers;
    spanNoWorkers.clean = 391.8;
    spanNoWorkers.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    spanNoWorkers.damaged = { 4, 5, 6, 7 };
    spanNoWorkers.cacheEverything = false;
    r4policy::Reference spanReference;
    r4policy::SpanSample span;
    ASSERT_TRUE( r4policy::runSpanTrial( spanNoWorkers, 4, 7, 12, &spanReference, &span ) ==
                 r4policy::Outcome::NoCache );
}

// Adversary A1 on b21ab6aa (pure, its input): a worker published only frame 0, which neither row times, then the
// workers exited; entry [356.6, 3, 3.2, 400] and span worst 400 / seek 400 are within bounds. Only a TIMED good frame
// served by a cache worker counts, so both trials are refused.
TEST(CorruptFramePlayback, R4_ZA1b_OnlyAnUntimedFrameCachedIsRefused)
{
    FakeR4Ops entry;
    entry.clean = 356.6;
    entry.visits = { 3.0, 3.2, 400.0 };
    entry.damaged = { 4 };
    entry.cacheEverything = false;
    entry.cachedOnly = { 0 };
    r4policy::Reference reference;
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( entry, 4, &reference, &s ) == r4policy::Outcome::NoCache );

    FakeR4Ops span;
    span.clean = 356.6;
    span.visits = { 400.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    span.damaged = { 4, 5, 6, 7 };
    span.cacheEverything = false;
    span.cachedOnly = { 0 };
    r4policy::Reference spanReference;
    r4policy::SpanSample spanSample;
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &spanSample ) ==
                 r4policy::Outcome::NoCache );
    span.cachedOnly = { 12 };   // the seek target was served by a worker: counted
    span.next = 0;
    span.visitsToBad.clear();   // a fresh trial is a fresh open (span comparability reads the registry since r2)
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &spanSample ) == r4policy::Outcome::Held );
}

// Adversary A4 on b21ab6aa (pure, its input): a delayed BAD mark (800 ms) is timed in trial 1 (frame 4 unknown before
// its first visit: out of bounds); in trial 2 the open's prefetch already marked frame 4, so the same delay ran untimed
// and the trial's timings fit. A retry is counted only when the bad frame's state before its first visit matches the
// first trial's, so the row fails; trials in the first trial's state still count.
TEST(CorruptFramePlayback, R4_ZA4_ARetryThatSkippedTheTimedFirstDecodeIsNotCounted)
{
    FakeR4Ops trials[3];
    trials[0].visits = { 803.0, 3.2, 400.0 };
    trials[1].visits = { 3.0, 3.2, 400.0 };
    trials[1].badBeforeVisits = true;
    trials[2] = trials[1];
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4 };
    }
    r4policy::Reference reference;
    std::vector<r4policy::Outcome> outcomes;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::EntrySample s;
        outcomes.push_back( r4policy::runEntryTrial( trials[trial], 4, &reference, &s ) );
        return outcomes.back();
    } );
    std::fprintf( stderr, "R4 A4: row verdict %d after %zu trial(s)\n", passing, outcomes.size() );
    // Since pass-3 A2 on 93fb8829 the timed 803 ms first visit is itself refused (a stall, never retried), and since
    // pass-4 A6 on ed43b75e no later trial runs after it (runRow, not a boolean adapter).
    ASSERT_EQ( -2, passing );
    ASSERT_EQ( (size_t)1, outcomes.size() );
    ASSERT_TRUE( outcomes[0] == r4policy::Outcome::BadFrameStalled );
    // A prefetch-marked retry after a contended first trial (800 ms worst good frame) is still not counted.
    FakeR4Ops contended = trials[0];
    contended.visits = { 3.0, 3.2, 800.0 };
    contended.next = 0;
    contended.visitsToBad.clear();
    FakeR4Ops marked = trials[1];
    marked.next = 0;
    r4policy::Reference markedReference;
    r4policy::EntrySample sample;
    ASSERT_TRUE( r4policy::runEntryTrial( contended, 4, &markedReference, &sample ) == r4policy::Outcome::OutOfBounds );
    ASSERT_TRUE( r4policy::runEntryTrial( marked, 4, &markedReference, &sample ) == r4policy::Outcome::NotComparable );

    FakeR4Ops same = trials[1];   // the first trial's state (prefetch-marked) in both: the retry counts
    same.next = 0;
    FakeR4Ops slow = same;
    slow.visits = { 3.0, 3.2, 900.0 };
    r4policy::Reference sameReference;
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( slow, 4, &sameReference, &s ) == r4policy::Outcome::OutOfBounds );
    ASSERT_TRUE( r4policy::runEntryTrial( same, 4, &sameReference, &s ) == r4policy::Outcome::Held );
}

// Adversary A3 on 5c647142 (pure, its input): visit 1 leaves frame 4 UNKNOWN (its encoded-input malloc failed) and visit
// 2 decodes it and marks it BAD. The check after both visits passed; the second visit did not measure the known-bad
// path (no decode, no cache wait), so the trial is refused when frame 4 is not known bad right after visit 1.
TEST(CorruptFramePlayback, R4_ZA3_TheBadFrameMustBeKnownBadBeforeTheSecondVisit)
{
    FakeR4Ops late;
    late.clean = 356.6;
    late.visits = { 3.0, 3.2, 400.0 };
    late.damaged = { 4 };
    late.badAfterVisits = 2;
    r4policy::Reference reference;
    r4policy::EntrySample s;
    const r4policy::Outcome outcome = r4policy::runEntryTrial( late, 4, &reference, &s );
    std::fprintf( stderr, "R4 A3: %s\n", r4policy::outcomeName( outcome ) );
    ASSERT_TRUE( outcome == r4policy::Outcome::BadFrameNotKnownBad );
    ASSERT_EQ( (size_t)1, (size_t)( late.next ) );   // refused before the second visit ran

    FakeR4Ops prompt = late;   // marked on visit 1: the protocol runs to the end and holds
    prompt.badAfterVisits = 1;
    prompt.next = 0;
    prompt.visitsToBad.clear();
    ASSERT_TRUE( r4policy::runEntryTrial( prompt, 4, &reference, &s ) == r4policy::Outcome::Held );
}

// Adversary A1 on 93fb8829 (pure, the row level): a trial that is NOT COUNTED (its bad frame was in another state before
// the timed first visit than trial 1's) must not fail the row; the next comparable trial still counts. Trial 1 is
// contended on a good frame (800 ms worst good: out of bounds), trial 2 is not comparable, trial 3 holds.
TEST(CorruptFramePlayback, R4_ZA1r2_ANotCountedTrialDoesNotFailTheRow)
{
    FakeR4Ops trials[3];
    trials[0].visits = { 3.0, 3.2, 800.0 };
    trials[1].visits = { 3.0, 3.2, 400.0 };
    trials[1].badBeforeVisits = true;
    trials[2].visits = { 3.0, 3.2, 400.0 };
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4 };
    }
    r4policy::Reference reference;
    std::vector<r4policy::Outcome> outcomes;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::EntrySample s;
        outcomes.push_back( r4policy::runEntryTrial( trials[trial], 4, &reference, &s ) );
        return outcomes.back();
    } );
    std::fprintf( stderr, "R4 A1r2: passing trial %d after %zu trial(s)\n", passing, outcomes.size() );
    ASSERT_EQ( 2, passing );
    ASSERT_TRUE( outcomes[1] == r4policy::Outcome::NotComparable );
}

// Adversary A2 on 93fb8829 (pure, its input): an 800 ms delayed BAD mark timed in trial 1's first visit (803 ms); in
// the retry the probe read UNKNOWN but BAD was published before the timer started, so its first visit took the
// known-bad shortcut (3 ms) and it looked comparable. A bad-frame visit past its bound is a stall, refused at once,
// whatever a later trial or a racy probe reads: the row fails after trial 1.
TEST(CorruptFramePlayback, R4_ZA2r2_ASlowBadFrameVisitFailsTheRowAtOnce)
{
    FakeR4Ops trials[2];
    trials[0].visits = { 803.0, 3.2, 400.0 };
    trials[1].visits = { 3.0, 3.2, 400.0 };
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4 };
    }
    r4policy::Reference reference;
    std::vector<r4policy::Outcome> outcomes;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::EntrySample s;
        outcomes.push_back( r4policy::runEntryTrial( trials[trial < 2 ? trial : 1], 4, &reference, &s ) );
        return outcomes.back();
    } );
    std::fprintf( stderr, "R4 A2r2: row verdict %d after %zu trial(s)\n", passing, outcomes.size() );
    ASSERT_EQ( -2, passing );
    ASSERT_EQ( (size_t)1, outcomes.size() );
    ASSERT_TRUE( outcomes[0] == r4policy::Outcome::BadFrameStalled );
    // The second visit (known bad: no decode, no wait) past 41.7 ms is out of bounds: counted and retried in a fresh open
    // (r5, pass-8 A1: it costs about 3 ms, so one 40 ms scheduler pause reads as a stall); a wait in the known-bad path
    // recurs in every trial and fails the row after kR4Trials of them (R4_ZA1p8_...).
    FakeR4Ops second;
    second.clean = 356.6;
    second.damaged = { 4 };
    second.visits = { 3.0, 41.8, 400.0 };
    r4policy::Reference secondReference;
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( second, 4, &secondReference, &s ) == r4policy::Outcome::OutOfBounds );
}

// Adversary A3 on 93fb8829 (pure, its input): span 4..7, seek 12. Trial 1 times a 900 ms stall in damaged frame 4;
// the retry found every span frame premarked and took the shortcut everywhere. A damaged-span visit past two renders is
// a stall, refused at once. And the span row now has the entry row's comparability rule: trial 1 contended on the seek
// (a good frame) with no span frame known bad before the visits, a retry with the span premarked is not counted.
TEST(CorruptFramePlayback, R4_ZA3r2_ASlowDamagedSpanVisitFailsTheRowAtOnce)
{
    FakeR4Ops trials[2];
    trials[0].visits = { 100.0, 900.0, 3.0, 3.0, 3.0, 400.0 };
    trials[1].visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    trials[1].badBeforeVisits = true;
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4, 5, 6, 7 };
    }
    r4policy::Reference reference;
    std::vector<r4policy::Outcome> outcomes;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::SpanSample s;
        outcomes.push_back( r4policy::runSpanTrial( trials[trial < 2 ? trial : 1], 4, 7, 12, &reference, &s ) );
        return outcomes.back();
    } );
    std::fprintf( stderr, "R4 A3r2: row verdict %d after %zu trial(s)\n", passing, outcomes.size() );
    ASSERT_EQ( -2, passing );
    ASSERT_TRUE( outcomes[0] == r4policy::Outcome::BadFrameStalled );

    FakeR4Ops seek[2];
    seek[0].visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 900.0 };   // the seek (good frame 12) contended
    seek[1].visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    seek[1].badBeforeVisits = true;
    for( FakeR4Ops &t : seek )
    {
        t.clean = 356.6;
        t.damaged = { 4, 5, 6, 7 };
    }
    r4policy::Reference seekReference;
    r4policy::SpanSample s;
    ASSERT_TRUE( r4policy::runSpanTrial( seek[0], 4, 7, 12, &seekReference, &s ) == r4policy::Outcome::OutOfBounds );
    ASSERT_TRUE( r4policy::runSpanTrial( seek[1], 4, 7, 12, &seekReference, &s ) == r4policy::Outcome::NotComparable );
}

// Adversary A4 on 93fb8829 (pure, its input): a worker published eligible frame 5 (entry) or 3 (span) only AFTER the
// foreground had rendered it itself, so a residency read after the visits counted a visit no worker served. What
// counts is whether the visit itself was served by a cache worker (LiveR4Ops reads it from the visit: no foreground
// debayer, a picture, not the foreground's own last frame).
TEST(CorruptFramePlayback, R4_ZA4r2_AFramePublishedAfterAForegroundRenderIsNotCounted)
{
    FakeR4Ops entry;
    entry.clean = 356.6;
    entry.visits = { 3.0, 3.2, 650.0 };
    entry.damaged = { 4 };
    entry.cacheEverything = false;
    entry.cachedOnly = { 5 };
    entry.servedFollowsCache = false;
    r4policy::Reference reference;
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( entry, 4, &reference, &s ) == r4policy::Outcome::NoCache );
    FakeR4Ops served = entry;   // the same trial with frame 5 served by a worker: counted
    served.next = 0;
    served.visitsToBad.clear();
    served.servedOnly = { 5 };
    ASSERT_TRUE( r4policy::runEntryTrial( served, 4, &reference, &s ) == r4policy::Outcome::Held );

    FakeR4Ops span;
    span.clean = 356.6;
    span.visits = { 650.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    span.damaged = { 4, 5, 6, 7 };
    span.cacheEverything = false;
    span.cachedOnly = { 3, 12 };
    span.servedFollowsCache = false;
    r4policy::Reference spanReference;
    r4policy::SpanSample spanSample;
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &spanSample ) == r4policy::Outcome::NoCache );
}

// Adversary A5 on 93fb8829 (pure, its input): trial 1 valid (356.6 ms clean, 774.9 ms worst good: out of bounds), trial
// 2's clean render fails in 1 ms (a one-shot float-scratch allocation failure), trial 3 valid (356.6 ms, 400 ms). A
// failed clean render is not counted and never enters the reference, so trial 3 is held to 356.6 ms and passes.
TEST(CorruptFramePlayback, R4_ZA5r2_AFailedCleanRenderNeverEntersTheReference)
{
    FakeR4Ops trials[3];
    trials[0].clean = 356.6;
    trials[0].visits = { 3.0, 3.2, 774.9 };
    trials[1].clean = 1.0;
    trials[1].cleanOk = false;
    trials[1].visits = { 3.0, 3.2, 400.0 };
    trials[2].clean = 356.6;
    trials[2].visits = { 3.0, 3.2, 400.0 };
    for( FakeR4Ops &t : trials ) t.damaged = { 4 };
    r4policy::Reference reference;
    std::vector<r4policy::Outcome> outcomes;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::EntrySample s;
        outcomes.push_back( r4policy::runEntryTrial( trials[trial], 4, &reference, &s ) );
        return outcomes.back();
    } );
    std::fprintf( stderr, "R4 A5r2: passing trial %d, reference %.1f ms\n", passing, reference.ms );
    ASSERT_EQ( 2, passing );
    ASSERT_TRUE( outcomes[1] == r4policy::Outcome::CleanRenderFailed );
    ASSERT_TRUE( reference.ms == 356.6 );
    // The span sibling: a failed clean render is not admitted either.
    FakeR4Ops span;
    span.clean = 1.0;
    span.cleanOk = false;
    span.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    span.damaged = { 4, 5, 6, 7 };
    r4policy::Reference spanReference;
    r4policy::SpanSample spanSample;
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &spanSample ) ==
                 r4policy::Outcome::CleanRenderFailed );
    ASSERT_TRUE( !spanReference.seen );
}

// Advisory A7 on 93fb8829 (pure, its input): a NaN visit time was dropped by the maximum and the trial held. Any
// non-finite time refuses the trial; a non-finite clean render is a failed one.
TEST(CorruptFramePlayback, R4_ZA7r2_ANonFiniteTimingIsRefused)
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    FakeR4Ops entry;
    entry.clean = 356.6;
    entry.visits = { 3.0, 3.2, nan };
    entry.damaged = { 4 };
    r4policy::Reference reference;
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( entry, 4, &reference, &s ) == r4policy::Outcome::TimingNotFinite );
    FakeR4Ops span;
    span.clean = 356.6;
    span.visits = { nan, 3.0, 3.0, 3.0, 3.0, 400.0 };
    span.damaged = { 4, 5, 6, 7 };
    r4policy::Reference spanReference;
    r4policy::SpanSample spanSample;
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &spanSample ) ==
                 r4policy::Outcome::TimingNotFinite );
    FakeR4Ops cleanNan = entry;
    cleanNan.clean = std::numeric_limits<double>::infinity();
    cleanNan.visits = { 3.0, 3.2, 400.0 };
    cleanNan.next = 0;
    cleanNan.visitsToBad.clear();
    r4policy::Reference cleanReference;
    ASSERT_TRUE( r4policy::runEntryTrial( cleanNan, 4, &cleanReference, &s ) == r4policy::Outcome::CleanRenderFailed );
    ASSERT_TRUE( !cleanReference.seen );
}

// Advisory A8 on 93fb8829 (pure, its input): frames outside the clip (frameCount 16: entry k = 16, a k with no good
// frame after it, span seek 16, spanFirst 0, a seek inside the span) are refused before any visit.
TEST(CorruptFramePlayback, R4_ZA8r2_FramesOutsideTheClipAreRefused)
{
    for( uint64_t k : { (uint64_t)16, (uint64_t)15, (uint64_t)~0ull } )
    {
        FakeR4Ops entry;
        entry.clean = 356.6;
        entry.visits = { 3.0, 3.2, 400.0 };
        entry.damaged = { k };
        r4policy::Reference reference;
        r4policy::EntrySample s;
        ASSERT_TRUE( r4policy::runEntryTrial( entry, k, &reference, &s ) == r4policy::Outcome::InvalidFrames );
        ASSERT_EQ( (size_t)0, entry.next );
    }
    struct SpanCase { uint64_t first, last, seek; };
    for( const SpanCase c : { SpanCase{ 4, 7, 16 }, SpanCase{ 0, 3, 12 }, SpanCase{ 4, 7, 6 }, SpanCase{ 7, 4, 12 },
                              SpanCase{ 4, 16, 12 } } )
    {
        FakeR4Ops span;
        span.clean = 356.6;
        span.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
        span.damaged = { 4, 5, 6, 7 };
        r4policy::Reference reference;
        r4policy::SpanSample s;
        ASSERT_TRUE( r4policy::runSpanTrial( span, c.first, c.last, c.seek, &reference, &s ) ==
                     r4policy::Outcome::InvalidFrames );
        ASSERT_EQ( (size_t)0, span.next );
        ASSERT_EQ( (uint64_t)0, span.outOfRangeVisits );
    }
}

// TIMING-BOUND SWEEP (CI-FLAKE-CORRUPT-FRAME-R4-WORSTGOOD-TIMING-1 r2): every timing input of both trial protocols, swept
// from 0 to three times its bound in 1/40 steps plus the bound itself and the next double above it, for three clean
// references (100, 242.4, 356.6 ms), against an oracle written from the stated budgets: a bad-frame visit past its bound
// is a stall (refused, never retried), a good-frame visit past its bound is out of bounds (retried), anything else
// holds. The retry budget is swept too: k contended trials before a holding one pass at trial k for k < kR4Trials and
// fail the row after exactly kR4Trials trials otherwise; a stall in trial k ends the row after k + 1 trials.
TEST(CorruptFramePlayback, R4_Sweep_EveryTimingInputAcrossItsBound)
{
    using r4policy::Outcome;
    int points = 0;
    int mismatches = 0;
    auto check = [&]( const char *what, double ref, double x, Outcome got, Outcome want )
    {
        ++points;
        if( got != want )
        {
            ++mismatches;
            if( mismatches <= 10 )
                std::fprintf( stderr, "R4 sweep MISMATCH %s ref %.3f x %.6f: got %s, want %s\n", what, ref, x,
                              r4policy::outcomeName( got ), r4policy::outcomeName( want ) );
        }
    };
    for( double ref : { 100.0, 242.4, 356.6 } )
    {
        // Pass-5 A6 on 6f72c6e5: the oracle's slack is the literal budget, never r4policy::kSlackMs, so a mutated slack
        // moves the policy and not the oracle.
        const double kPinnedSlackMs = 41.7;
        const double firstBound = ref + kPinnedSlackMs;
        const double secondBound = kPinnedSlackMs;
        const double twoRenders = 2.0 * ref + kPinnedSlackMs;
        auto sweep = [&]( double bound, auto body )
        {
            for( int step = 0; step <= 120; ++step ) body( bound * step / 40.0 );
            body( bound );
            body( std::nextafter( bound, 1e300 ) );
        };
        // Entry visits in call order: frame 4 twice, then good frames 5..15 (index 2..12); `goodAt` (5..15, or 0 for
        // none) is the one good frame given `good`, every other good frame takes `ref`. Pass-4 A7 on ed43b75e: every
        // good and every damaged position is swept on its own, so a protocol that drops one position from its maximum
        // fails the sweep.
        auto entry = [&]( double first, double second, uint64_t goodAt, double good ) -> Outcome
        {
            FakeR4Ops ops;
            ops.clean = ref;
            ops.visits = { first, second };
            for( uint64_t f = 5; f < 16; ++f ) ops.visits.push_back( f == goodAt ? good : ref );
            ops.damaged = { 4 };
            r4policy::Reference reference;
            r4policy::EntrySample s;
            return r4policy::runEntryTrial( ops, 4, &reference, &s );
        };
        // Span visits in call order: frame 3, frames 4..7, the seek to 12; `damagedAt` (4..7, or 0) takes `damagedVisit`.
        auto span = [&]( double before, uint64_t damagedAt, double damagedVisit, double seek ) -> Outcome
        {
            FakeR4Ops ops;
            ops.clean = ref;
            ops.visits = { before };
            for( uint64_t f = 4; f <= 7; ++f ) ops.visits.push_back( f == damagedAt ? damagedVisit : 3.0 );
            ops.visits.push_back( seek );
            ops.damaged = { 4, 5, 6, 7 };
            r4policy::Reference reference;
            r4policy::SpanSample s;
            return r4policy::runSpanTrial( ops, 4, 7, 12, &reference, &s );
        };
        sweep( firstBound, [&]( double x ) {
            check( "entry first visit", ref, x, entry( x, 3.2, 0, ref ),
                   x <= firstBound ? Outcome::Held : Outcome::BadFrameStalled );
        } );
        // r5 (pass-8 A1): the second visit to the known-bad frame past its 41.7 ms is a counted, retried verdict.
        sweep( secondBound, [&]( double x ) {
            check( "entry second visit", ref, x, entry( 3.0, x, 0, ref ),
                   x <= secondBound ? Outcome::Held : Outcome::OutOfBounds );
        } );
        sweep( twoRenders, [&]( double x ) {
            for( uint64_t goodAt = 5; goodAt < 16; ++goodAt )
                check( "entry good frame", ref, x, entry( 3.0, 3.2, goodAt, x ),
                       x <= twoRenders ? Outcome::Held : Outcome::OutOfBounds );
            check( "span frame before", ref, x, span( x, 0, 3.0, ref ),
                   x <= twoRenders ? Outcome::Held : Outcome::OutOfBounds );
            for( uint64_t damagedAt = 4; damagedAt <= 7; ++damagedAt )
                check( "span damaged visit", ref, x, span( ref, damagedAt, x, ref ),
                       x <= twoRenders ? Outcome::Held : Outcome::BadFrameStalled );
            check( "span seek", ref, x, span( ref, 0, 3.0, x ),
                   x <= twoRenders ? Outcome::Held : Outcome::OutOfBounds );
        } );
    }
    // The retry budget: `contended` out-of-bounds trials (worst good 800 ms on 356.6) before holding ones.
    for( int contended = 0; contended <= kR4Trials + 1; ++contended )
    {
        r4policy::Reference reference;
        int calls = 0;
        const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> Outcome
        {
            ++calls;
            FakeR4Ops ops;
            ops.clean = 356.6;
            ops.visits = { 3.0, 3.2, trial < contended ? 800.0 : 400.0 };
            ops.damaged = { 4 };
            r4policy::EntrySample s;
            return r4policy::runEntryTrial( ops, 4, &reference, &s );
        } );
        ++points;
        const bool ok = contended < kR4Trials ? ( passing == contended && calls == contended + 1 )
                                              : ( passing == -1 && calls == kR4Trials );
        if( !ok ) ++mismatches;
        // A stall in trial `contended` (when it runs) ends the row at once.
        reference = r4policy::Reference();
        calls = 0;
        const int stalled = r4policy::runRow( kR4Trials, [&]( int trial ) -> Outcome
        {
            ++calls;
            FakeR4Ops ops;
            ops.clean = 356.6;
            ops.visits = { trial == contended ? 803.0 : 3.0, 3.2, trial < contended ? 800.0 : 400.0 };
            ops.damaged = { 4 };
            r4policy::EntrySample s;
            return r4policy::runEntryTrial( ops, 4, &reference, &s );
        } );
        ++points;
        const bool stallOk = contended < kR4Trials ? ( stalled == -2 && calls == contended + 1 )
                                                   : ( stalled == -1 && calls == kR4Trials );
        if( !stallOk ) ++mismatches;
    }
    std::fprintf( stderr, "R4 sweep: %d points, %d mismatches\n", points, mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Adversary A2 on ed43b75e (pure, its input): trial 1 times the bad frame's slow path (300 ms: within one render) and
// is contended on a good frame (800 ms); in the retry the probe read UNKNOWN, a worker published BAD before the timer,
// and the timed first visit took the known-bad shortcut. The comparability key now comes from the timed visit itself
// (did it take the shortcut), never from a probe before it, so the retry is not counted. The span sibling: frame 4 is
// marked during the retry's frame-3 visit.
TEST(CorruptFramePlayback, R4_ZA2p4_ARetryWhoseFirstVisitTookTheShortcutIsNotCounted)
{
    FakeR4Ops trials[2];
    trials[0].visits = { 300.0, 3.2, 800.0 };
    trials[1].visits = { 3.0, 3.2, 400.0 };
    trials[1].markedBeforeTimer = { 4 };
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4 };
    }
    r4policy::Reference reference;
    std::vector<r4policy::Outcome> outcomes;
    const int passing = r4policy::runRow( 2, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::EntrySample s;
        outcomes.push_back( r4policy::runEntryTrial( trials[trial], 4, &reference, &s ) );
        return outcomes.back();
    } );
    std::fprintf( stderr, "R4 A2p4 entry: row verdict %d after %zu trial(s)\n", passing, outcomes.size() );
    ASSERT_EQ( -1, passing );
    ASSERT_TRUE( outcomes[1] == r4policy::Outcome::NotComparable );

    FakeR4Ops spans[2];
    spans[0].visits = { 100.0, 300.0, 3.0, 3.0, 3.0, 800.0 };
    spans[1].visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    spans[1].markedBeforeTimer = { 4 };
    for( FakeR4Ops &t : spans )
    {
        t.clean = 356.6;
        t.damaged = { 4, 5, 6, 7 };
    }
    r4policy::Reference spanReference;
    r4policy::SpanSample s;
    ASSERT_TRUE( r4policy::runSpanTrial( spans[0], 4, 7, 12, &spanReference, &s ) == r4policy::Outcome::OutOfBounds );
    ASSERT_TRUE( r4policy::runSpanTrial( spans[1], 4, 7, 12, &spanReference, &s ) == r4policy::Outcome::NotComparable );
}

// Adversary A3 on ed43b75e (pure, its input): span 4..7, seek 12, frame 4 takes 900 ms (past two renders). The trial is
// refused right after that visit: no later span frame and no seek runs, so a waiting seek cannot postpone the verdict.
TEST(CorruptFramePlayback, R4_ZA3p4_ASpanStallIsRefusedBeforeTheNextVisit)
{
    FakeR4Ops span;
    span.clean = 356.6;
    span.visits = { 100.0, 900.0, 3.0, 3.0, 3.0, 400.0 };
    span.damaged = { 4, 5, 6, 7 };
    r4policy::Reference reference;
    r4policy::SpanSample s;
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &reference, &s ) == r4policy::Outcome::BadFrameStalled );
    ASSERT_EQ( (size_t)2, span.next );   // frame 3 and frame 4 only
    ASSERT_TRUE( !s.seekRan );
}

// Adversary A4 on ed43b75e (pure, its input): a retry whose key differs from trial 1's is not counted whether or not it
// fits the bounds (it used to be reported as a counted OUT OF BOUNDS).
TEST(CorruptFramePlayback, R4_ZA4p4_AMismatchedRetryIsNotCountedEvenOutOfBounds)
{
    FakeR4Ops trials[2];
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4 };
        t.visits = { 3.0, 3.2, 800.0 };
    }
    trials[1].badBeforeVisits = true;
    r4policy::Reference reference;
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( trials[0], 4, &reference, &s ) == r4policy::Outcome::OutOfBounds );
    ASSERT_TRUE( r4policy::runEntryTrial( trials[1], 4, &reference, &s ) == r4policy::Outcome::NotComparable );

    FakeR4Ops spans[2];
    for( FakeR4Ops &t : spans )
    {
        t.clean = 356.6;
        t.damaged = { 4, 5, 6, 7 };
        t.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 800.0 };
    }
    spans[1].badBeforeVisits = true;
    r4policy::Reference spanReference;
    r4policy::SpanSample spanSample;
    ASSERT_TRUE( r4policy::runSpanTrial( spans[0], 4, 7, 12, &spanReference, &spanSample ) ==
                 r4policy::Outcome::OutOfBounds );
    ASSERT_TRUE( r4policy::runSpanTrial( spans[1], 4, 7, 12, &spanReference, &spanSample ) ==
                 r4policy::Outcome::NotComparable );
}

// Adversary pass-5 A1 on 6f72c6e5 (TIMING-BOUND SWEEP, fake clock): the timed interval of one visit includes every wait
// the reader could see. plant() costs `lockWait` ms (any foreground work before the reader's call: since pass 6 the live
// plant takes no lock, and this pins that whatever it costs is still timed) and the reader takes `call` ms (the
// known-bad shortcut). lockWait is swept from 0 to 1000 ms in 25 ms steps plus
// each bound minus `call` and the next double above it, for three clean references and two shortcut durations. The
// timed visit must equal lockWait + call, and that time, fed to the entry first visit, the entry second visit and each
// damaged span position, must stall exactly when it passes its bound (slack pinned at the literal 41.7 ms).
TEST(CorruptFramePlayback, R4_ZA1p5_TheTimerIncludesTheSentinelLockWait)
{
    using r4policy::Outcome;
    const double kPinnedSlackMs = 41.7;
    int points = 0;
    int mismatches = 0;
    auto check = [&]( const char *what, double wait, bool ok )
    {
        ++points;
        if( ok ) return;
        ++mismatches;
        if( mismatches <= 10 ) std::fprintf( stderr, "R4 A1p5 MISMATCH %s lock wait %.6f ms\n", what, wait );
    };
    for( double ref : { 100.0, 242.4, 356.6 } )
    {
        const double firstBound = ref + kPinnedSlackMs;
        const double secondBound = kPinnedSlackMs;
        const double twoRenders = 2.0 * ref + kPinnedSlackMs;
        for( double call : { 0.4, 3.0 } )
        {
            std::vector<double> waits;
            for( int step = 0; step <= 40; ++step ) waits.push_back( 25.0 * step );
            for( double bound : { firstBound, secondBound, twoRenders } )
            {
                waits.push_back( bound - call );
                waits.push_back( std::nextafter( bound - call, 1e300 ) );
            }
            for( double wait : waits )
            {
                double clock = 0.0;
                const double ms = r4policy::timedVisit( [&] { return clock; }, [&] { clock += wait; },
                                                        [&] { clock += call; }, [] {} );
                const double want = wait + call;
                check( "timed interval", wait, ms == want );
                FakeR4Ops first;
                first.clean = ref;
                first.visits = { ms, 3.2, ref };
                first.damaged = { 4 };
                first.markedBeforeTimer = { 4 };   // the worker marked frame 4 during its hold
                r4policy::Reference r1;
                r4policy::EntrySample e;
                check( "entry first visit", wait, r4policy::runEntryTrial( first, 4, &r1, &e ) ==
                                                      ( want <= firstBound ? Outcome::Held : Outcome::BadFrameStalled ) );
                FakeR4Ops second;
                second.clean = ref;
                second.visits = { 3.0, ms, ref };
                second.damaged = { 4 };
                r4policy::Reference r2;
                check( "entry second visit", wait, r4policy::runEntryTrial( second, 4, &r2, &e ) ==
                                                       ( want <= secondBound ? Outcome::Held : Outcome::OutOfBounds ) );
                for( uint64_t at = 4; at <= 7; ++at )
                {
                    FakeR4Ops span;
                    span.clean = ref;
                    span.visits = { ref };
                    for( uint64_t f = 4; f <= 7; ++f ) span.visits.push_back( f == at ? ms : 3.0 );
                    span.visits.push_back( ref );
                    span.damaged = { 4, 5, 6, 7 };
                    span.markedBeforeTimer = { at };
                    r4policy::Reference r3;
                    r4policy::SpanSample s;
                    check( "span damaged visit", wait, r4policy::runSpanTrial( span, 4, 7, 12, &r3, &s ) ==
                                                           ( want <= twoRenders ? Outcome::Held : Outcome::BadFrameStalled ) );
                }
            }
        }
    }
    std::fprintf( stderr, "R4 A1p5 sweep: %d points, %d mismatches\n", points, mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Adversary pass-5 A1 on 6f72c6e5 and pass-6 A1/A2/A5 on 601fdca9 (live): another thread (a publishing worker) holds
// g_mutexFind for 400 ms when the foreground visits a known-bad frame. The reader's known-bad shortcut takes no cache
// lock, so the visit must neither be charged that hold (pass-6 A1: a sentinel planted under the lock inside the timer
// charged it) nor wait for it outside its timer (pass-5 A1 / pass-6 A2: a sentinel planted or read back under the lock
// outside the timer absorbed it untimed). The visit returns while the lock is still held, whatever its duration: the
// hold lasts until the visit has returned (r4policy::visitWhileHeld, pass-8 A1; r5).
TEST(CorruptFramePlayback, R4_ZA1p6_AWorkerHoldingTheCacheLockIsNeitherChargedNorHidden)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string path = ws.build( Damage::C1_SoiOverwritten, 4 );
    ASSERT_TRUE( !path.empty() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    LiveR4Ops ops( &fixture );
    ops.visit( 4 );   // the failed decode marks frame 4 bad
    ASSERT_TRUE( ops.knownBad( 4 ) );
    // r5 (Sol pass-8 A1 on f39771c6): the hold lasts until the visit has returned (or 3 s), not a fixed 400 ms, so a healthy
    // visit descheduled for 40 ms past any fixed hold time cannot read as a release; a visit that waits for the lock, charged
    // or hidden, returns only at the cap and reads as released. r4policy::visitWhileHeld is pinned by
    // R4_ZA1p8_AHeldLockWitnessDoesNotDependOnTheVisitsDuration.
    // r6: with the cache workers running, so a wait the shortcut path takes only while the cache is active is seen too.
    enableCache( ops.video, 2 );
    double timed = 0.0;
    const bool returnedInsideTheHold = r4policy::visitWhileHeld(
        [&] { pthread_mutex_lock( &ops.video->g_mutexFind ); },
        [&] { pthread_mutex_unlock( &ops.video->g_mutexFind ); },
        [&] { timed = ops.visit( 4 ); }, 3000 );
    disableMlvCaching( ops.video );
    std::fprintf( stderr, "R4 A1p6 live: timed %.1f ms, returned inside the hold %d, shortcut %d\n", timed,
                  returnedInsideTheHold ? 1 : 0, ops.lastVisitTookShortcut() ? 1 : 0 );
    ASSERT_TRUE( ops.lastVisitTookShortcut() );
    ASSERT_TRUE( returnedInsideTheHold );
}

// Adversary pass-5 A3 on 6f72c6e5 (live): a good frame copied out of a worker's cache slot is served by the cache and
// is NOT a known-bad shortcut (the shortcut returns no picture: video_mlv.c zeroes the output on that path).
TEST(CorruptFramePlayback, R4_ZA3p5_ACacheCopyOfAGoodFrameIsNotAShortcut)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string path = ws.build( Damage::C1_SoiOverwritten, 4 );
    ASSERT_TRUE( !path.empty() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    LiveR4Ops ops( &fixture );
    mlvObject_t *video = ops.video;
    enableCache( video, 2 );
    const uint64_t frames = getMlvFrames( video );
    mlv_cache_request_playback_preroll( video, 0, frames - 1, frames - 1 );
    ASSERT_TRUE( waitCacheIdle( video, 20000 ) );
    ASSERT_TRUE( video->cached_frames[5] == MLV_FRAME_IS_CACHED );
    ops.visit( 5 );
    const bool served = ops.lastVisitServedByCache();
    const bool shortcut = ops.lastVisitTookShortcut();
    disableMlvCaching( video );
    std::fprintf( stderr, "R4 A3p5 live: good frame 5 served %d shortcut %d\n", served ? 1 : 0, shortcut ? 1 : 0 );
    ASSERT_TRUE( served );
    ASSERT_TRUE( !shortcut );
}

// Adversary pass-5 A2 on 6f72c6e5 (pure, its input 1:1, then every pair): the span key is WHICH damaged positions took
// the shortcut, not how many. Trial 1 shortcut {4} and contended on the seek (OUT OF BOUNDS); trial 2 shortcut {5}
// within bounds is not counted. The property: for every pair of shortcut sets over 4..7 (256 pairs), the retry holds
// exactly when its set equals trial 1's (oracle: set equality), and is not counted otherwise.
TEST(CorruptFramePlayback, R4_ZA2p5_ASpanRetryWithSwappedShortcutPathsIsNotCounted)
{
    FakeR4Ops trials[2];
    trials[0].visits = { 100.0, 3.0, 300.0, 300.0, 300.0, 800.0 };
    trials[0].markedBeforeTimer = { 4 };
    trials[1].visits = { 100.0, 300.0, 3.0, 300.0, 300.0, 400.0 };
    trials[1].markedBeforeTimer = { 5 };
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4, 5, 6, 7 };
    }
    r4policy::Reference reference;
    r4policy::SpanSample s;
    ASSERT_TRUE( r4policy::runSpanTrial( trials[0], 4, 7, 12, &reference, &s ) == r4policy::Outcome::OutOfBounds );
    ASSERT_TRUE( r4policy::runSpanTrial( trials[1], 4, 7, 12, &reference, &s ) == r4policy::Outcome::NotComparable );

    int mismatches = 0;
    for( unsigned a = 0; a < 16; ++a )
        for( unsigned b = 0; b < 16; ++b )
        {
            FakeR4Ops pair[2];
            const unsigned sets[2] = { a, b };
            for( int t = 0; t < 2; ++t )
            {
                pair[t].clean = 356.6;
                pair[t].damaged = { 4, 5, 6, 7 };
                pair[t].visits = { 100.0 };
                for( unsigned bit = 0; bit < 4; ++bit )
                {
                    const bool marked = ( sets[t] >> bit ) & 1u;
                    if( marked ) pair[t].markedBeforeTimer.push_back( 4 + bit );
                    pair[t].visits.push_back( marked ? 3.0 : 300.0 );
                }
                pair[t].visits.push_back( t == 0 ? 800.0 : 400.0 );
            }
            r4policy::Reference r;
            r4policy::SpanSample ps;
            const r4policy::Outcome o1 = r4policy::runSpanTrial( pair[0], 4, 7, 12, &r, &ps );
            const r4policy::Outcome o2 = r4policy::runSpanTrial( pair[1], 4, 7, 12, &r, &ps );
            const r4policy::Outcome want = a == b ? r4policy::Outcome::Held : r4policy::Outcome::NotComparable;
            if( o1 != r4policy::Outcome::OutOfBounds || o2 != want )
            {
                if( ++mismatches <= 10 )
                    std::fprintf( stderr, "R4 A2p5 MISMATCH sets %u / %u: %s, %s\n", a, b, r4policy::outcomeName( o1 ),
                                  r4policy::outcomeName( o2 ) );
            }
        }
    std::fprintf( stderr, "R4 A2p5: 256 pairs, %d mismatches\n", mismatches );
    ASSERT_EQ( 0, mismatches );

    // The key holds one bit per damaged position: a span of 64 frames is measured, one of 65 is refused.
    FakeR4Ops wide;
    wide.frameCount = 80;
    wide.clean = 356.6;
    wide.visits = { 3.0 };
    r4policy::Reference wideReference;
    ASSERT_TRUE( r4policy::runSpanTrial( wide, 1, 65, 70, &wideReference, &s ) == r4policy::Outcome::InvalidFrames );
    ASSERT_TRUE( r4policy::runSpanTrial( wide, 1, 64, 70, &wideReference, &s ) != r4policy::Outcome::InvalidFrames );
}

// Adversary pass-7 A1 on ff5d5d47 and pass-8 A4 on f39771c6 (TIMING-BOUND SWEEP, fake clock): whatever LiveR4Ops::visit
// reads after its call returns must not run untimed between two calls, because a worker holding the cache lock can drain
// there (a scan of the whole output, about 1 ms over a 1920x1080 RGB frame, let a damaged visit the base timed at 755.10 ms
// read 754.10 ms against 754.90 ms). Part 1 pins the probe's work (r4policy::PictureProbe, the one LiveR4Ops uses) at n, 2n
// and 4n words for a zero-fill (every no-picture path of the reader), a picture, a sparse picture and an output the call
// never wrote: the words planted are at most kWords at every size, every output but a zero-fill costs at most kWords
// reads, and a zero-fill is read once in full (exactly kWords + n, a linear 1 : 2 : 4), then charged to the next visit.
// Part 2 is the finding's shape through r4policy::timedVisit with a VisitChain and the probe: frame 6 takes the 1 ms
// shortcut, its output is classified, then frame 7's reader waits for a worker hold to end and works `work` ms. The hold
// end is swept from 0 to 1000 ms in 25 ms steps plus, for the call frame 7's reader really made (R, from its own start,
// which the probe's plants and read-backs move) and for the probe-free call, each of the two-render bound minus `work`
// +/- 1, 0.2, 0.01 ms and 1e-4 .. 1e-9 ms, for three references, three work durations and the three frame sizes (1 ms
// per 6220800 words read or written, the finding's cost). At every point the reading is never below R, it equals R plus
// exactly the previous read-back and this plant (nothing of the probe is untimed), and the span trial fed it refuses every
// R over the bound at every offset and holds every R under the bound by the probe's cost. The probe-free counterfactual
// (the same hold against a visit that started at the probe-free time) is not an oracle: the worker's hold ends at an
// absolute time, so any work of the foreground's before the call, the visit's own plant included, shortens the wait the
// reader really makes; the reading is held to the call the reader made.
TEST(CorruptFramePlayback, R4_ZA1p7_TheWorkBetweenVisitsDoesNotScaleWithTheFrame)
{
    using r4policy::Outcome;
    using r4policy::PictureProbe;
    const double kPinnedSlackMs = 41.7;
    const double kWordMs = 1.0 / 6220800.0;
    const size_t sizes[3] = { 1555200, 3110400, 6220800 };   // n, 2n, 4n words; 1920x1080 RGB is 6220800
    int points = 0;
    int mismatches = 0;
    auto check = [&]( const char *what, double x, bool ok )
    {
        ++points;
        if( ok ) return;
        ++mismatches;
        if( mismatches <= 10 ) std::fprintf( stderr, "R4 A1p7 MISMATCH %s at %.9f\n", what, x );
    };
    size_t planted[3][4] = {}, reads[3][4] = {};
    std::vector<uint16_t> buf;
    for( int z = 0; z < 3; ++z )
    {
        const size_t n = sizes[z];
        for( int kind = 0; kind < 4; ++kind )   // 0: zero-filled, 1: a picture, 2: nothing written, 3: a sparse picture
        {
            buf.assign( n, 0 );
            for( size_t i = 0; i < n; ++i ) buf[i] = (uint16_t)( 1 + i % 4093 );   // the previous visit's picture
            PictureProbe probe;
            probe.plant( buf.data(), n );
            if( kind == 0 || kind == 3 ) std::fill( buf.begin(), buf.end(), (uint16_t)0 );
            if( kind == 3 ) buf[n / 2 + 1] = 7;
            if( kind == 1 )
                for( size_t i = 0; i < n; ++i ) buf[i] = (uint16_t)( 1 + ( i * 7 ) % 4093 );
            probe.classify( buf.data(), n );
            planted[z][kind] = probe.wordsPlanted;
            reads[z][kind] = probe.wordsRead;
            check( "words planted bounded", (double)n, probe.wordsPlanted <= PictureProbe::kWords );
            check( "a picture or an unwritten output reads at most kWords", (double)n,
                   kind == 0 || kind == 3 || probe.wordsRead <= PictureProbe::kWords );
            check( "a zero-fill is read once in full", (double)n,
                   kind != 0 || probe.wordsRead == PictureProbe::kWords + n );
            const bool right = kind == 0 ? ( !probe.picture && probe.zeroed )
                             : kind == 2 ? ( !probe.picture && !probe.zeroed )
                                         : ( probe.picture && !probe.zeroed );   // 1: a picture, 3: a sparse picture
            check( kind == 0 ? "zeroed output" : kind == 1 ? "picture" : kind == 2 ? "unwritten output" : "sparse picture",
                   (double)n, right );
        }
    }
    for( int kind = 0; kind < 4; ++kind )   // the scaling-ratio pin: planted the same at n, 2n and 4n; reads linear only for a zero-fill
    {
        check( "same words planted at n, 2n, 4n", (double)kind,
               planted[0][kind] == planted[1][kind] && planted[1][kind] == planted[2][kind] );
        if( kind == 1 || kind == 2 )
            check( "same words read at n, 2n, 4n", (double)kind,
                   reads[0][kind] == reads[1][kind] && reads[1][kind] == reads[2][kind] );
    }
    check( "a zero-fill's read-back scales 1 : 2 : 4", 0.0,
           2 * ( reads[0][0] - PictureProbe::kWords ) == ( reads[1][0] - PictureProbe::kWords ) &&
               4 * ( reads[0][0] - PictureProbe::kWords ) == ( reads[2][0] - PictureProbe::kWords ) );

    for( size_t n : sizes )
    {
        std::vector<uint16_t> frame( n, 0 );
        for( double ref : { 100.0, 242.4, 356.6 } )
        {
            const double bound = 2.0 * ref + kPinnedSlackMs;
            for( double work : { 0.4, 3.0, 200.0 } )
            {
                std::vector<double> holds;   // when the hold ends, after frame 6's call
                for( int step = 0; step <= 40; ++step ) holds.push_back( 25.0 * step );
                for( double d : { -1.0, -0.2, -0.01, -1e-4, -2e-5, -1e-5, -1e-6, -1e-9, 1e-9, 1e-6, 1e-5, 2e-5, 5e-5, 1e-4,
                                  0.01, 0.2, 1.0 } )
                {
                    holds.push_back( bound + d - work );                                  // the probe-free call crosses the bound
                    holds.push_back( bound + d - work + 3.0 * (double)n * kWordMs );      // the call the reader makes crosses it
                }
                for( double hold : holds )
                {
                    const double holdEnd = 1.0 + hold;
                    double clock = 0.0;
                    PictureProbe probe;
                    r4policy::VisitChain chain;
                    auto now = [&] { return clock; };
                    double callStart7 = 0.0, classify6 = 0.0, plant7 = 0.0;
                    const double ms6 = r4policy::timedVisit( now, &chain,
                                                             [&]
                    {
                        probe.plant( frame.data(), n );
                        clock += (double)probe.wordsPlanted * kWordMs;
                    }, [&]
                    {
                        std::fill( frame.begin(), frame.end(), (uint16_t)0 );   // the shortcut zeroes the output
                        clock += 1.0;
                    }, [&]
                    {
                        const double before = clock;
                        probe.classify( frame.data(), n );
                        clock += (double)probe.wordsRead * kWordMs;
                        classify6 = clock - before;
                    } );
                    const double ms7 = r4policy::timedVisit( now, &chain,
                                                             [&]
                    {
                        const double before = clock;
                        probe.plant( frame.data(), n );
                        clock += (double)probe.wordsPlanted * kWordMs;
                        plant7 = clock - before;
                    }, [&]
                    {
                        callStart7 = clock;
                        clock = std::max( clock, holdEnd ) + work;
                    }, [&]
                    {
                        probe.classify( frame.data(), n );
                        clock += (double)probe.wordsRead * kWordMs;
                    } );
                    (void)ms6;
                    const double R = ( callStart7 >= holdEnd ? callStart7 : holdEnd ) + work - callStart7;   // the call made
                    const double charged = classify6 + plant7;
                    check( "never below the call the reader made", hold, ms7 >= R - 1e-12 );
                    check( "nothing of the probe runs untimed between two calls", hold,
                           ms7 - R >= charged - 1e-9 && ms7 - R <= charged + 1e-9 );
                    FakeR4Ops span;
                    span.clean = ref;
                    span.visits = { ref, 3.0, 3.0, 1.0, ms7, ref };
                    span.damaged = { 4, 5, 6, 7 };
                    span.badBeforeVisits = true;
                    r4policy::Reference r;
                    r4policy::SpanSample s;
                    const Outcome got = r4policy::runSpanTrial( span, 4, 7, 12, &r, &s );
                    if( R > bound ) check( "a call over the bound is refused at every offset", hold, got == Outcome::BadFrameStalled );
                    if( R + charged <= bound - 1e-9 )
                        check( "a call under the bound by the probe's cost holds", hold, got == Outcome::Held );
                }
            }
        }
    }
    std::fprintf( stderr, "R4 A1p7 sweep: %d points, %d mismatches\n", points, mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Adversary pass-8 A1 on f39771c6 (pure, its input): a healthy known-bad second visit (3.2 ms) plus ONE 40 ms scheduler
// pause reads 43.2 ms against 41.7 and used to fail the row at once (BadFrameStalled, -2). It is now a counted, retried
// verdict: the row passes on the retry. A wait in the known-bad path is a code path, recurs in every trial and still fails
// the row after exactly kR4Trials trials; a first visit past its bound stays a stall refused at once. The retry is held to
// the same comparability rule as any other trial.
TEST(CorruptFramePlayback, R4_ZA1p8_AHealthyKnownBadVisitWithOnePauseLeavesTheRowGreen)
{
    FakeR4Ops trials[2];
    trials[0].visits = { 3.0, 3.2 + 40.0, 400.0 };
    trials[1].visits = { 3.0, 3.2, 400.0 };
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4 };
    }
    r4policy::Reference reference;
    int calls = 0;
    std::vector<r4policy::Outcome> outcomes;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        ++calls;
        r4policy::EntrySample s;
        outcomes.push_back( r4policy::runEntryTrial( trials[trial < 2 ? trial : 1], 4, &reference, &s ) );
        return outcomes.back();
    } );
    std::fprintf( stderr, "R4 A1p8: preempted second visit, passing trial %d after %d trial(s)\n", passing, calls );
    ASSERT_EQ( 1, passing );
    ASSERT_EQ( 2, calls );
    ASSERT_TRUE( outcomes[0] == r4policy::Outcome::OutOfBounds );

    // A wait in the known-bad path (the second visit costs a whole cache window) is a stall: every trial fails.
    r4policy::Reference stallReference;
    int stallCalls = 0;
    const int stalled = r4policy::runRow( kR4Trials, [&]( int ) -> r4policy::Outcome
    {
        ++stallCalls;
        FakeR4Ops ops;
        ops.clean = 356.6;
        ops.damaged = { 4 };
        ops.visits = { 3.0, 2400.0, 400.0 };
        r4policy::EntrySample s;
        return r4policy::runEntryTrial( ops, 4, &stallReference, &s );
    } );
    ASSERT_EQ( -1, stalled );
    ASSERT_EQ( kR4Trials, stallCalls );

    // A second visit past its bound on a trial whose first visit took the other path is not counted either way.
    FakeR4Ops shortcutFirst;
    shortcutFirst.clean = 356.6;
    shortcutFirst.damaged = { 4 };
    shortcutFirst.markedBeforeTimer = { 4 };
    shortcutFirst.visits = { 3.0, 43.2, 400.0 };
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( shortcutFirst, 4, &reference, &s ) == r4policy::Outcome::NotComparable );

    // Every second-visit time swept against 41.7 ms: within holds, past it is retried (never refused at once).
    int mismatches = 0;
    for( int step = 0; step <= 120; ++step )
    {
        const double x = 41.7 * step / 40.0;
        FakeR4Ops ops;
        ops.clean = 356.6;
        ops.damaged = { 4 };
        ops.visits = { 3.0, x, 400.0 };
        r4policy::Reference r;
        const r4policy::Outcome o = r4policy::runEntryTrial( ops, 4, &r, &s );
        if( o != ( x <= 41.7 ? r4policy::Outcome::Held : r4policy::Outcome::OutOfBounds ) ) ++mismatches;
    }
    ASSERT_EQ( 0, mismatches );
}

// Adversary pass-8 A1 on f39771c6 (the live witness's protocol, pure): a healthy visit that begins 380 ms into a fixed
// 400 ms hold and is preempted for 40 ms returned after the hold ended, so the old row read a release and failed. The
// hold now lasts until the visit has returned (or the cap), so a visit of any duration under the cap returns inside it,
// and a visit that waits for the lock, charged or hidden, returns only at the cap and is detected.
TEST(CorruptFramePlayback, R4_ZA1p8_AHeldLockWitnessDoesNotDependOnTheVisitsDuration)
{
    std::mutex m;
    for( int visitMs : { 0, 5, 423, 700 } )
    {
        const bool inside = r4policy::visitWhileHeld(
            [&] { m.lock(); }, [&] { m.unlock(); },
            [&] { std::this_thread::sleep_for( std::chrono::milliseconds( visitMs ) ); }, 3000 );
        std::fprintf( stderr, "R4 A1p8 held lock: a %d ms visit returned inside the hold: %d\n", visitMs, inside ? 1 : 0 );
        ASSERT_TRUE( inside );
    }
    const bool waited = r4policy::visitWhileHeld( [&] { m.lock(); }, [&] { m.unlock(); },
                                                  [&] { std::lock_guard<std::mutex> g( m ); }, 250 );
    ASSERT_TRUE( !waited );
    // Pass-9 A10 on 6677efd9: a visit that throws still ends the hold and joins the holder (a joinable thread's destructor
    // would call std::terminate): the exception reaches the caller and the lock is free afterwards.
    bool threw = false;
    try
    {
        r4policy::visitWhileHeld( [&] { m.lock(); }, [&] { m.unlock(); },
                                  [&] { throw std::runtime_error( "visit failed" ); }, 250 );
    }
    catch( const std::runtime_error & )
    {
        threw = true;
    }
    ASSERT_TRUE( threw );
    ASSERT_TRUE( m.try_lock() );
    m.unlock();
    // Pass-10 A9 on 80d82fd1: a lock() that throws on the holder thread reaches the caller (it escaped the thread and
    // terminated the process).
    bool lockThrew = false;
    try
    {
        r4policy::visitWhileHeld( [&] { throw std::runtime_error( "lock failed" ); }, [&] {}, [&] {}, 250 );
    }
    catch( const std::runtime_error & )
    {
        lockThrew = true;
    }
    ASSERT_TRUE( lockThrew );
}

// Adversary pass-8 A3 on f39771c6 (pure, its input, then generated outputs against an exact oracle): a 6220800-word decoded
// output that is zero at every word but word 1 (7) is a picture, not a zero-fill, so a cache copy of it is not mislabelled as
// a known-bad shortcut and an expected-good visit does not refuse it. The oracle over generated outputs (sizes 0..9, the
// canary count 63..65, and larger, none-to-three non-zero words anywhere, dense pictures, unwritten outputs): picture exactly
// when some word is non-zero, zeroed exactly when none is, neither when the canaries survived.
TEST(CorruptFramePlayback, R4_ZA3p8_ASparsePictureIsAPictureAndNotAShortcut)
{
    const size_t n = 6220800;
    std::vector<uint16_t> buf( n, 0 );
    r4policy::PictureProbe probe;
    probe.plant( buf.data(), n );
    std::fill( buf.begin(), buf.end(), (uint16_t)0 );
    buf[1] = 7;
    probe.classify( buf.data(), n );
    ASSERT_TRUE( probe.picture );
    ASSERT_TRUE( !probe.zeroed );

    std::mt19937_64 rng( 20261219 );
    int cases = 0;
    int mismatches = 0;
    for( size_t size : { (size_t)0, (size_t)1, (size_t)2, (size_t)3, (size_t)4, (size_t)5, (size_t)7, (size_t)8, (size_t)9,
                         (size_t)63, (size_t)64, (size_t)65, (size_t)1001, (size_t)4096, (size_t)100003 } )
        for( int kind = 0; kind < 4; ++kind )
            for( int rep = 0; rep < 60; ++rep )
            {
                std::vector<uint16_t> v( size, 0 );
                for( size_t i = 0; i < size; ++i ) v[i] = (uint16_t)( 1 + rng() % 4093 );   // the previous visit's picture
                r4policy::PictureProbe p;
                p.plant( v.data(), size );
                // kind 0: zero-filled plus none to three non-zero words anywhere; 1: nothing written (the canaries
                // survive); 2: a dense picture; 3: a zero-fill
                bool written = true;
                if( kind == 0 || kind == 3 )
                {
                    std::fill( v.begin(), v.end(), (uint16_t)0 );
                    const size_t how = kind == 0 && size > 0 ? rng() % 4 : 0;
                    for( size_t h = 0; h < how; ++h ) v[rng() % size] = (uint16_t)( 1 + rng() % 65534 );
                }
                else if( kind == 2 )
                    for( size_t i = 0; i < size; ++i ) v[i] = (uint16_t)( 1 + rng() % 65534 );
                else
                    written = false;
                p.classify( v.data(), size );
                ++cases;
                if( !written )
                {
                    if( size > 0 && ( p.picture || p.zeroed ) ) ++mismatches;
                    continue;
                }
                bool anyNonZero = false;
                for( uint16_t w : v ) anyNonZero = anyNonZero || w != 0;
                if( p.picture != anyNonZero || p.zeroed != ( size > 0 && !anyNonZero ) ) ++mismatches;
            }
    std::fprintf( stderr, "R4 A3p8: %d generated outputs, %d mismatches\n", cases, mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Sol pass-8 hardening on f39771c6 (pure, fake clock): cache-idle completion is pinned to the observation deadline. With
// timeoutMs 20000, a worker live at 19999 ms and the 2 ms sleep returning with the worker idle at 20001 ms, the old loop
// returned true on the next condition read before it looked at the clock; waitUntilIdle reads the clock at the observation
// and times out. An idle seen inside the deadline is a completion, and a worker that never idles is a timeout.
TEST(CorruptFramePlayback, R4_ZH8_CacheIdleCompletionIsPinnedToTheObservationDeadline)
{
    double clock = 0.0;
    ASSERT_TRUE( !r4policy::waitUntilIdle( [&] { return clock >= 20000.5; }, [&] { return clock; }, [&] { clock += 2.0; },
                                           20000.0 ) );
    double early = 0.0;
    ASSERT_TRUE( r4policy::waitUntilIdle( [&] { return early >= 100.0; }, [&] { return early; }, [&] { early += 2.0; },
                                          20000.0 ) );
    double never = 0.0;
    ASSERT_TRUE( !r4policy::waitUntilIdle( [&] { return false; }, [&] { return never; }, [&] { never += 2.0; }, 50.0 ) );
    // Pass-9 A4 on 6677efd9: the clock is read BEFORE the poll, so an idle observed by a poll that started inside the deadline
    // completes the wait even when the caller is descheduled past the deadline before the poll returns (a poll that read
    // the clock after it returned timed out a worker that went idle at 19999.5 ms).
    double paused = 0.0;
    ASSERT_TRUE( r4policy::waitUntilIdle( [&] { if( paused >= 19999.0 ) { paused += 1.5; return true; } return false; },
                                          [&] { return paused; }, [&] { paused += 0.5; }, 20000.0 ) );
    // Pass-9 A5: no poll (a blocking read of a count a worker may hold the lock of) starts after the deadline.
    double polled = 0.0, lastPollAt = -1.0;
    int polls = 0;
    ASSERT_TRUE( !r4policy::waitUntilIdle( [&] { ++polls; lastPollAt = polled; return false; }, [&] { return polled; },
                                           [&] { polled += 2.0; }, 50.0 ) );
    ASSERT_TRUE( lastPollAt <= 50.0 );
    ASSERT_EQ( 26, polls );   // t = 0, 2, ..., 50
    // The deadline, swept: an idle at t (sleep 2 ms) completes exactly when t <= timeoutMs (relative to the first read).
    int mismatches = 0;
    for( double idleAt = 0.0; idleAt <= 60.0; idleAt += 0.5 )
    {
        double c = 0.0;
        const bool done = r4policy::waitUntilIdle( [&] { return c >= idleAt; }, [&] { return c; }, [&] { c += 2.0; }, 40.0 );
        // idle is first observed at the first multiple of 2 that is >= idleAt; it completes when that time is <= 40
        const double seenAt = idleAt <= 0.0 ? 0.0 : 2.0 * std::ceil( idleAt / 2.0 );
        if( done != ( seenAt <= 40.0 ) ) ++mismatches;
    }
    ASSERT_EQ( 0, mismatches );
}

// Adversary pass-9 A1 on 6677efd9 (pure, its input): the second-visit overrun is retryable, but only a trial that was
// otherwise valid may be retried. 16 frames, k = 4, clean 356.6, visits {3.0, 43.2, 400.0}, allocation succeeds, no worker
// serves any good frame; the retry is healthy and served by a cache worker. The refusal (NoCache, -2) comes before the
// retryable verdict: the row fails at trial 1 and never reaches the retry. The same holds for a good visit that returns no
// picture (a damaged frame at a good position) and for a visit time that is not finite.
TEST(CorruptFramePlayback, R4_ZA1p9_ASlowSecondVisitStillRefusesAnUnexercisedTrial)
{
    FakeR4Ops trials[2];
    trials[0].visits = { 3.0, 43.2, 400.0 };
    trials[0].cacheEverything = false;   // no cache worker serves any good frame
    trials[1].visits = { 3.0, 3.2, 400.0 };
    for( FakeR4Ops &t : trials )
    {
        t.clean = 356.6;
        t.damaged = { 4 };
    }
    r4policy::Reference reference;
    std::vector<r4policy::Outcome> outcomes;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        r4policy::EntrySample s;
        outcomes.push_back( r4policy::runEntryTrial( trials[trial < 2 ? trial : 1], 4, &reference, &s ) );
        return outcomes.back();
    } );
    ASSERT_EQ( -2, passing );
    ASSERT_EQ( (size_t)1, outcomes.size() );
    ASSERT_TRUE( outcomes[0] == r4policy::Outcome::NoCache );

    // a later good visit that returns no picture (damaged frame 8), after a slow second visit
    FakeR4Ops damagedGood;
    damagedGood.clean = 356.6;
    damagedGood.damaged = { 4, 8 };
    damagedGood.visits = { 3.0, 43.2, 400.0 };
    r4policy::Reference r2;
    r4policy::EntrySample s;
    ASSERT_TRUE( r4policy::runEntryTrial( damagedGood, 4, &r2, &s ) == r4policy::Outcome::GoodFrameNoPicture );

    // a later visit time that is not finite, after a slow second visit
    FakeR4Ops nonFinite;
    nonFinite.clean = 356.6;
    nonFinite.damaged = { 4 };
    nonFinite.visits = { 3.0, 43.2, 400.0, std::numeric_limits<double>::quiet_NaN() };
    r4policy::Reference r3;
    ASSERT_TRUE( r4policy::runEntryTrial( nonFinite, 4, &r3, &s ) == r4policy::Outcome::TimingNotFinite );
}

// Adversary pass-9 A2 on 6677efd9 (TIMING-BOUND SWEEP, fake clock): a pause of the caller's BETWEEN two calls is not the
// probe's work and is not charged to the next visit. ref = 100 ms (two-render bound 241.7), frame 4 returns at 1000 ms, the
// foreground pauses P ms entirely between the calls, and already-BAD frame 5 takes 3 ms: the reading is the call plus the
// previous read-back and this plant, whatever P is. P is swept from 0 to 1000 ms in 25 ms steps plus the bound minus the
// 3 ms +/- 1, 0.2 and 0.01 ms; at every point the span trial holds (it refused every P over 238.7 ms when the wall time
// between calls was charged).
TEST(CorruptFramePlayback, R4_ZA2p9_APauseBetweenCallsIsNotChargedToTheNextVisit)
{
    using r4policy::Outcome;
    const double kPinnedSlackMs = 41.7;
    const double kWordMs = 1.0 / 6220800.0;
    const size_t n = 6220800;
    const double ref = 100.0;
    const double bound = 2.0 * ref + kPinnedSlackMs;
    std::vector<uint16_t> frame( n, 0 );
    std::vector<double> pauses;
    for( int step = 0; step <= 40; ++step ) pauses.push_back( 25.0 * step );
    for( double d : { -1.0, -0.2, -0.01, 0.01, 0.2, 1.0 } ) pauses.push_back( bound - 3.0 + d );
    int mismatches = 0;
    for( double pause : pauses )
    {
        double clock = 0.0;
        r4policy::PictureProbe probe;
        r4policy::VisitChain chain;
        auto now = [&] { return clock; };
        auto plant = [&]
        {
            probe.plant( frame.data(), n );
            clock += (double)probe.wordsPlanted * kWordMs;
        };
        auto readBack = [&]
        {
            probe.classify( frame.data(), n );
            clock += (double)probe.wordsRead * kWordMs;
        };
        // frame 4: a failed decode (zero-fill) that returns at 1000 ms on the clock; its read-back scans the zeroed output
        clock = 997.0;
        const double ms4 = r4policy::timedVisit( now, &chain, plant, [&]
        {
            std::fill( frame.begin(), frame.end(), (uint16_t)0 );
            clock += 3.0;
        }, readBack );
        clock += pause;   // the foreground is descheduled here, between the calls, not inside any probe step
        const double ms5 = r4policy::timedVisit( now, &chain, plant, [&]
        {
            std::fill( frame.begin(), frame.end(), (uint16_t)0 );   // the known-bad shortcut zeroes the output
            clock += 3.0;
        }, readBack );
        if( ms5 > 3.0 + 3.0 * (double)n * kWordMs + 1e-9 ) ++mismatches;   // 3 ms call + plant + the previous scan
        FakeR4Ops span;
        span.clean = ref;
        span.visits = { ref, ms4, ms5, 3.0, 3.0, ref };
        span.damaged = { 4, 5, 6, 7 };
        span.badBeforeVisits = true;
        r4policy::Reference r;
        r4policy::SpanSample s;
        if( r4policy::runSpanTrial( span, 4, 7, 12, &r, &s ) != Outcome::Held ) ++mismatches;
    }
    std::fprintf( stderr, "R4 A2p9: %zu pauses, %d mismatches\n", pauses.size(), mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Adversary pass-10 A2 on 80d82fd1 (fake clock): a pause of the caller's AFTER the reader's call has returned and BEFORE the
// read-back starts is the scheduler's, not the probe's. Frame 4's reader returns in 3 ms, the caller is paused P ms right
// after that, the read-back scans for 1 ms, and already-BAD frame 5 takes 3 ms against the 241.7 ms two-render bound at
// ref = 100 ms: only the read-back's own time is carried, so frame 5 reads about 5 ms for every P, swept 0..1000 ms and across
// the bound (the carry measured from the end of the call charged P and refused every P over about 236 ms).
TEST(CorruptFramePlayback, R4_ZA2p10_APauseBetweenTheCallAndTheReadBackIsNotCharged)
{
    using r4policy::Outcome;
    const double kWordMs = 1.0 / 6220800.0;
    const size_t n = 6220800;
    const double ref = 100.0;
    const double bound = 2.0 * ref + 41.7;
    std::vector<uint16_t> frame( n, 0 );
    std::vector<double> pauses;
    for( int step = 0; step <= 40; ++step ) pauses.push_back( 25.0 * step );
    for( double d : { -1.0, -0.2, -0.01, 0.01, 0.2, 1.0 } ) pauses.push_back( bound - 3.0 + d );
    int mismatches = 0;
    for( double pause : pauses )
    {
        double clock = 0.0;
        int clockReads = 0;
        bool injectHere = true;
        r4policy::PictureProbe probe;
        r4policy::VisitChain chain;
        // reads in order: start, end of call, start of read-back, end of read-back; the pause lands on the third read
        auto now = [&]
        {
            ++clockReads;
            if( injectHere && clockReads == 3 ) clock += pause;
            return clock;
        };
        auto plant = [&]
        {
            probe.plant( frame.data(), n );
            clock += (double)probe.wordsPlanted * kWordMs;
        };
        auto readBack = [&]
        {
            probe.classify( frame.data(), n );
            clock += (double)probe.wordsRead * kWordMs;
        };
        const double ms4 = r4policy::timedVisit( now, &chain, plant, [&]
        {
            std::fill( frame.begin(), frame.end(), (uint16_t)0 );
            clock += 3.0;
        }, readBack );
        injectHere = false;
        const double ms5 = r4policy::timedVisit( now, &chain, plant, [&]
        {
            std::fill( frame.begin(), frame.end(), (uint16_t)0 );
            clock += 3.0;
        }, readBack );
        if( ms5 > 3.0 + 3.0 * (double)n * kWordMs + 1e-9 ) ++mismatches;
        FakeR4Ops span;
        span.clean = ref;
        span.visits = { ref, ms4, ms5, 3.0, 3.0, ref };
        span.damaged = { 4, 5, 6, 7 };
        span.badBeforeVisits = true;
        r4policy::Reference r;
        r4policy::SpanSample s;
        if( r4policy::runSpanTrial( span, 4, 7, 12, &r, &s ) != Outcome::Held ) ++mismatches;
    }
    std::fprintf( stderr, "R4 A2p10: %zu pauses, %d mismatches\n", pauses.size(), mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Adversary pass-7 A2 on ff5d5d47 (pure, its input): a visit at a position the row expects to be good (the frames after
// the entry's bad frame, the span's predecessor, the seek target) that returns no picture is a damaged frame. Past its
// bound it must refuse the row at once like any bad-frame stall, never be retried as a good frame OUT OF BOUNDS (a
// retry could then hold on the shortcut path).
TEST(CorruptFramePlayback, R4_ZA2p7_ADamagedFrameAtAGoodPositionIsNeverRetried)
{
    FakeR4Ops entry[2];
    entry[0].visits = { 3.0, 3.2, 900.0, 400.0 };
    entry[1].visits = { 3.0, 3.2, 3.0, 400.0 };
    entry[1].markedBeforeTimer = { 5 };
    for( FakeR4Ops &t : entry )
    {
        t.clean = 356.6;
        t.damaged = { 4, 5 };
    }
    r4policy::Reference reference;
    int calls = 0;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        ++calls;
        r4policy::EntrySample s;
        return r4policy::runEntryTrial( entry[trial < 2 ? trial : 1], 4, &reference, &s );
    } );
    std::fprintf( stderr, "R4 A2p7 entry: row verdict %d after %d trial(s)\n", passing, calls );
    ASSERT_EQ( -2, passing );
    ASSERT_EQ( 1, calls );

    // The span siblings: a damaged seek target, and a damaged predecessor, each past two renders.
    FakeR4Ops seek;
    seek.clean = 356.6;
    seek.damaged = { 4, 5, 6, 7, 12 };
    seek.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 900.0 };
    seek.badBeforeVisits = true;
    r4policy::Reference seekReference;
    r4policy::SpanSample s;
    ASSERT_TRUE( !r4policy::trialMayContinue( r4policy::runSpanTrial( seek, 4, 7, 12, &seekReference, &s ) ) );
    FakeR4Ops before;
    before.clean = 356.6;
    before.damaged = { 3, 4, 5, 6, 7 };
    before.visits = { 900.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    r4policy::Reference beforeReference;
    ASSERT_TRUE( !r4policy::trialMayContinue( r4policy::runSpanTrial( before, 4, 7, 12, &beforeReference, &s ) ) );
}

// Adversary pass-5 A4 on 6f72c6e5 (pure, its input): a worker's late BAD mark persists in the fake's registry after the
// shortcut, also when the fake's own visit counter would mark the frame only on a second visit (badAfterVisits = 2).
TEST(CorruptFramePlayback, R4_ZA4p5_AWorkersLateMarkPersistsInTheFake)
{
    FakeR4Ops entry;
    entry.clean = 356.6;
    entry.damaged = { 4 };
    entry.markedBeforeTimer = { 4 };
    entry.badAfterVisits = 2;
    entry.visits = { 3.0, 3.2, 400.0 };
    r4policy::Reference reference;
    r4policy::EntrySample e;
    ASSERT_TRUE( r4policy::runEntryTrial( entry, 4, &reference, &e ) == r4policy::Outcome::Held );

    FakeR4Ops span;
    span.clean = 356.6;
    span.damaged = { 4, 5, 6, 7 };
    span.markedBeforeTimer = { 4, 5, 6, 7 };
    span.badAfterVisits = 2;
    span.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 400.0 };
    r4policy::Reference spanReference;
    r4policy::SpanSample s;
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &s ) == r4policy::Outcome::Held );
}

// Adversary pass-5 A5 and A6 on 6f72c6e5 (pure): the not-counted verdict names the first MEASURED trial (a trial whose
// clean render failed records no key, so the first key may come from trial 2), and the slack is pinned by literal
// examples on both sides of 41.7 ms, independent of r4policy::kSlackMs (a kSlackMs mutation to 41.75 fails here).
TEST(CorruptFramePlayback, R4_ZA5A6p5_DiagnosticsNameTheMeasuredTrialAndTheSlackIsPinned)
{
    const std::string name = r4policy::outcomeName( r4policy::Outcome::NotComparable );
    ASSERT_TRUE( name.find( "trial 1" ) == std::string::npos );
    ASSERT_TRUE( name.find( "first measured trial" ) != std::string::npos );
    ASSERT_TRUE( entryBoundsHold( 356.6, 3.0, 41.7, 400.0 ) );
    ASSERT_TRUE( !entryBoundsHold( 356.6, 3.0, 41.71, 400.0 ) );
    ASSERT_TRUE( entryBoundsHold( 356.6, 398.29, 3.0, 400.0 ) );
    ASSERT_TRUE( !entryBoundsHold( 356.6, 398.31, 3.0, 400.0 ) );
    ASSERT_TRUE( entryBoundsHold( 356.6, 3.0, 3.0, 754.89 ) );
    ASSERT_TRUE( !entryBoundsHold( 356.6, 3.0, 3.0, 754.91 ) );
    ASSERT_TRUE( spanBoundsHold( 356.6, 754.89, 754.89 ) );
    ASSERT_TRUE( !spanBoundsHold( 356.6, 754.91, 3.0 ) );
    ASSERT_TRUE( !spanBoundsHold( 356.6, 3.0, 754.91 ) );
}

// Sol r5 A2 on ec4b721d (TIMING-BOUND SWEEP, fake clock): probe time inside the CLEAN reading widened every bound, so a
// reader call past master's cap passed (clean 356.6 ms + 0.02 ms of canaries: a 754.921 ms good call read 754.932 ms
// against 754.940, cap 754.900). The reference is now the clean render's call alone, taken through the same
// r4policy::timedVisit LiveR4Ops uses. Swept: three clean renders, plant costs 0..1000 ms (the clean render's and the
// visit's own), a carried read-back, and each timed position's reader call on both sides of its cap. A call past the cap
// is never Held; a call under it by the probe's cost is Held.
TEST(CorruptFramePlayback, R4_ZB1_ProbeTimeNeverWidensTheBound)
{
    using r4policy::Outcome;
    auto measure = []( double plant, double call, double carried, double *callMs ) -> double
    {
        double clock = 0.0;
        r4policy::VisitChain chain;
        chain.carryMs = carried;
        return r4policy::timedVisit( [&] { return clock; }, &chain, [&] { clock += plant; }, [&] { clock += call; }, [] {},
                                     callMs );
    };
    int points = 0;
    int mismatches = 0;
    auto check = [&]( const char *what, double x, bool ok )
    {
        ++points;
        if( ok ) return;
        ++mismatches;
        if( mismatches <= 10 ) std::fprintf( stderr, "R4 B1 MISMATCH %s at %.9f\n", what, x );
    };
    for( double ref : { 100.0, 242.4, 356.6 } )
        for( double cleanPlant : { 0.0, 0.02, 1.0, 40.01, 1000.0 } )
            for( double plant : { 0.0, 0.01, 1.0 } )
                for( double carried : { 0.0, 0.001, 1.0 } )
                {
                    double cleanCall = 0.0;
                    measure( cleanPlant, ref, 0.0, &cleanCall );
                    for( int where = 0; where < 4; ++where )   // entry first visit, good frame, span damaged, seek
                    {
                        const double cap = where == 0 ? ref + 41.7 : 2.0 * ref + 41.7;
                        for( double d : { -2.0, -0.5, -1e-4, 1e-4, 0.011, 0.021, 0.032, 0.5, 40.0, 80.0 } )
                        {
                            const double call = cap + d;
                            double callMs = 0.0;
                            const double ms = measure( plant, call, carried, &callMs );
                            FakeR4Ops ops;
                            ops.clean = cleanCall;
                            Outcome got;
                            r4policy::Reference reference;
                            if( where < 2 )
                            {
                                ops.damaged = { 4 };
                                ops.visits = { where == 0 ? ms : 3.0, 3.2, where == 1 ? ms : ref };
                                ops.calls = { where == 0 ? callMs : 3.0, 3.2, where == 1 ? callMs : ref };
                                r4policy::EntrySample s;
                                got = r4policy::runEntryTrial( ops, 4, &reference, &s );
                            }
                            else
                            {
                                ops.damaged = { 4, 5, 6, 7 };
                                ops.visits = { ref, where == 2 ? ms : 3.0, 3.0, 3.0, 3.0, where == 3 ? ms : ref };
                                ops.calls = { ref, where == 2 ? callMs : 3.0, 3.0, 3.0, 3.0, where == 3 ? callMs : ref };
                                r4policy::SpanSample s;
                                got = r4policy::runSpanTrial( ops, 4, 7, 12, &reference, &s );
                            }
                            if( call > cap ) check( "a call past the cap is never held", call, got != Outcome::Held );
                            if( call + plant + carried < cap - 1e-6 )
                                check( "a call under the cap by the probe's cost is held", call, got == Outcome::Held );
                        }
                    }
                }
    std::fprintf( stderr, "R4 B1 sweep: %d points, %d mismatches\n", points, mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Sol r5 A3 on ec4b721d (TIMING-BOUND SWEEP, fake clock): a scheduler pause inside the read-back clock (or inside the
// plant) was charged to the next damaged visit, which refused the row at once although its reader took 3 ms. A stall is
// now read from the call alone. Part 1 is the finding's input: frame 4 returns in 3 ms, 250 ms pass inside its read-back,
// already-BAD frame 5 takes 3 ms: the trial is OutOfBounds (measured again) and the next one holds. Part 2 sweeps the
// pause 0..1000 ms and the call on both sides of its cap for every terminal position against the oracle: refused at once
// exactly when the CALL is past the cap; Held exactly when the whole reading is inside it; else OutOfBounds.
TEST(CorruptFramePlayback, R4_ZB2_AStallVerdictNeedsTheReadersOwnCall)
{
    using r4policy::Outcome;
    double clock = 0.0;
    r4policy::VisitChain chain;
    auto now = [&] { return clock; };
    double call4 = 0.0, call5 = 0.0;
    const double ms4 = r4policy::timedVisit( now, &chain, [&] { clock += 0.01; }, [&] { clock += 3.0; },
                                             [&] { clock += 250.0 + 1.0; }, &call4 );
    const double ms5 = r4policy::timedVisit( now, &chain, [&] { clock += 0.01; }, [&] { clock += 3.0; },
                                             [&] { clock += 1.0; }, &call5 );
    FakeR4Ops trials[2];
    for( FakeR4Ops &t : trials )
    {
        t.clean = 100.0;
        t.damaged = { 4, 5, 6, 7 };
        t.badBeforeVisits = true;
        t.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 100.0 };
    }
    trials[0].visits = { 100.0, ms4, ms5, 3.0, 3.0, 100.0 };
    trials[0].calls = { 100.0, call4, call5, 3.0, 3.0, 100.0 };
    r4policy::Reference reference;
    std::vector<Outcome> outcomes;
    const int passing = r4policy::runRow( kR4Trials, [&]( int trial ) -> Outcome
    {
        r4policy::SpanSample s;
        outcomes.push_back( r4policy::runSpanTrial( trials[trial < 2 ? trial : 1], 4, 7, 12, &reference, &s ) );
        return outcomes.back();
    } );
    std::fprintf( stderr, "R4 B2: frame 5 read %.3f ms (call %.3f): passing trial %d, first %s\n", ms5, call5, passing,
                  r4policy::outcomeName( outcomes[0] ) );
    ASSERT_EQ( 1, passing );
    ASSERT_TRUE( outcomes[0] == Outcome::OutOfBounds );

    int points = 0;
    int mismatches = 0;
    std::vector<double> pauses;
    for( int step = 0; step <= 40; ++step ) pauses.push_back( 25.0 * step );
    for( double d : { 0.01, 1.01, 4.9, 5.1 } ) pauses.push_back( d );
    for( double ref : { 100.0, 242.4, 356.6 } )
        for( int where = 0; where < 5; ++where )   // 0: the entry first visit; 1..4: damaged span frames 4..7
        {
            const double cap = where == 0 ? ref + 41.7 : 2.0 * ref + 41.7;
            for( double call : { 0.4, 3.0, cap - 1.0, cap - 1e-4, cap + 1e-4, cap + 500.0 } )
                for( double pause : pauses )
                {
                    FakeR4Ops ops;
                    ops.clean = ref;
                    const double ms = call + pause;
                    Outcome got;
                    r4policy::Reference r;
                    if( where == 0 )
                    {
                        ops.damaged = { 4 };
                        ops.visits = { ms, 3.2, ref };
                        ops.calls = { call, 3.2, ref };
                        r4policy::EntrySample s;
                        got = r4policy::runEntryTrial( ops, 4, &r, &s );
                    }
                    else
                    {
                        ops.damaged = { 4, 5, 6, 7 };
                        ops.visits = { ref };
                        ops.calls = { ref };
                        for( int f = 1; f <= 4; ++f )
                        {
                            ops.visits.push_back( f == where ? ms : 3.0 );
                            ops.calls.push_back( f == where ? call : 3.0 );
                        }
                        ops.visits.push_back( ref );
                        ops.calls.push_back( ref );
                        r4policy::SpanSample s;
                        got = r4policy::runSpanTrial( ops, 4, 7, 12, &r, &s );
                    }
                    // at most 5 ms of the excess (the probe's own work) counts toward the immediate refusal
                    const Outcome want = call + std::min( pause, 5.0 ) > cap ? Outcome::BadFrameStalled
                                         : ms <= cap ? Outcome::Held
                                                     : Outcome::OutOfBounds;
                    ++points;
                    if( got != want && ++mismatches <= 10 )
                        std::fprintf( stderr, "R4 B2 MISMATCH position %d call %.6f pause %.1f: got %s, want %s\n", where,
                                      call, pause, r4policy::outcomeName( got ), r4policy::outcomeName( want ) );
                }
        }
    std::fprintf( stderr, "R4 B2 sweep: %d points, %d mismatches\n", points, mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Sol r5 on ec4b721d (G7; TIMING-BOUND SWEEP, fake draws): the draw-path row printed its draw times and judged only the
// counts, so 2000 ms added to a damaged draw passed. Every one of the 15 draws is swept across two clean draws plus
// 41.7 ms: inside holds, past is out of bounds in every trial (the row fails), one bad trial is measured again.
TEST(CorruptFramePlayback, R4_ZB3_ADrawPastTwoCleanDrawsFailsTheRow)
{
    using r4policy::Outcome;
    struct FakeDrawOps
    {
        double clean = 0.0;
        bool cleanOk = true;
        std::vector<double> draws;
        size_t next = 0;
        bool cleanDraw( double *ms )
        {
            *ms = clean;
            return cleanOk;
        }
        double resolve = 0.0;   // the first resolve of the requested frame
        double gap = 0.0;       // caller time between steps, outside every step timer
        double clock = 0.0;
        int walks = 0, checks = 0;
        double now() const { return clock; }
        void startWalk( double *ms )
        {
            next = 0;
            ++walks;
            *ms = resolve;
            clock += resolve;
        }
        bool draw( double *ms )
        {
            clock += gap;
            *ms = draws[next++];
            clock += *ms;
            return next < draws.size();
        }
        void checkWalk( int ) { ++checks; }
    };
    int points = 0;
    int mismatches = 0;
    for( double ref : { 91.5, 242.4, 356.6 } )
    {
        const double cap = 2.0 * ref + 41.7;
        for( size_t at = 0; at < 15; ++at )
            for( double x : { 0.0, ref, cap - 1e-4, cap, cap + 1e-4, cap + 500.0, ref + 2000.0 } )
            {
                FakeDrawOps ops;
                ops.clean = ref;
                ops.draws.assign( 15, ref );
                ops.draws[at] = x;
                r4policy::Reference reference;
                int calls = 0;
                const int passing = r4policy::runRow( kR4Trials, [&]( int ) -> Outcome
                {
                    ++calls;
                    r4policy::DrawSample s;
                    return r4policy::runDrawTrial( ops, &reference, &s );
                } );
                ++points;
                const bool ok = x <= cap ? ( passing == 0 && calls == 1 ) : ( passing == -1 && calls == kR4Trials );
                if( !ok && ++mismatches <= 10 )
                    std::fprintf( stderr, "R4 B3 MISMATCH draw %zu at %.6f: passing %d calls %d\n", at, x, passing, calls );
            }
    }
    std::fprintf( stderr, "R4 B3 sweep: %d points, %d mismatches\n", points, mismatches );
    ASSERT_EQ( 0, mismatches );

    FakeDrawOps once;   // one slow draw in one trial only: the next trial holds
    once.clean = 100.0;
    once.draws.assign( 15, 100.0 );
    once.draws[7] = 2100.0;
    r4policy::Reference reference;
    const int passing = r4policy::runRow( kR4Trials, [&]( int ) -> Outcome
    {
        r4policy::DrawSample s;
        const Outcome o = r4policy::runDrawTrial( once, &reference, &s );
        once.draws[7] = 100.0;
        return o;
    } );
    ASSERT_EQ( 1, passing );
    r4policy::DrawSample s;
    once.draws[3] = std::numeric_limits<double>::quiet_NaN();
    ASSERT_TRUE( r4policy::runDrawTrial( once, &reference, &s ) == Outcome::TimingNotFinite );
    once.cleanOk = false;
    once.walks = once.checks = 0;
    ASSERT_TRUE( r4policy::runDrawTrial( once, &reference, &s ) == Outcome::CleanRenderFailed );
    // Adversary r6 A3 on fe4c4780: a failed clean draw runs no walk, so the walk's counts are not checked and the row
    // can measure again (the live row asserted them after every trial and failed on the walk it never ran).
    ASSERT_EQ( 0, once.walks );
    ASSERT_EQ( 0, once.checks );

    // Adversary r6 A1 on fe4c4780: the time to the first frame includes deciding what to draw. The first resolve is part
    // of the first step, swept across the cap with the render behind it.
    for( double resolve : { 0.0, 1.0, 141.6, 141.8, 2000.0 } )
    {
        FakeDrawOps slow;
        slow.clean = 100.0;
        slow.draws.assign( 15, 100.0 );
        slow.resolve = resolve;
        r4policy::Reference r;
        const Outcome got = r4policy::runDrawTrial( slow, &r, &s );
        ASSERT_TRUE( got == ( 100.0 + resolve <= 241.7 ? Outcome::Held : Outcome::OutOfBounds ) );
        ASSERT_TRUE( std::abs( s.totalMs - ( 1500.0 + resolve ) ) < 1e-6 );
        ASSERT_EQ( 1, slow.checks );
    }

    // Adversary r6 pass 2 A4 on cc79ef57: the time to the first frame is one continuous interval, gaps included.
    for( double gap : { 0.0, 0.5, 2000.0 } )
    {
        FakeDrawOps spaced;
        spaced.clean = 100.0;
        spaced.draws.assign( 15, 100.0 );
        spaced.gap = gap;
        r4policy::Reference r;
        ASSERT_TRUE( r4policy::runDrawTrial( spaced, &r, &s ) == Outcome::Held );
        ASSERT_TRUE( std::abs( s.totalMs - 15.0 * ( 100.0 + gap ) ) < 1e-6 );
    }
}

// Adversary r6 pass 2 A1 and A2 on cc79ef57. A1 (its input): 1.01 ms of probe work in front of a worker's hold leaves a
// 240.99 ms call inside the 241.7 ms cap while the visit reads 242 ms: refused at once, never measured again. A2: the
// second visit's slow reading is retried only when it took the known-bad shortcut; a reader that goes another way on a
// known-bad frame is refused, however fast.
TEST(CorruptFramePlayback, R4_ZB9_ProbeWorkDoesNotExcuseAStallAndTheSecondVisitTakesTheShortcut)
{
    using r4policy::Outcome;
    FakeR4Ops span;
    span.clean = 100.0;
    span.damaged = { 4, 5, 6, 7 };
    span.markedBeforeTimer = { 4, 5 };
    span.visits = { 100.0, 3.0, 3.0, 3.0, 242.0, 100.0 };
    span.calls = { 100.0, 3.0, 3.0, 3.0, 240.99, 100.0 };
    r4policy::Reference spanReference;
    r4policy::SpanSample s;
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &s ) == Outcome::BadFrameStalled );
    FakeR4Ops entry;
    entry.clean = 100.0;
    entry.damaged = { 4 };
    entry.visits = { 142.0, 3.0, 100.0 };
    entry.calls = { 140.99, 3.0, 100.0 };
    r4policy::Reference reference;
    r4policy::EntrySample e;
    ASSERT_TRUE( r4policy::runEntryTrial( entry, 4, &reference, &e ) == Outcome::BadFrameStalled );

    for( double second : { 3.0, 43.0 } )
    {
        FakeR4Ops other;
        other.clean = 100.0;
        other.damaged = { 4 };
        other.shortcutBroken = true;
        other.visits = { 3.0, second, 100.0 };
        r4policy::Reference r;
        const Outcome got = r4policy::runEntryTrial( other, 4, &r, &e );
        ASSERT_TRUE( got == Outcome::SecondVisitNotShortcut );
        ASSERT_TRUE( !r4policy::trialMayContinue( got ) );
    }
}

// Adversary r6 A8 and A9 on fe4c4780: a call reading that is not finite refuses the trial like any other time (-inf is
// under every stall bound), and a good visit that ran and returned no picture is reported as run.
TEST(CorruptFramePlayback, R4_ZB8_ACallReadingIsCheckedAndARanVisitIsReported)
{
    const double inf = std::numeric_limits<double>::infinity();
    for( double bad : { -inf, inf, std::numeric_limits<double>::quiet_NaN() } )
    {
        FakeR4Ops entry;
        entry.clean = 100.0;
        entry.damaged = { 4 };
        entry.visits = { 3.0, 3.0, 100.0 };
        entry.calls = { bad, 3.0, 100.0 };
        r4policy::Reference reference;
        r4policy::EntrySample e;
        ASSERT_TRUE( r4policy::runEntryTrial( entry, 4, &reference, &e ) == r4policy::Outcome::TimingNotFinite );
        FakeR4Ops span;
        span.clean = 100.0;
        span.damaged = { 4, 5, 6, 7 };
        span.visits = { 100.0, 3.0, 3.0, 3.0, 3.0, 100.0 };
        span.calls = { 100.0, bad, 3.0, 3.0, 3.0, 100.0 };
        r4policy::Reference spanReference;
        r4policy::SpanSample s;
        ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &s ) == r4policy::Outcome::TimingNotFinite );
    }
    FakeR4Ops damagedGood;
    damagedGood.clean = 100.0;
    damagedGood.damaged = { 4, 5 };
    damagedGood.visits = { 3.0, 3.0, 150.0 };
    r4policy::Reference reference;
    r4policy::EntrySample e;
    ASSERT_TRUE( r4policy::runEntryTrial( damagedGood, 4, &reference, &e ) == r4policy::Outcome::GoodFrameNoPicture );
    ASSERT_TRUE( r4policy::visitText( e.goodRan, e.worstGoodMs ) == "150.0 ms" );
}

// Sol r5 hardening on ec4b721d (fake clock): a busy poll that started inside the deadline and returned past it still
// started a 2 ms sleep. Swept over poll durations and idle times: no poll and no sleep starts past the deadline, and the
// wait completes exactly when a poll that started inside it saw the worker idle.
TEST(CorruptFramePlayback, R4_ZB4_NoSleepStartsPastTheIdleDeadline)
{
    int mismatches = 0;
    int points = 0;
    for( double pollMs : { 0.0, 0.5, 1.0, 3.0, 49.0, 100.0 } )
        for( double idleAt = 0.0; idleAt <= 60.0; idleAt += 0.5 )
        {
            double clock = 0.0;
            bool lateStart = false, sawIdle = false;
            const bool done = r4policy::waitUntilIdle(
                [&]
                {
                    lateStart = lateStart || clock > 50.0;
                    clock += pollMs;
                    sawIdle = clock >= idleAt;
                    return sawIdle;
                },
                [&] { return clock; },
                [&]
                {
                    lateStart = lateStart || clock >= 50.0;   // a sleep that starts at the deadline is wasted
                    clock += 2.0;
                },
                50.0 );
            ++points;
            if( lateStart || done != sawIdle ) ++mismatches;
        }
    std::fprintf( stderr, "R4 B4 sweep: %d points, %d mismatches\n", points, mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Sol r5 hardening on ec4b721d: an output of 65 words, zero except word 0 (equal to its canary) and word 63 (7, not
// sampled), read as neither a picture nor zeroed. A written output with a non-zero word is a picture.
TEST(CorruptFramePlayback, R4_ZB5_AWordThatMatchesItsCanaryIsStillAPicture)
{
    int mismatches = 0;
    for( size_t n : { (size_t)65, (size_t)1001, (size_t)6220800 } )
        for( size_t matching = 0; matching < r4policy::PictureProbe::kWords; ++matching )
        {
            std::vector<uint16_t> v( n, 0 );
            r4policy::PictureProbe probe;
            probe.plant( v.data(), n );
            std::fill( v.begin(), v.end(), (uint16_t)0 );
            v[r4policy::PictureProbe::position( matching, n )] = r4policy::PictureProbe::canary( matching );
            probe.classify( v.data(), n );
            if( !probe.picture || probe.zeroed || probe.wordsRead > r4policy::PictureProbe::kWords ) ++mismatches;
        }
    std::fprintf( stderr, "R4 B5: %d mismatches\n", mismatches );
    ASSERT_EQ( 0, mismatches );
}

// Sol r5 hardening on ec4b721d: a lock() that throws leaves nothing held, so the witness must not run the visit (whose
// own exception would hide the holder's).
TEST(CorruptFramePlayback, R4_ZB6_AThrowingLockRunsNoVisit)
{
    int visits = 0;
    std::string caught;
    try
    {
        r4policy::visitWhileHeld( [] { throw std::runtime_error( "lock failed" ); }, [] {},
                                  [&]
                                  {
                                      ++visits;
                                      throw std::runtime_error( "visit failed" );
                                  },
                                  250 );
    }
    catch( const std::runtime_error &e )
    {
        caught = e.what();
    }
    ASSERT_EQ( 0, visits );
    ASSERT_TRUE( caught == "lock failed" );
}

// Sol r5 hardening on ec4b721d: a trial refused before a visit ran printed it as 0.0 ms. It prints "not run".
TEST(CorruptFramePlayback, R4_ZB7_AVisitThatNeverRanIsNotReportedAsZero)
{
    FakeR4Ops entry;
    entry.clean = 100.0;
    entry.damaged = { 4 };
    entry.visits = { 150.0 };   // past one clean render: refused before the second and the good visits
    r4policy::Reference reference;
    r4policy::EntrySample e;
    ASSERT_TRUE( r4policy::runEntryTrial( entry, 4, &reference, &e ) == r4policy::Outcome::BadFrameStalled );
    ASSERT_TRUE( e.badFirstRan && !e.badSecondRan && !e.goodRan );
    ASSERT_TRUE( r4policy::visitText( e.badFirstRan, e.badFirstMs ) == "150.0 ms" );
    ASSERT_TRUE( r4policy::visitText( e.badSecondRan, e.badSecondMs ) == "not run" );

    FakeR4Ops span;
    span.clean = 100.0;
    span.damaged = { 3, 4, 5, 6, 7 };   // a damaged predecessor: no damaged visit runs
    span.visits = { 3.0 };
    r4policy::Reference spanReference;
    r4policy::SpanSample s;
    ASSERT_TRUE( r4policy::runSpanTrial( span, 4, 7, 12, &spanReference, &s ) == r4policy::Outcome::GoodFrameNoPicture );
    ASSERT_TRUE( !s.damagedRan && !s.seekRan );
}

// R2 (decode registry), C1: each bad frame is BAD after one request, a second request does not call the decoder, the
// count is exact, and no clean frame is ever marked.
TEST(CorruptFramePlayback, R2_BadFrameIsDecodedOnceAndCountedExactly)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::vector<uint64_t> bad = { 3, 7, 8 };
    const std::string path = ws.buildMany( Damage::C1_SoiOverwritten, bad, "C1_multi" );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    mlvObject_t *video = fixture.video();
    std::vector<uint16_t> raw( (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes );
    // r2: the open's preview prefetch can decode (and mark) frames before this row starts, which is why r1 read a decode
    // count of 0 here. Cancel it and start from a fresh registry, so the count below is the row's own.
    mlvCancelPreviewPrefetch( video );
    ASSERT_EQ( 0, mlvFrameHealthInit( video ) );
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    for( int pass = 0; pass < 2; ++pass )
    {
        for( uint64_t i = 0; i < getMlvFrames( video ); ++i )
        {
            const bool isBad = i == 3 || i == 7 || i == 8;
            ASSERT_EQ( isBad ? 1 : 0, getMlvRawFrameUint16( video, i, raw.data() ) );
            ASSERT_EQ( isBad ? 1 : 0, mlvFrameIsKnownBad( video, i ) );
        }
    }
    // Exactly one decode attempt per bad frame across both passes, whichever reader (the foreground or the raw-uint16
    // prefetch ring) gets there first: the first-decode claim serialises them, and the second pass never decodes.
    for( uint64_t k : bad ) ASSERT_EQ( (uint32_t)1, mlvRawUint16DecodeCountForTesting( k ) );
    ASSERT_EQ( (int64_t)3, mlvBadFrameCount( video ) );
    mlvResetRawUint16DecodeCountsForTesting( 0 );
    mlvCancelPreviewPrefetch( video );
}

// R2, C3/C5/C7: the lost frame's placeholder is BAD from the open, without a decode, and only it.
TEST(CorruptFramePlayback, R2_PlaceholderIsBadFromTheOpen)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const Damage classes[] = { Damage::C3_SizePastEof, Damage::C5_HeaderZeroed, Damage::C7_SizeBelowHeader };
    for( Damage cls : classes )
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, ws.build( cls, 6 ) ) );
        std::fprintf( stderr, "R2 class %s regions=%u placeholders=%u\n", corrupt_clip::damageName( cls ),
                      fixture.video()->index_damage_regions, fixture.video()->index_placeholder_frames );
        ASSERT_EQ( (int64_t)1, mlvBadFrameCount( fixture.video() ) );
        ASSERT_EQ( 1, mlvFrameIsKnownBad( fixture.video(), 6 ) );
        ASSERT_EQ( (uint32_t)1, fixture.video()->index_placeholder_frames );
        ASSERT_TRUE( fixture.video()->index_damage_regions >= 1 );
        ASSERT_EQ( (uint32_t)( ws.vidfs()[6].frameNumber ), fixture.video()->video_index[6].frame_number );
    }
}

// R5 (resolve) on a real clip: a lost frame resolves to the previous good one without a decode.
TEST(CorruptFramePlayback, R5_ResolveNeverDecodes)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    // The leading-run case: frames 0 and 1 fail to decode, so both show frame 2.
    MlvPipelineFixture leading;
    ASSERT_TRUE( openDamaged( &leading, ws.buildMany( Damage::C1_SoiOverwritten, { 0, 1 }, "C1_leading" ) ) );
    std::vector<uint16_t> raw( (size_t)leading.video()->RAWI.xRes * (size_t)leading.video()->RAWI.yRes );
    ASSERT_EQ( 1, getMlvRawFrameUint16( leading.video(), 0, raw.data() ) );
    ASSERT_EQ( 1, getMlvRawFrameUint16( leading.video(), 1, raw.data() ) );
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    ASSERT_EQ( (int64_t)2, mlvResolveDisplayFrame( leading.video(), 0 ) );
    ASSERT_EQ( (int64_t)2, mlvResolveDisplayFrame( leading.video(), 1 ) );
    ASSERT_EQ( (int64_t)5, mlvResolveDisplayFrame( leading.video(), 5 ) );
    for( uint64_t i = 0; i < getMlvFrames( leading.video() ); ++i )
        ASSERT_EQ( (uint32_t)0, mlvRawUint16DecodeCountForTesting( i ) );
    mlvResetRawUint16DecodeCountsForTesting( 0 );

    MlvPipelineFixture gap;
    ASSERT_TRUE( openDamaged( &gap, ws.build( Damage::C3_SizePastEof, 9 ) ) );
    ASSERT_EQ( (int64_t)8, mlvResolveDisplayFrame( gap.video(), 9 ) );
    ASSERT_EQ( (int64_t)10, mlvResolveDisplayFrame( gap.video(), 10 ) );
    mlvCancelPreviewPrefetch( leading.video() );
}

// R6 (leak): 1000 requests of a C1 frame (registry reset each time, so every one is a real decode attempt) plus the
// C2 and clean frames leave lj92's live-handle counter where it started.
TEST(CorruptFramePlayback, R6_NoDecoderLeakPerBadFrame)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, ws.build( Damage::C1_SoiOverwritten, 5 ) ) );
    mlvObject_t *video = fixture.video();
    std::vector<uint16_t> raw( (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes );
    const long before = lj92_live_handles_for_testing();
    for( int n = 0; n < 1000; ++n )
    {
        ASSERT_EQ( 0, mlvFrameHealthInit( video ) );
        ASSERT_EQ( 1, getMlvRawFrameUint16Uncached( video, 5, raw.data() ) );
    }
    for( uint64_t i = 0; i < getMlvFrames( video ); ++i ) (void)getMlvRawFrameUint16Uncached( video, i, raw.data() );
    ASSERT_EQ( before, lj92_live_handles_for_testing() );

    MlvPipelineFixture zeroed;
    ASSERT_TRUE( openDamaged( &zeroed, ws.build( Damage::C2_EntropyZeroed, 5 ) ) );
    for( int n = 0; n < 50; ++n ) (void)getMlvRawFrameUint16Uncached( zeroed.video(), 5, raw.data() );
    ASSERT_EQ( before, lj92_live_handles_for_testing() );
}

// R8 (MAPP): MAPP_VERSION is 4; a v3 MAPP of a damaged clip is ignored and the clip is walked again. r1 adversary A8:
// a v4 MAPP that holds placeholders (saved for a damaged clip) is not trusted either -- nothing binds the sidecar to
// the source bytes and a restored clip must not inherit a lost slot -- so the clip is walked again (the walk gives
// the same index); a clean clip's v4 MAPP still loads without a walk.
TEST(CorruptFramePlayback, R8_MappV4RoundTripsPlaceholdersAndV3IsIgnored)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string clip = ws.build( Damage::C3_SizePastEof, 6 );
    char error[256] = { 0 };
    int code = MLV_ERR_NONE;
    mlvObject_t *writer = initMlvObjectWithClip( const_cast<char *>( clip.c_str() ), MLV_OPEN_MAPP, &code, error );
    ASSERT_EQ( MLV_ERR_NONE, code );
    const uint64_t walkedFrames = getMlvFrames( writer );
    const uint64_t walkedDigest = corrupt_clip::indexDigest( writer, false );
    freeMlvObject( writer );
    ASSERT_EQ( (uint64_t)16, walkedFrames );

    std::vector<uint8_t> mapp;
    ASSERT_TRUE( corrupt_clip::readFile( Workspace::mappPath( clip ), &mapp ) );
    ASSERT_EQ( (unsigned)4, (unsigned)mapp[offsetof( mapp_header_t, mapp_version )] );
    {
        MlvPipelineFixture loaded;
        ASSERT_TRUE( openDamaged( &loaded, clip ) );
        ASSERT_TRUE( loaded.video()->index_damage_regions >= 1 );   // the placeholder MAPP was refused: walked again
        ASSERT_EQ( walkedFrames, getMlvFrames( loaded.video() ) );
        ASSERT_EQ( walkedDigest, corrupt_clip::indexDigest( loaded.video(), false ) );
        ASSERT_EQ( 1, mlvFrameIsKnownBad( loaded.video(), 6 ) );
        ASSERT_EQ( (int64_t)1, mlvBadFrameCount( loaded.video() ) );
    }
    {
        // A clean clip's v4 MAPP loads (no walk: no damage counted) and indexes exactly as the walk does.
        const std::string cleanClip = ws.buildMany( Damage::C1_SoiOverwritten, {}, "clean_for_mapp" );
        int cleanCode = MLV_ERR_NONE;
        mlvObject_t *cleanWriter =
            initMlvObjectWithClip( const_cast<char *>( cleanClip.c_str() ), MLV_OPEN_MAPP, &cleanCode, error );
        ASSERT_EQ( MLV_ERR_NONE, cleanCode );
        const uint64_t cleanDigest = corrupt_clip::indexDigest( cleanWriter, false );
        freeMlvObject( cleanWriter );
        MlvPipelineFixture cleanLoaded;
        ASSERT_TRUE( openDamaged( &cleanLoaded, cleanClip ) );
        ASSERT_EQ( cleanDigest, corrupt_clip::indexDigest( cleanLoaded.video(), false ) );
        ASSERT_EQ( (int64_t)0, mlvBadFrameCount( cleanLoaded.video() ) );
    }

    // A v3 MAPP (what the old walk saved for this clip) is ignored: the clip is walked again.
    mapp[offsetof( mapp_header_t, mapp_version )] = 3;
    ASSERT_TRUE( corrupt_clip::writeFile( Workspace::mappPath( clip ), mapp, mapp.size() ) );
    MlvPipelineFixture rewalked;
    ASSERT_TRUE( openDamaged( &rewalked, clip ) );
    ASSERT_TRUE( rewalked.video()->index_damage_regions >= 1 );
    ASSERT_EQ( walkedFrames, getMlvFrames( rewalked.video() ) );
}

// R4, a 4-frame damaged span (C1 on 4..7): playing into it and a seek to the frame after it stay bounded, with
// always-AMaZE and caching on: every damaged call within two clean renders plus 41.7 ms, and the two good frames (frame 3:
// one cache wait at most, and the seek) within two renders of the reference timed during their wait plus 41.7 ms
// (adversary A7 on 5c647142: this line used to say one render for the span calls, which the row never enforced). The 500 ms seek cap is printed only. The same trials and reference rule as R4 above
// (r4policy::runSpanTrial, at most kR4Trials); the span frames must be known bad in every trial.
TEST(CorruptFramePlayback, R4_SeekPastADamagedSpanIsBounded)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const std::string path = ws.buildMany( Damage::C1_SoiOverwritten, { 4, 5, 6, 7 }, "C1_span" );
    ASSERT_TRUE( !path.empty() );
    LoadCompanion companion( ws.cleanPath() );
    r4policy::Reference reference;
    const int passingTrial = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        LiveR4Ops ops( &fixture, &companion );
        r4policy::SpanSample s;
        const r4policy::Outcome outcome = r4policy::runSpanTrial( ops, 4, 7, 12, &reference, &s );
        // Printed before the cache is disabled (which waits for every worker), so a measured failure is always logged.
        // Pass-4 A5 on ed43b75e: a trial that stopped before the seek prints "not run", never a 0.0 ms seek that met
        // the cap.
        char seek[64];
        if( s.seekRan )
            std::snprintf( seek, sizeof seek, "%.1f ms (500 ms cap %s)", s.seekMs, s.seekMs <= 500.0 ? "met" : "MISSED" );
        else
            std::snprintf( seek, sizeof seek, "not run" );
        std::fprintf( stderr, "R4 span: clean %.1f ms, worst in span %s (damaged frames %s), seek past span "
                              "%s (reference %.1f ms, cached good frames %llu, damaged visits that took the known-bad "
                              "shortcut %d, positions 0x%llx; trial %d of at most %d: %s)%s\n",
                      s.cleanMs, r4policy::visitText( s.spanRan, s.worstSpanMs ).c_str(),
                      r4policy::visitText( s.damagedRan, s.worstDamagedMs ).c_str(), seek, s.refMs,
                      (unsigned long long)s.cachedGood, s.shortcutVisits, (unsigned long long)s.shortcutMask, trial + 1,
                      kR4Trials, r4policy::outcomeName( outcome ), loadText( s.good ).c_str() );
        disableMlvCaching( ops.video );
        return outcome;
    } );
    ASSERT_TRUE( passingTrial >= 0 );
}

// R9 (batch, the named behaviour change): the CDNG per-frame contract is unchanged -- a frame that cannot be written
// goes through BatchPrompts::shouldSkipFrame -> result.framesSkipped++ (src/batch/CdngSequenceExport.cpp:325-331), no
// batch code changed -- and a C5 clip, which used to fail to OPEN (blockSize 0: "Invalid blockSize", MLV_ERR_INVALID),
// now opens and exports every frame slot through that same per-frame path.
TEST(CorruptFramePlayback, R9_DamagedClipExportsThroughTheExistingPerFramePath)
{
    struct RestoreFlags
    {
        const bool batchMode = BatchContext::isBatchMode();
        const bool skipErrors = BatchContext::skipErrors();
        ~RestoreFlags()
        {
            BatchContext::setBatchMode( batchMode );
            BatchContext::setSkipErrors( skipErrors );
        }
    } restore;
    BatchContext::setBatchMode( true );
    BatchContext::setSkipErrors( true );
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const Damage classes[] = { Damage::C5_HeaderZeroed, Damage::C1_SoiOverwritten };
    for( Damage cls : classes )
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, ws.build( cls, 6 ) ) );
        QTemporaryDir out;
        ASSERT_TRUE( out.isValid() );
        const ProcessResult result = CdngSequenceExport::exportCdngSequence(
            fixture.video(), out.path(), QStringLiteral( "r9" ), CODEC_CDNG, CODEC_CNDG_DEFAULT, 1, 16, 1.0, 1.0,
            false, false );
        std::fprintf( stderr, "R9 %s success=%d exported=%d skipped=%d error=%s\n", corrupt_clip::damageName( cls ),
                      result.success ? 1 : 0, result.framesExported, result.framesSkipped,
                      result.errorMessage.toLocal8Bit().constData() );
        ASSERT_TRUE( result.success );
        ASSERT_EQ( 16, result.framesExported + result.framesSkipped );
        ASSERT_TRUE( result.framesExported >= 15 );
        if( cls == Damage::C5_HeaderZeroed )
        {
            // r1 adversary A6: the placeholder is refused and SKIPPED, never exported as a copy of frame 5.
            ASSERT_EQ( 1, result.framesSkipped );
            ASSERT_EQ( 15, result.framesExported );
        }
    }
}

// R7 (no regression): the clean copies index and hash exactly as at 37aa1916 (values below were printed by this test
// at 37aa1916; see the lane log). The clean source fixture's whole video_index is pinned field by field.
TEST(CorruptFramePlayback, R7_CleanClipsIndexAndHashAsBefore)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    corrupt_clip::CleanPins pins;
    ASSERT_TRUE( corrupt_clip::computeCleanPins( &ws, &pins ) );
    std::fprintf( stderr, "R7 PIN source_index=0x%016llx lj92_index=0x%016llx lj92_source_hashes=0x%016llx "
                          "decompressed_index=0x%016llx decompressed_source_hashes=0x%016llx frames=%llu/%llu/%llu\n",
                  (unsigned long long)pins.sourceIndex, (unsigned long long)pins.lj92Index,
                  (unsigned long long)pins.lj92SourceHashes, (unsigned long long)pins.decompressedIndex,
                  (unsigned long long)pins.decompressedSourceHashes, (unsigned long long)pins.sourceFrames,
                  (unsigned long long)pins.lj92Frames, (unsigned long long)pins.decompressedFrames );
    ASSERT_EQ( (uint64_t)16, pins.sourceFrames );
    ASSERT_EQ( (uint64_t)16, pins.lj92Frames );
    ASSERT_EQ( (uint64_t)16, pins.decompressedFrames );
    ASSERT_EQ( corrupt_clip::kPinSourceIndex, pins.sourceIndex );
    ASSERT_EQ( corrupt_clip::kPinLj92Index, pins.lj92Index );
    ASSERT_EQ( corrupt_clip::kPinLj92SourceHashes, pins.lj92SourceHashes );
    ASSERT_EQ( corrupt_clip::kPinDecompressedIndex, pins.decompressedIndex );
    ASSERT_EQ( corrupt_clip::kPinDecompressedSourceHashes, pins.decompressedSourceHashes );
}

// ---- r2 rows: one per adversary pass-2 item (db8dadf2 A1-A6), each run on the round's head. ----

// r2 G1 = pass-2 A6 (stress): eight readers race on one C1 frame's FIRST decode, many times. The frame is decoded once
// and counted once. On aaa9a86b the claimer stored UNKNOWN before mlvMarkFrameBad, so a waiting reader could claim the
// frame in that window, decode it again and count it again. Even iterations hold that window open with the test-only
// mark delay (2 ms); odd iterations race with no delay. The registry is reset (mlvFrameHealthInit) before each one.
TEST(CorruptFramePlayback, R2_A6_RacingReadersDecodeABadFrameOnce)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const uint64_t k = 7;
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, ws.build( Damage::C1_SoiOverwritten, k ) ) );
    mlvObject_t *video = fixture.video();
    mlvCancelPreviewPrefetch( video );
    struct Restore
    {
        ~Restore()
        {
            mlvSetMarkFrameBadDelayForTesting( 0 );
            mlvResetRawUint16DecodeCountsForTesting( 0 );
        }
    } restore;
    const size_t pixels = (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes;
    const int kThreads = 8;
    const int kIterations = 40;
    int badIterations = 0;
    uint32_t worstDecodes = 0;
    int64_t worstCount = 0;
    int wrongReturns = 0;
    for( int it = 0; it < kIterations; ++it )
    {
        mlvSetMarkFrameBadDelayForTesting( ( it % 2 ) == 0 ? 2000 : 0 );
        ASSERT_EQ( 0, mlvFrameHealthInit( video ) );
        mlvResetRawUint16DecodeCountsForTesting( 1 );
        std::atomic<int> ready( 0 );
        std::atomic<bool> go( false );
        std::atomic<int> failedReads( 0 );
        std::vector<std::thread> threads;
        for( int t = 0; t < kThreads; ++t )
        {
            threads.emplace_back( [&]()
            {
                std::vector<uint16_t> raw( pixels );
                ready.fetch_add( 1 );
                while( !go.load() ) std::this_thread::yield();
                if( getMlvRawFrameUint16Uncached( video, k, raw.data() ) == 1 ) failedReads.fetch_add( 1 );
            } );
        }
        while( ready.load() < kThreads ) std::this_thread::yield();
        go.store( true );
        for( std::thread &t : threads ) t.join();
        const uint32_t decodes = mlvRawUint16DecodeCountForTesting( k );
        const int64_t count = mlvBadFrameCount( video );
        if( decodes != 1 || count != 1 || !mlvFrameIsKnownBad( video, k ) ) ++badIterations;
        if( failedReads.load() != kThreads ) ++wrongReturns;
        if( decodes > worstDecodes ) worstDecodes = decodes;
        if( count > worstCount ) worstCount = count;
    }
    std::fprintf( stderr, "R2 A6 race: %d of %d iterations decoded or counted the bad frame more than once (worst "
                          "decodes=%u, worst count=%lld), wrong returns=%d\n",
                  badIterations, kIterations, (unsigned)worstDecodes, (long long)worstCount, wrongReturns );
    ASSERT_EQ( 0, wrongReturns );
    ASSERT_EQ( (uint32_t)1, worstDecodes );
    ASSERT_EQ( (int64_t)1, worstCount );
    ASSERT_EQ( 0, badIterations );
}

// r2 = pass-2 A1: the first visit to frame 7 of a 4-frame damaged span (C1 on 4..7; no cache, no prefetch) runs the
// decode worker's own step-back (BadFramePlaybackPolicy::acquireHeldFrame) against the real reader: 7, 6, 5, 4 fail and
// are marked, intact frame 3 is decoded and held. Nothing is zeroed, so no black present exists to be counted as a
// skipped frame. A second visit resolves to 3 at once and decodes none of the span.
TEST(CorruptFramePlayback, R2_A1_DamagedSpanHoldsTheIntactFrame)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, ws.buildMany( Damage::C1_SoiOverwritten, { 4, 5, 6, 7 }, "C1_span_a1" ) ) );
    mlvObject_t *video = fixture.video();
    mlvCancelPreviewPrefetch( video );
    // The open's preview prefetch may already have decoded (and marked) the span; a fresh registry makes this the
    // first visit the finding describes (on the r2 RED-built binary, without this reset, 7 resolved straight to 3).
    ASSERT_EQ( 0, mlvFrameHealthInit( video ) );
    ASSERT_EQ( (int64_t)0, mlvBadFrameCount( video ) );
    std::vector<uint16_t> raw( (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes );
    std::vector<int64_t> tried;
    const auto resolve = [video]( int64_t requested ) -> int64_t
    {
        return BadFramePlaybackPolicy::sourceFrameFor( requested,
                                                       mlvResolveDisplayFrame( video, (uint64_t)requested ) );
    };
    const auto decode = [&]( int64_t f ) -> bool
    {
        tried.push_back( f );
        return getMlvRawFrameUint16Uncached( video, (uint64_t)f, raw.data() ) == 0;
    };
    int64_t source = -1;
    const int64_t bound = BadFramePlaybackPolicy::heldFrameStepBound( getMlvFrames( video ) );
    const bool ok = BadFramePlaybackPolicy::acquireHeldFrame( 7, resolve, decode, &source, bound );
    std::fprintf( stderr, "R2 A1 first visit: ok=%d source=%lld tried=%zu\n", ok ? 1 : 0, (long long)source,
                  tried.size() );
    ASSERT_TRUE( ok );
    ASSERT_EQ( (int64_t)3, source );
    ASSERT_EQ( (size_t)5, tried.size() );
    ASSERT_EQ( ws.cleanHashes()[3],
               corrupt_clip::fnv( corrupt_clip::kFnvBasis, raw.data(), raw.size() * sizeof( uint16_t ) ) );
    ASSERT_EQ( (int64_t)4, mlvBadFrameCount( video ) );
    ASSERT_EQ( 0, mlvFrameIsKnownBad( video, 3 ) );
    for( uint64_t i = 4; i <= 7; ++i ) ASSERT_EQ( 1, mlvFrameIsKnownBad( video, i ) );

    tried.clear();
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    source = -1;
    ASSERT_TRUE( BadFramePlaybackPolicy::acquireHeldFrame( 7, resolve, decode, &source, bound ) );
    ASSERT_EQ( (int64_t)3, source );
    ASSERT_EQ( (size_t)1, tried.size() );
    for( uint64_t i = 4; i <= 7; ++i ) ASSERT_EQ( (uint32_t)0, mlvRawUint16DecodeCountForTesting( i ) );
    mlvResetRawUint16DecodeCountsForTesting( 0 );
}

// r4 (CoS G7 b): time to first frame on the DRAW path's redraw route, measured against the real reader and the real
// full render (getMlvProcessedFrame8Scaled, the call drawFrame makes on its CPU route). The fixture has 16 frames, so
// the longest span it holds is 14 (C1 on 1..14, intact frame 0, request 14, a fresh registry: the first visit). Each
// redraw step is BadFramePlaybackPolicy::nextBadFrameRedraw, the helper drawFrame calls. The row asserts counts only
// (15 renders, 14 redraws, intact frame 0 shown, 14 frames BAD); the times are printed for the PR, with the per-step
// cost times 300 as the projection for a 300-frame span (the console row R4_G7 covers spans of 300 by count).
// r6 (sol r5): the times are judged too (r4policy::runDrawTrial): every draw costs at most two clean draws plus 41.7 ms,
// measured again in a fresh open up to kR4Trials times.
struct LiveDrawOps
{
    explicit LiveDrawOps( MlvPipelineFixture *fixture )
        : video( fixture->video() ), out( (size_t)fixture->width() * (size_t)fixture->height() * 3u )
    {
    }
    static constexpr int64_t kRequested = 14;
    // getMlvProcessedFrame8Scaled( .., 2 threads, scale 1 ) reports no status: the output is blanked before a render
    // (outside its timer), and a render that produced a picture leaves it non-uniform.
    bool pictured() const
    {
        for( size_t i = 1; i < out.size(); ++i )
            if( out[i] != out[0] ) return true;
        return false;
    }
    double now() const { return msSince( origin ); }
    bool cleanDraw( double *ms )
    {
        std::fill( out.begin(), out.end(), (uint8_t)0 );
        const auto start = std::chrono::steady_clock::now();
        getMlvProcessedFrame8Scaled( video, 15, out.data(), 2, 1 );   // a clean full render (scale 1), for reference
        *ms = msSince( start );
        return mlvFrameIsKnownBad( video, 15 ) == 0 && pictured();
    }
    int64_t resolve() const
    {
        return BadFramePlaybackPolicy::sourceFrameFor( kRequested, mlvResolveDisplayFrame( video, (uint64_t)kRequested ) );
    }
    void startWalk( double *ms )
    {
        healthInit = mlvFrameHealthInit( video );
        redraws = 0;
        const auto start = std::chrono::steady_clock::now();
        rendered = resolve();
        *ms = msSince( start );
    }
    bool draw( double *ms )
    {
        std::fill( out.begin(), out.end(), (uint8_t)0 );
        int64_t next = -1;
        const auto isKnownBad = [this]( int64_t f ) -> bool { return mlvFrameIsKnownBad( video, (uint64_t)f ) != 0; };
        const auto again = [this]() -> int64_t { return resolve(); };
        const auto start = std::chrono::steady_clock::now();
        getMlvProcessedFrame8Scaled( video, (uint64_t)rendered, out.data(), 2, 1 );
        const bool more = BadFramePlaybackPolicy::nextBadFrameRedraw( &redraws, getMlvFrames( video ), rendered,
                                                                      isKnownBad, again, &next );
        *ms = msSince( start );
        if( more ) rendered = next;
        return more;
    }
    // The counts hold on every walk: they are not timing, and are never retried.
    void checkWalk( int draws )
    {
        ASSERT_EQ( 0, healthInit );
        ASSERT_EQ( 15, draws );
        ASSERT_EQ( (int64_t)14, redraws );
        ASSERT_EQ( (int64_t)0, rendered );
        ASSERT_EQ( (int64_t)14, mlvBadFrameCount( video ) );
        ASSERT_EQ( 0, mlvFrameIsKnownBad( video, 0 ) );
        ASSERT_TRUE( pictured() );   // the walk ended on a rendered picture
    }
    mlvObject_t *video;
    std::vector<uint8_t> out;
    int healthInit = -1;
    int64_t rendered = -1, redraws = 0;
    const std::chrono::steady_clock::time_point origin = std::chrono::steady_clock::now();
};

TEST(CorruptFramePlayback, R4_G7_DrawPathRedrawAcrossADamagedSpanMeasured)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    std::vector<uint64_t> span;
    for( uint64_t i = 1; i <= 14; ++i ) span.push_back( i );
    const std::string path = ws.buildMany( Damage::C1_SoiOverwritten, span, "C1_span_g7" );
    ASSERT_TRUE( !path.empty() );
    r4policy::Reference reference;
    const int passingTrial = r4policy::runRow( kR4Trials, [&]( int trial ) -> r4policy::Outcome
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        LiveDrawOps ops( &fixture );
        mlvCancelPreviewPrefetch( ops.video );
        ASSERT_EQ( (uint64_t)16, getMlvFrames( ops.video ) );
        r4policy::DrawSample s;
        const r4policy::Outcome outcome = r4policy::runDrawTrial( ops, &reference, &s );
        const double perStepMs = s.draws > 0 ? s.totalMs / s.draws : 0.0;
        std::fprintf( stderr, "R4 G7 draw path: span=14 renders=%d redraws=%lld shown=%lld time_to_first_frame=%.1f ms "
                              "per_render_mean=%.2f ms worst_render=%.2f ms clean_render=%.2f ms "
                              "projected_300_span=%.0f ms (300 x per_render_mean) (reference %.2f ms; trial %d of at "
                              "most %d: %s)\n",
                      s.draws, (long long)ops.redraws, (long long)ops.rendered, s.totalMs, perStepMs, s.worstDrawMs,
                      s.cleanMs, 300.0 * perStepMs, s.refMs, trial + 1, kR4Trials, r4policy::outcomeName( outcome ) );
        return outcome;
    } );
    ASSERT_TRUE( passingTrial >= 0 );
}

// r2 = pass-2 A2: damaged headers on frames 0 and 2 (C5) keep intact frame 1, which sits before the first good VIDF the
// walk had seen: it stays GOOD, at index 1, with the clean hash; only 0 and 2 are BAD.
TEST(CorruptFramePlayback, R2_A2_IntactFrameBeforeTheFirstGoodVidfStaysGood)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, ws.buildMany( Damage::C5_HeaderZeroed, { 0, 2 }, "C5_0_2" ) ) );
    mlvObject_t *video = fixture.video();
    std::fprintf( stderr, "R2 A2 frames=%llu bad=%lld placeholders=%u\n", (unsigned long long)getMlvFrames( video ),
                  (long long)mlvBadFrameCount( video ), video->index_placeholder_frames );
    ASSERT_EQ( (uint64_t)16, getMlvFrames( video ) );
    ASSERT_EQ( (int64_t)2, mlvBadFrameCount( video ) );
    ASSERT_EQ( 0, mlvFrameIsKnownBad( video, 1 ) );
    ASSERT_EQ( (uint32_t)ws.vidfs()[1].frameNumber, video->video_index[1].frame_number );
    for( uint64_t i = 0; i < 16; ++i )
    {
        if( i == 0 || i == 2 )
        {
            ASSERT_EQ( 1, mlvFrameIsKnownBad( video, i ) );
            continue;
        }
        uint64_t hash = 0;
        ASSERT_EQ( 0, corrupt_clip::decodedHash( video, i, &hash ) );
        ASSERT_EQ( ws.cleanHashes()[i], hash );
    }
}

// r2 = pass-2 A3: a frame-number gap of 257 (frame 1's header zeroed and frames 2..15 renumbered +256, with their
// timestamps moved 256 periods on, so the time gap agrees) is filled with placeholders: every later frame keeps its
// position (frame j at index j + 256) and its clean hash. On db8dadf2 the bound was 256 and frame 2 landed at index 1.
TEST(CorruptFramePlayback, R2_A3_AGapOf257KeepsLaterPositions)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    const uint32_t shift = 256;
    const std::string path = ws.buildCustom( "C5_gap257",
        [shift]( std::vector<uint8_t> *b, const std::vector<corrupt_clip::VidfLoc> &v )
        {
            const uint64_t period = v[2].timestamp - v[1].timestamp;
            std::memset( b->data() + v[1].block, 0, 16 );
            for( size_t j = 2; j < v.size(); ++j )
            {
                corrupt_clip::wr32( b, v[j].block + 16, v[j].frameNumber + shift );
                corrupt_clip::wr64( b, v[j].block + 8, v[j].timestamp + (uint64_t)shift * period );
            }
        } );
    ASSERT_TRUE( !path.empty() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, path ) );
    mlvObject_t *video = fixture.video();
    std::fprintf( stderr, "R2 A3 frames=%llu placeholders=%u bad=%lld\n", (unsigned long long)getMlvFrames( video ),
                  video->index_placeholder_frames, (long long)mlvBadFrameCount( video ) );
    ASSERT_EQ( (uint64_t)( 16 + shift ), getMlvFrames( video ) );
    ASSERT_EQ( (uint32_t)( shift + 1 ), video->index_placeholder_frames );
    ASSERT_EQ( (int64_t)( shift + 1 ), mlvBadFrameCount( video ) );
    for( uint64_t j = 0; j < 16; ++j )
    {
        if( j == 1 ) continue;
        const uint64_t at = j == 0 ? 0 : j + shift;
        ASSERT_EQ( 0, mlvFrameIsKnownBad( video, at ) );
        ASSERT_EQ( (uint32_t)( ws.vidfs()[j].frameNumber + ( j == 0 ? 0 : shift ) ), video->video_index[at].frame_number );
        uint64_t hash = 0;
        ASSERT_EQ( 0, corrupt_clip::decodedHash( video, at, &hash ) );
        ASSERT_EQ( ws.cleanHashes()[j], hash );
    }
    for( uint64_t at = 1; at <= shift + 1; ++at ) ASSERT_EQ( 1, mlvFrameIsKnownBad( video, at ) );
}

// r2 = pass-2 A4: when the walk's resync cannot allocate its window (mode 1) or its read fails (mode 2), the open fails
// with MLV_ERR_IO and writes no MAPP (a shortened index is never kept or saved). The same clip opens with every frame
// once the fault is gone, so the failure was the fault's, not the clip's.
TEST(CorruptFramePlayback, R2_A4_ResyncAllocOrReadFailureFailsTheOpenAndWritesNoMapp)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    struct Restore
    {
        ~Restore() { mlvSetResyncFailureForTesting( 0 ); }
    } restore;
    const int modes[] = { 1, 2 };
    for( int mode : modes )
    {
        const std::string clip = ws.buildMany( Damage::C5_HeaderZeroed, { 6 }, mode == 1 ? "C5_a4_alloc" : "C5_a4_read" );
        ASSERT_TRUE( !clip.empty() );
        const std::string mapp = Workspace::mappPath( clip );
        std::remove( mapp.c_str() );
        char error[256] = { 0 };
        int code = MLV_ERR_NONE;
        mlvSetResyncFailureForTesting( mode );
        mlvObject_t *failed = initMlvObjectWithClip( const_cast<char *>( clip.c_str() ), MLV_OPEN_MAPP, &code, error );
        mlvSetResyncFailureForTesting( 0 );
        freeMlvObject( failed );
        FILE *written = std::fopen( mapp.c_str(), "rb" );
        const bool mappWritten = written != nullptr;
        if( written ) std::fclose( written );
        std::fprintf( stderr, "R2 A4 mode=%d code=%d mapp_written=%d error=%s\n", mode, code, mappWritten ? 1 : 0, error );
        ASSERT_EQ( (int)MLV_ERR_IO, code );
        ASSERT_TRUE( !mappWritten );

        int cleanCode = MLV_ERR_NONE;
        mlvObject_t *opened = initMlvObjectWithClip( const_cast<char *>( clip.c_str() ), MLV_OPEN_MAPP, &cleanCode, error );
        const uint64_t frames = getMlvFrames( opened );
        freeMlvObject( opened );
        ASSERT_EQ( (int)MLV_ERR_NONE, cleanCode );
        ASSERT_EQ( (uint64_t)16, frames );
    }
}

// r2 = pass-2 A5: a JPEG2K frame whose payload is 36 zero bytes (layout version 0) is a DATA failure: one request marks
// it BAD, a second request does not decode it, and it resolves to the previous frame. The frame is swapped into frame 6
// of the open clean clip (videoClass JPEG2K, its index entry and chunk file pointed at a temp file) for those calls.
TEST(CorruptFramePlayback, R2_A5_Jpeg2kLayoutVersionZeroIsBad)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( openDamaged( &fixture, ws.cleanPath() ) );
    mlvObject_t *video = fixture.video();
    mlvCancelPreviewPrefetch( video );
    const uint64_t k = 6;
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QByteArray j2kPath = QFile::encodeName( dir.filePath( QStringLiteral( "frame.j2k" ) ) );
    FILE *file = std::fopen( j2kPath.constData(), "w+b" );
    ASSERT_TRUE( file != nullptr );
    const std::vector<uint8_t> lead( sizeof( mlv_vidf_hdr_t ) + 17, 0x5A );
    const std::vector<uint8_t> payload( 36, 0 );
    ASSERT_EQ( lead.size(), std::fwrite( lead.data(), 1, lead.size(), file ) );
    ASSERT_EQ( payload.size(), std::fwrite( payload.data(), 1, payload.size(), file ) );
    ASSERT_EQ( 0, std::fflush( file ) );

    frame_index_t *entry = &video->video_index[k];
    const int chunk = (int)entry->chunk_num;
    FILE *const savedFile = video->file[chunk];
    const frame_index_t savedEntry = *entry;
    const uint32_t savedClass = video->MLVI.videoClass;
    const mlv_vidf_hdr_t savedVidf = video->VIDF;
    video->file[chunk] = file;
    entry->block_offset = 0;
    entry->frame_offset = lead.size();
    entry->frame_size = (uint32_t)payload.size();
    video->MLVI.videoClass = ( savedClass & ~(uint32_t)MLV_VIDEO_CLASS_FLAG_LJ92 ) | MLV_VIDEO_CLASS_FLAG_JPEG2K;
    std::vector<uint16_t> raw( (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes );
    mlvResetRawUint16DecodeCountsForTesting( 1 );
    const int first = getMlvRawFrameUint16Uncached( video, k, raw.data() );
    const int badAfterFirst = mlvFrameIsKnownBad( video, k );
    const int second = getMlvRawFrameUint16Uncached( video, k, raw.data() );
    const uint32_t decodes = mlvRawUint16DecodeCountForTesting( k );
    mlvResetRawUint16DecodeCountsForTesting( 0 );
    video->MLVI.videoClass = savedClass;
    *entry = savedEntry;
    video->file[chunk] = savedFile;
    video->VIDF = savedVidf;
    std::fclose( file );
    std::fprintf( stderr, "R2 A5 first=%d bad=%d second=%d decodes=%u resolve=%lld count=%lld\n", first, badAfterFirst,
                  second, (unsigned)decodes, (long long)mlvResolveDisplayFrame( video, k ),
                  (long long)mlvBadFrameCount( video ) );
    ASSERT_EQ( 1, first );
    ASSERT_EQ( 1, badAfterFirst );
    ASSERT_EQ( 1, second );
    ASSERT_EQ( (uint32_t)1, decodes );
    ASSERT_EQ( (int64_t)( k - 1 ), mlvResolveDisplayFrame( video, k ) );
    ASSERT_EQ( (int64_t)1, mlvBadFrameCount( video ) );
}

// r5 (luna adversary r5b-6a020734 A1): a VIDF whose type tag alone is damaged ("XIDF": four capitals, so the walk's
// unknown-but-well-formed skip accepted it) keeps its blockSize and payload. It is a lost frame, not a newer writer's
// block: every later good frame keeps its index. Swept over every position k = 0..15 of the 16-frame clip, each clip
// checked against the clean copy's per-index hashes (the exact oracle): every k keeps 16 frames with only k bad.
// RED on the r5 RED commit: for every k < 15 the skip shifted frames k+1.. down by one (15 frames).
// r6 (luna adversary r5b-83f90f4f A1): the last frame (k = 15) has no later VIDF to place it; r5 opened that clip at
// 15 frames with 0 bad (the row asserted it), a silently shortened timeline. It now opens at 16 frames with 15 bad.
TEST(CorruptFramePlayback, R5_A1_RetaggedVidfIsALostFrameAtEveryPosition)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    ASSERT_EQ( (size_t)16, ws.vidfs().size() );
    int failed = 0;
    for( uint64_t k = 0; k < 16; ++k )
    {
        const std::string stem = "XIDF_" + std::to_string( k );
        const std::string path = ws.buildCustom( stem.c_str(),
            [k]( std::vector<uint8_t> *b, const std::vector<corrupt_clip::VidfLoc> &v )
            {
                std::memcpy( b->data() + v[k].block, "XIDF", 4 );
            } );
        ASSERT_TRUE( !path.empty() );
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        mlvObject_t *video = fixture.video();
        const uint64_t expectFrames = 16;
        const uint64_t gotFrames = getMlvFrames( video );
        bool ok = gotFrames == expectFrames && video->index_damage_regions >= 1;
        if( ok ) ok = mlvBadFrameCount( video ) == 1 && mlvFrameIsKnownBad( video, k ) == 1
                      && video->video_index[k].frame_number == ws.vidfs()[k].frameNumber
                      && video->video_index[k].frame_size == 0;
        for( uint64_t i = 0; ok && i < expectFrames; ++i )
        {
            if( i == k ) continue;
            uint64_t hash = 0;
            ok = mlvFrameIsKnownBad( video, i ) == 0 && corrupt_clip::decodedHash( video, i, &hash ) == 0
                 && hash == ws.cleanHashes()[i] && video->video_index[i].frame_number == ws.vidfs()[i].frameNumber;
        }
        std::fprintf( stderr, "R5 A1 XIDF k=%llu frames=%llu expected=%llu regions=%u placeholders=%u bad=%lld ok=%d\n",
                      (unsigned long long)k, (unsigned long long)gotFrames, (unsigned long long)expectFrames,
                      (unsigned)video->index_damage_regions, (unsigned)video->index_placeholder_frames,
                      (long long)mlvBadFrameCount( video ), ok ? 1 : 0 );
        failed += ok ? 0 : 1;
    }
    ASSERT_EQ( 0, failed );
}

// r6 (luna adversary r5b-83f90f4f A1, and its siblings at the end of the walk and the MAPP load): a clip whose LAST
// frames are retagged VIDFs (no later VIDF follows them) opens at its full length. Tails of 1, 2 and 3 retagged frames
// each place one BAD placeholder per lost frame at its own frame number; the last placeholder keeps the retagged
// block's own timestamp; every earlier frame keeps the clean copy's hash at its index; the timeline stays in time
// order. Then the 1-frame tail through the MAPP path: the walk saves a MAPP holding the placeholder, and a reopen
// refuses that MAPP and walks again (same 16 frames, frame 15 BAD), so no sidecar can keep a shortened index.
// RED on the r6 RED commit: each tail opened short (16 - tail frames) with 0 bad.
TEST(CorruptFramePlayback, R6_A1_TerminalRetaggedVidfsKeepTheFullTimeline)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    ASSERT_EQ( (size_t)16, ws.vidfs().size() );
    int failed = 0;
    for( uint64_t tail = 1; tail <= 3; ++tail )
    {
        const std::string stem = "XIDF_tail" + std::to_string( tail );
        const std::string path = ws.buildCustom( stem.c_str(),
            [tail]( std::vector<uint8_t> *b, const std::vector<corrupt_clip::VidfLoc> &v )
            {
                for( uint64_t j = v.size() - tail; j < v.size(); ++j ) std::memcpy( b->data() + v[j].block, "XIDF", 4 );
            } );
        ASSERT_TRUE( !path.empty() );
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        mlvObject_t *video = fixture.video();
        const uint64_t gotFrames = getMlvFrames( video );
        bool ok = gotFrames == 16 && video->index_damage_regions >= (uint32_t)tail
                  && video->index_placeholder_frames == (uint32_t)tail
                  && mlvBadFrameCount( video ) == (int64_t)tail
                  && video->video_index[15].frame_time == ws.vidfs()[15].timestamp;
        for( uint64_t i = 0; ok && i < 16; ++i )
        {
            ok = video->video_index[i].frame_number == ws.vidfs()[i].frameNumber
                 && ( i == 0 || video->video_index[i].frame_time > video->video_index[i - 1].frame_time );
            if( !ok ) break;
            if( i >= 16 - tail )
            {
                ok = mlvFrameIsKnownBad( video, i ) == 1 && video->video_index[i].frame_size == 0;
                continue;
            }
            uint64_t hash = 0;
            ok = mlvFrameIsKnownBad( video, i ) == 0 && corrupt_clip::decodedHash( video, i, &hash ) == 0
                 && hash == ws.cleanHashes()[i];
        }
        std::fprintf( stderr, "R6 A1 XIDF tail=%llu frames=%llu regions=%u placeholders=%u bad=%lld ok=%d\n",
                      (unsigned long long)tail, (unsigned long long)gotFrames, (unsigned)video->index_damage_regions,
                      (unsigned)video->index_placeholder_frames, (long long)mlvBadFrameCount( video ), ok ? 1 : 0 );
        failed += ok ? 0 : 1;
    }
    ASSERT_EQ( 0, failed );

    const std::string clip = ws.buildCustom( "XIDF_tail1_mapp",
        []( std::vector<uint8_t> *b, const std::vector<corrupt_clip::VidfLoc> &v )
        {
            std::memcpy( b->data() + v.back().block, "XIDF", 4 );
        } );
    ASSERT_TRUE( !clip.empty() );
    char error[256] = { 0 };
    int code = MLV_ERR_NONE;
    mlvObject_t *writer = initMlvObjectWithClip( const_cast<char *>( clip.c_str() ), MLV_OPEN_MAPP, &code, error );
    ASSERT_EQ( MLV_ERR_NONE, code );
    const uint64_t walkedFrames = getMlvFrames( writer );
    freeMlvObject( writer );
    std::vector<uint8_t> mapp;
    const bool mappWritten = corrupt_clip::readFile( Workspace::mappPath( clip ), &mapp );
    MlvPipelineFixture reopened;
    ASSERT_TRUE( openDamaged( &reopened, clip ) );
    std::fprintf( stderr, "R6 A1 MAPP walked=%llu mapp_written=%d reopened=%llu regions=%u bad15=%d\n",
                  (unsigned long long)walkedFrames, mappWritten ? 1 : 0,
                  (unsigned long long)getMlvFrames( reopened.video() ), (unsigned)reopened.video()->index_damage_regions,
                  getMlvFrames( reopened.video() ) == 16 ? mlvFrameIsKnownBad( reopened.video(), 15 ) : -1 );
    ASSERT_EQ( (uint64_t)16, walkedFrames );
    ASSERT_TRUE( mappWritten );
    ASSERT_TRUE( reopened.video()->index_damage_regions >= 1 );   // the placeholder MAPP was refused: walked again
    ASSERT_EQ( (uint64_t)16, getMlvFrames( reopened.video() ) );
    ASSERT_EQ( 1, mlvFrameIsKnownBad( reopened.video(), 15 ) );
    ASSERT_EQ( (int64_t)1, mlvBadFrameCount( reopened.video() ) );
}

// r6 (luna adversary r6b-92aa2682 A1): a well-formed block of an unknown type ("ABCD") whose header merely continues
// the numbering (frame 16 at the last frame's time plus one period) is a newer writer's block, not a lost frame: it
// carries no frame. Appended after the last VIDF with (a) no payload (blockSize = the VIDF header) and (b) a 64-byte
// payload with no LJ92 start-of-image marker (this clip is LJ92: every real frame starts FF D8), each clip opens at
// exactly its 16 good frames, 0 bad, 0 damaged regions, every frame at the clean hash. The retagged VIDFs of R5_A1 and
// R6_A1 (real frames, FF D8 first) are still lost frames. RED on the r6b RED commit: each clip opened at 17 frames
// with a phantom BAD frame 16.
TEST(CorruptFramePlayback, R6_A1b_UnknownBlockWithAVidfShapedHeaderIsNotAFrame)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    ASSERT_EQ( (size_t)16, ws.vidfs().size() );
    const uint32_t payloads[] = { 0, 64 };
    int failed = 0;
    for( uint32_t payload : payloads )
    {
        const std::string stem = "ABCD_tail_" + std::to_string( payload );
        const std::string path = ws.buildCustom( stem.c_str(),
            [payload]( std::vector<uint8_t> *b, const std::vector<corrupt_clip::VidfLoc> &v )
            {
                const corrupt_clip::VidfLoc &last = v.back();
                const corrupt_clip::VidfLoc &before = v[v.size() - 2];
                mlv_vidf_hdr_t hdr;
                std::memset( &hdr, 0, sizeof( hdr ) );
                std::memcpy( hdr.blockType, "ABCD", 4 );
                hdr.blockSize = (uint32_t)sizeof( mlv_vidf_hdr_t ) + payload;
                hdr.timestamp = last.timestamp + ( last.timestamp - before.timestamp );
                hdr.frameNumber = last.frameNumber + 1;
                hdr.frameSpace = 0;
                // r7: append the header by memcpy into a resized buffer (CodeQL cpp/suspicious-add-sizeof flagged raw + sizeof).
                const size_t at = b->size();
                b->resize( at + sizeof( hdr ) );
                std::memcpy( b->data() + at, &hdr, sizeof( hdr ) );
                b->insert( b->end(), (size_t)payload, (uint8_t)0x00 );
            } );
        ASSERT_TRUE( !path.empty() );
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, path ) );
        mlvObject_t *video = fixture.video();
        const uint64_t gotFrames = getMlvFrames( video );
        bool ok = gotFrames == 16 && video->index_damage_regions == 0 && video->index_placeholder_frames == 0
                  && mlvBadFrameCount( video ) == 0;
        for( uint64_t i = 0; ok && i < 16; ++i )
        {
            uint64_t hash = 0;
            ok = corrupt_clip::decodedHash( video, i, &hash ) == 0 && hash == ws.cleanHashes()[i]
                 && video->video_index[i].frame_number == ws.vidfs()[i].frameNumber;
        }
        std::fprintf( stderr, "R6 A1b ABCD payload=%u frames=%llu regions=%u placeholders=%u bad=%lld ok=%d\n",
                      (unsigned)payload, (unsigned long long)gotFrames, (unsigned)video->index_damage_regions,
                      (unsigned)video->index_placeholder_frames, (long long)mlvBadFrameCount( video ), ok ? 1 : 0 );
        failed += ok ? 0 : 1;
    }
    ASSERT_EQ( 0, failed );
}

// r6 (luna adversary r6b-92aa2682 A2): the resync's window read coming back SHORT with no stream error (the file shrank
// during the open; test seam mode 3) is not "nothing valid after the damage": the open fails with MLV_ERR_IO and writes
// no MAPP, like the alloc and read-error modes of R2_A4. The same clip then opens with all 16 frames.
// RED on the r6b RED commit: the short read ended the resync, and the clip opened short (6 frames) with a MAPP saved.
TEST(CorruptFramePlayback, R6_A2_ResyncShortReadFailsTheOpenAndWritesNoMapp)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    struct Restore
    {
        ~Restore() { mlvSetResyncFailureForTesting( 0 ); }
    } restore;
    const std::string clip = ws.buildMany( Damage::C5_HeaderZeroed, { 6 }, "C5_a2_short" );
    ASSERT_TRUE( !clip.empty() );
    const std::string mapp = Workspace::mappPath( clip );
    std::remove( mapp.c_str() );
    char error[256] = { 0 };
    int code = MLV_ERR_NONE;
    mlvSetResyncFailureForTesting( 3 );
    mlvObject_t *failed = initMlvObjectWithClip( const_cast<char *>( clip.c_str() ), MLV_OPEN_MAPP, &code, error );
    mlvSetResyncFailureForTesting( 0 );
    const uint64_t failedFrames = code == MLV_ERR_NONE ? getMlvFrames( failed ) : 0;
    freeMlvObject( failed );
    FILE *written = std::fopen( mapp.c_str(), "rb" );
    const bool mappWritten = written != nullptr;
    if( written ) std::fclose( written );
    std::fprintf( stderr, "R6 A2 short read code=%d frames=%llu mapp_written=%d error=%s\n", code,
                  (unsigned long long)failedFrames, mappWritten ? 1 : 0, error );
    ASSERT_EQ( (int)MLV_ERR_IO, code );
    ASSERT_TRUE( !mappWritten );

    int cleanCode = MLV_ERR_NONE;
    mlvObject_t *opened = initMlvObjectWithClip( const_cast<char *>( clip.c_str() ), MLV_OPEN_MAPP, &cleanCode, error );
    const uint64_t frames = getMlvFrames( opened );
    freeMlvObject( opened );
    ASSERT_EQ( (int)MLV_ERR_NONE, cleanCode );
    ASSERT_EQ( (uint64_t)16, frames );
}

// r8 (sol adversary r7-9272f19b A1 and its siblings): a read failure in the walk's block validators (fread returns 0
// with ferror set, once; the file is unchanged) is an I/O failure, never damage: the open fails with MLV_ERR_IO and
// writes no MAPP, so an intact frame can never be indexed as a BAD placeholder and saved. Swept over EVERY validator
// read the walk makes (n = 1, 2, ... until the seam no longer fires) on three clips that reach every validator: the
// clean copy (mlv_block_is_sane at each block, frame 6's block among them: the finding's input), frame 6 retagged
// XIDF (the unknown-header, retag-header and retag-payload reads) and frame 6's header zeroed (the resync's candidate
// and successor reads). The oracle per point: the seam fired => MLV_ERR_IO and no MAPP. Then each clip opens clean.
// RED on the r8 RED commit: each failed read was damage (the clean clip's frame 6 opened as a BAD placeholder, MAPP saved).
TEST(CorruptFramePlayback, R8_A1_EveryWalkValidatorReadFailureFailsTheOpenAndWritesNoMapp)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    ASSERT_EQ( (size_t)16, ws.vidfs().size() );
    struct Restore
    {
        ~Restore() { mlvSetWalkReadFailureForTesting( 0 ); }
    } restore;
    struct Clip { std::string path; const char *name; };
    std::vector<Clip> clips;
    clips.push_back( { ws.buildCustom( "R8A1_clean", []( std::vector<uint8_t> *, const std::vector<corrupt_clip::VidfLoc> & ) {} ),
                       "clean" } );
    clips.push_back( { ws.buildCustom( "R8A1_xidf6",
                                       []( std::vector<uint8_t> *b, const std::vector<corrupt_clip::VidfLoc> &v )
                                       { std::memcpy( b->data() + v[6].block, "XIDF", 4 ); } ),
                       "xidf6" } );
    clips.push_back( { ws.buildMany( Damage::C5_HeaderZeroed, { 6 }, "R8A1_c5" ), "c5" } );
    int failed = 0;
    int points = 0;
    for( const Clip &clip : clips )
    {
        ASSERT_TRUE( !clip.path.empty() );
        const std::string mapp = Workspace::mappPath( clip.path );
        int clipPoints = 0;
        for( int64_t n = 1; n <= 4096; ++n )
        {
            std::remove( mapp.c_str() );
            char error[256] = { 0 };
            int code = MLV_ERR_NONE;
            mlvSetWalkReadFailureForTesting( n );
            mlvObject_t *opened = initMlvObjectWithClip( const_cast<char *>( clip.path.c_str() ), MLV_OPEN_MAPP, &code, error );
            const bool fired = mlvWalkReadFailurePendingForTesting() == 0;
            mlvSetWalkReadFailureForTesting( 0 );
            const uint64_t frames = code == MLV_ERR_NONE ? getMlvFrames( opened ) : 0;
            const int64_t bad = code == MLV_ERR_NONE ? mlvBadFrameCount( opened ) : -1;
            freeMlvObject( opened );
            if( !fired ) break;
            ++clipPoints;
            FILE *written = std::fopen( mapp.c_str(), "rb" );
            const bool mappWritten = written != nullptr;
            if( written ) std::fclose( written );
            const bool ok = code == MLV_ERR_IO && !mappWritten;
            if( !ok )
            {
                ++failed;
                std::fprintf( stderr, "R8 A1 clip=%s n=%lld code=%d frames=%llu bad=%lld mapp_written=%d FAIL\n", clip.name,
                              (long long)n, code, (unsigned long long)frames, (long long)bad, mappWritten ? 1 : 0 );
            }
        }
        points += clipPoints;
        std::remove( mapp.c_str() );
        char error[256] = { 0 };
        int cleanCode = MLV_ERR_NONE;
        mlvObject_t *opened = initMlvObjectWithClip( const_cast<char *>( clip.path.c_str() ), MLV_OPEN_MAPP, &cleanCode, error );
        const uint64_t frames = cleanCode == MLV_ERR_NONE ? getMlvFrames( opened ) : 0;
        freeMlvObject( opened );
        std::fprintf( stderr, "R8 A1 clip=%s points=%d clean_code=%d frames=%llu\n", clip.name, clipPoints, cleanCode,
                      (unsigned long long)frames );
        ASSERT_TRUE( clipPoints >= 16 );
        ASSERT_EQ( (int)MLV_ERR_NONE, cleanCode );
        ASSERT_EQ( (uint64_t)16, frames );
    }
    std::fprintf( stderr, "R8 A1 sweep points=%d failed=%d\n", points, failed );
    ASSERT_EQ( 0, failed );
}

// r8 (sol adversary r7-9272f19b A2): a JPEG2K frame whose payload (and frame_size) is 35 bytes, one short of the layout
// header, fails the length check before any read. That is the frame's data, not a resource: one request marks it BAD, a
// second does not decode it, and it resolves to the previous frame (the R2_A5 setup, payload 35 instead of 36). Also
// swept over every short length 1..35. RED on the r8 RED commit: feof was false, so each was RESOURCE (health back to
// UNKNOWN, every request decoded again, never resolved).
TEST(CorruptFramePlayback, R8_A2_Jpeg2kFrameShorterThanItsLayoutHeaderIsBad)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    int failed = 0;
    for( uint32_t length = 1; length <= 35; ++length )
    {
        MlvPipelineFixture fixture;
        ASSERT_TRUE( openDamaged( &fixture, ws.cleanPath() ) );
        mlvObject_t *video = fixture.video();
        mlvCancelPreviewPrefetch( video );
        const uint64_t k = 6;
        QTemporaryDir dir;
        ASSERT_TRUE( dir.isValid() );
        const QByteArray j2kPath = QFile::encodeName( dir.filePath( QStringLiteral( "frame.j2k" ) ) );
        FILE *file = std::fopen( j2kPath.constData(), "w+b" );
        ASSERT_TRUE( file != nullptr );
        const std::vector<uint8_t> lead( sizeof( mlv_vidf_hdr_t ) + 17, 0x5A );
        const std::vector<uint8_t> payload( length, 0 );
        ASSERT_EQ( lead.size(), std::fwrite( lead.data(), 1, lead.size(), file ) );
        ASSERT_EQ( payload.size(), std::fwrite( payload.data(), 1, payload.size(), file ) );
        ASSERT_EQ( 0, std::fflush( file ) );

        frame_index_t *entry = &video->video_index[k];
        const int chunk = (int)entry->chunk_num;
        FILE *const savedFile = video->file[chunk];
        const frame_index_t savedEntry = *entry;
        const uint32_t savedClass = video->MLVI.videoClass;
        const mlv_vidf_hdr_t savedVidf = video->VIDF;
        video->file[chunk] = file;
        entry->block_offset = 0;
        entry->frame_offset = lead.size();
        entry->frame_size = (uint32_t)payload.size();
        video->MLVI.videoClass = ( savedClass & ~(uint32_t)MLV_VIDEO_CLASS_FLAG_LJ92 ) | MLV_VIDEO_CLASS_FLAG_JPEG2K;
        std::vector<uint16_t> raw( (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes );
        mlvResetRawUint16DecodeCountsForTesting( 1 );
        const int first = getMlvRawFrameUint16Uncached( video, k, raw.data() );
        const int badAfterFirst = mlvFrameIsKnownBad( video, k );
        const int second = getMlvRawFrameUint16Uncached( video, k, raw.data() );
        const uint32_t decodes = mlvRawUint16DecodeCountForTesting( k );
        mlvResetRawUint16DecodeCountsForTesting( 0 );
        video->MLVI.videoClass = savedClass;
        *entry = savedEntry;
        video->file[chunk] = savedFile;
        video->VIDF = savedVidf;
        std::fclose( file );
        const int64_t resolved = mlvResolveDisplayFrame( video, k );
        const int64_t count = mlvBadFrameCount( video );
        const bool ok = first == 1 && badAfterFirst == 1 && second == 1 && decodes == 1 && resolved == (int64_t)( k - 1 )
                        && count == 1;
        if( !ok || length == 35 )
            std::fprintf( stderr, "R8 A2 length=%u first=%d bad=%d second=%d decodes=%u resolve=%lld count=%lld ok=%d\n",
                          (unsigned)length, first, badAfterFirst, second, (unsigned)decodes, (long long)resolved,
                          (long long)count, ok ? 1 : 0 );
        failed += ok ? 0 : 1;
    }
    ASSERT_EQ( 0, failed );
}

// r8 (sol adversary r7-9272f19b A3 and its siblings): a recording's VIDFs need not be in frame order on disk. With frames
// p and p+1 swapped physically (p = 0..13) and frame r retagged XIDF, the walk's LAST VIDF (frame p) is not the highest
// one indexed (p+1), and placement measured from it "filled" frame p+1 too: 17 entries, 2 BAD. Swept over every p with
// r = 15 (the finding's input at p = 13: terminal recovery) and r = p + 2 (the next VIDF's gap fill), the exact oracle
// per clip: 16 entries, only frame r BAD (a placeholder), every other index at the clean copy's frame number and hash.
// RED on the r8 RED commit: every r = p + 2 clip, and p = 13 with r = 15, opened at 17 entries with 2 BAD.
// r8b (the sibling sites): r = p - 1 too, where the gap after the lost frame is measured from frame p - 2 across the
// swapped pair (p >= 2), or, at p = 1, the leading fill before the first VIDF (frame 2) also "fills" frame 1.
TEST(CorruptFramePlayback, R8_A3_OutOfOrderFramesGetPlaceholdersOnlyForLostFrames)
{
    Workspace ws;
    ASSERT_TRUE( ws.ready() );
    ASSERT_EQ( (size_t)16, ws.vidfs().size() );
    int failed = 0;
    int points = 0;
    for( uint64_t p = 0; p + 1 < 15; ++p )
    {
        std::vector<uint64_t> retags = { 15 };
        if( p + 2 < 15 ) retags.push_back( p + 2 );
        if( p >= 1 ) retags.push_back( p - 1 );   // r8b: the lost frame BEFORE the swapped pair (p = 1: the leading fill)
        for( uint64_t r : retags )
        {
            const std::string stem = "R8A3_p" + std::to_string( p ) + "_r" + std::to_string( r );
            const std::string path = ws.buildCustom( stem.c_str(),
                [p, r]( std::vector<uint8_t> *b, const std::vector<corrupt_clip::VidfLoc> &v )
                {
                    std::memcpy( b->data() + v[r].block, "XIDF", 4 );
                    const uint64_t a = v[p].block, aEnd = a + v[p].blockSize;
                    const uint64_t c = v[p + 1].block, cEnd = c + v[p + 1].blockSize;
                    std::vector<uint8_t> out( b->begin(), b->begin() + (ptrdiff_t)a );
                    out.insert( out.end(), b->begin() + (ptrdiff_t)c, b->begin() + (ptrdiff_t)cEnd );
                    out.insert( out.end(), b->begin() + (ptrdiff_t)aEnd, b->begin() + (ptrdiff_t)c );
                    out.insert( out.end(), b->begin() + (ptrdiff_t)a, b->begin() + (ptrdiff_t)aEnd );
                    out.insert( out.end(), b->begin() + (ptrdiff_t)cEnd, b->end() );
                    *b = out;
                } );
            ASSERT_TRUE( !path.empty() );
            ++points;
            MlvPipelineFixture fixture;
            ASSERT_TRUE( openDamaged( &fixture, path ) );
            mlvObject_t *video = fixture.video();
            const uint64_t gotFrames = getMlvFrames( video );
            bool ok = gotFrames == 16 && mlvBadFrameCount( video ) == 1 && video->index_placeholder_frames == 1;
            for( uint64_t i = 0; ok && i < 16; ++i )
            {
                ok = video->video_index[i].frame_number == ws.vidfs()[i].frameNumber;
                if( !ok ) break;
                if( i == r )
                {
                    ok = mlvFrameIsKnownBad( video, i ) == 1 && video->video_index[i].frame_size == 0;
                    continue;
                }
                uint64_t hash = 0;
                ok = mlvFrameIsKnownBad( video, i ) == 0 && corrupt_clip::decodedHash( video, i, &hash ) == 0
                     && hash == ws.cleanHashes()[i];
            }
            if( !ok )
                std::fprintf( stderr, "R8 A3 p=%llu r=%llu frames=%llu placeholders=%u bad=%lld FAIL\n",
                              (unsigned long long)p, (unsigned long long)r, (unsigned long long)gotFrames,
                              (unsigned)video->index_placeholder_frames, (long long)mlvBadFrameCount( video ) );
            failed += ok ? 0 : 1;
        }
    }
    std::fprintf( stderr, "R8 A3 sweep points=%d failed=%d\n", points, failed );
    ASSERT_EQ( 0, failed );
}
