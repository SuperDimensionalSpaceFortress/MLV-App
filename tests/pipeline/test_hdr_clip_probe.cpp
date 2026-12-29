// GUI-HDR-PROBE-RENDER-STATUS-1: the HDR question of the pipe export (platform/qt/HdrClipProbe.h) on real clips. A yes adds
// tblend=all_mode=average to the whole file (TIFF averaging replaces it), so a black frame that is no picture (a failed render,
// an unreadable frame) must not decide it. A clip whose sampled pair is readable and renders keeps the answer that the export always
// gave, with two renders ("the old rule" below; R32 compares the two over many clips). Every row opens its own clip and fixture,
// because processed pictures are cached.
#include "../common/minitest.h"
#include "../../platform/qt/HdrClipProbe.h"
#include "corrupt_clip_fixture.h"
#include "mlv_pipeline_fixture.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QString>
#include <QTemporaryDir>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <vector>

namespace
{

const int kWidth = 48;
const int kHeight = 40;
const int kPackedBytes = kWidth * kHeight * 14 / 8;

/* 14-bit raw levels (black 512, white 15000). */
const int kDark = 1100;
const int kNormal = 4000;
const int kLight = 9000;

/* A flat 14-bit frame: MLV packs the pixels most significant bit first into little-endian 16-bit words. */
QByteArray flatPayload( int level )
{
    QByteArray payload;
    payload.reserve( kPackedBytes );
    uint32_t bits = 0;
    int held = 0;
    for( int pixel = 0; pixel < kWidth * kHeight; ++pixel )
    {
        bits = ( bits << 14 ) | static_cast<uint32_t>( level & 0x3FFF );
        held += 14;
        while( held >= 16 )
        {
            const uint32_t word = ( bits >> ( held - 16 ) ) & 0xFFFFu;
            payload.append( static_cast<char>( word & 0xFF ) );
            payload.append( static_cast<char>( word >> 8 ) );
            held -= 16;
        }
    }
    return payload;
}

/* One flat frame per level. A frame in withoutPayload has a VIDF and no picture: the open marks it known bad. `numbers`
 * holds the recorded frame numbers (empty: 0, 1, 2 and so on). The model is writePlainClip in test_batch_runner_cli.cpp. */
bool writeFlatClip( const QString &path, const std::vector<int> &levels, const std::set<int> &withoutPayload,
                    const std::vector<int> &numbers )
{
    mlv_file_hdr_t mlvi;
    std::memset( &mlvi, 0, sizeof mlvi );
    std::memcpy( mlvi.fileMagic, "MLVI", 4 );
    mlvi.blockSize = static_cast<uint32_t>( sizeof mlvi );
    std::memcpy( mlvi.versionString, "v2.0", 4 );
    mlvi.fileCount = 1;
    mlvi.videoClass = MLV_VIDEO_CLASS_RAW;
    mlvi.videoFrameCount = static_cast<uint32_t>( levels.size() );
    mlvi.sourceFpsNom = 25000;
    mlvi.sourceFpsDenom = 1000;

    mlv_rawi_hdr_t rawi;
    std::memset( &rawi, 0, sizeof rawi );
    std::memcpy( rawi.blockType, "RAWI", 4 );
    rawi.blockSize = static_cast<uint32_t>( sizeof rawi );
    rawi.timestamp = 1000;
    rawi.xRes = kWidth;
    rawi.yRes = kHeight;
    rawi.raw_info.api_version = 1;
    rawi.raw_info.width = kWidth;
    rawi.raw_info.height = kHeight;
    rawi.raw_info.pitch = kWidth * 14 / 8;
    rawi.raw_info.frame_size = kPackedBytes;
    rawi.raw_info.bits_per_pixel = 14;
    rawi.raw_info.black_level = 512;
    rawi.raw_info.white_level = 15000;
    rawi.raw_info.active_area.y2 = kHeight;
    rawi.raw_info.active_area.x2 = kWidth;
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;

    /* a known camera: without its colour matrix a render does not follow the raw level */
    mlv_idnt_hdr_t idnt;
    std::memset( &idnt, 0, sizeof idnt );
    std::memcpy( idnt.blockType, "IDNT", 4 );
    idnt.blockSize = static_cast<uint32_t>( sizeof idnt );
    idnt.timestamp = 1100;
    std::memcpy( idnt.cameraName, "Canon EOS 5D Mark III", 21 );
    idnt.cameraModel = 0x80000285;

    std::map<int, QByteArray> payloads; /* one per level: a long clip has few levels */
    QByteArray bytes;
    bytes.append( reinterpret_cast<const char *>( &mlvi ), sizeof mlvi );
    bytes.append( reinterpret_cast<const char *>( &rawi ), sizeof rawi );
    bytes.append( reinterpret_cast<const char *>( &idnt ), sizeof idnt );
    for( int frame = 0; frame < static_cast<int>( levels.size() ); ++frame )
    {
        const int level = levels[static_cast<size_t>( frame )];
        if( !payloads.count( level ) ) payloads[level] = flatPayload( level );
        const QByteArray payload = withoutPayload.count( frame ) ? QByteArray() : payloads[level];
        const uint32_t number = static_cast<uint32_t>( numbers.empty() ? frame : numbers.at( static_cast<size_t>( frame ) ) );
        mlv_vidf_hdr_t vidf;
        std::memset( &vidf, 0, sizeof vidf );
        std::memcpy( vidf.blockType, "VIDF", 4 );
        vidf.blockSize = static_cast<uint32_t>( sizeof vidf + payload.size() );
        vidf.timestamp = 2000u + static_cast<uint32_t>( frame ) * 1000u; /* the open sorts by time: a copied number keeps its place */
        vidf.frameNumber = number;
        bytes.append( reinterpret_cast<const char *>( &vidf ), sizeof vidf );
        bytes.append( payload );
    }
    QFile f( path );
    return f.open( QIODevice::WriteOnly ) && f.write( bytes ) == bytes.size();
}

/* The raw read seam, off again on every way out. */
struct FailureSeamScope
{
    ~FailureSeamScope() { mlvCacheSetRawAcquisitionFailureForTesting( 0 ); }
};

/* Stands in for the render thread's lock. Fails the renders whose 1-based lock number `fails` names, and keeps the status
 * each render left (read on the rendering thread, before the unlock returns) and the frame it rendered (-1: no picture). */
class CountingLock
{
public:
    explicit CountingLock( mlvObject_t *video, std::function<bool( int )> fails = nullptr )
        : m_video( video ), m_fails( std::move( fails ) ) {}
    void lock()
    {
        ++locks;
        if( held ) nested = true;
        held = true;
        if( m_fails && m_fails( locks ) ) mlvCacheSetRawAcquisitionFailureForTesting( 1 );
    }
    void unlock()
    {
        failed.push_back( mlvLastFrameRenderFailed() );
        rendered.push_back(m_video->current_processed_frame_active ? static_cast<int>( m_video->current_processed_frame ) : -1 );
        mlvCacheSetRawAcquisitionFailureForTesting( 0 );
        held = false;
    }
    int locks = 0;
    bool held = false;
    bool nested = false;
    std::vector<int> failed;
    std::vector<int> rendered;

private:
    mlvObject_t *m_video;
    std::function<bool( int )> m_fails;
    FailureSeamScope m_seam;
};

std::vector<int> steady( int frames, int level = kNormal ) { return std::vector<int>( static_cast<size_t>( frames ), level ); }

std::vector<int> alternating( int frames, int even, int odd )
{
    std::vector<int> levels;
    for( int i = 0; i < frames; ++i ) levels.push_back( i % 2 ? odd : even );
    return levels;
}

double averageOf( const std::vector<uint16_t> &picture )
{
    double sum = 0;
    for( uint16_t v : picture ) sum += v;
    return picture.empty() ? 0.0 : sum / static_cast<double>( picture.size() );
}

const int kDefaultProfile = -1; /* what initProcessingObject() sets */

class FlatClip
{
public:
    FlatClip( const std::vector<int> &levels, const std::set<int> &withoutPayload = {}, int profile = kDefaultProfile,
              const std::vector<int> &numbers = {} )
    {
        ASSERT_TRUE( m_dir.isValid() );
        const QString path = QDir( m_dir.path() ).filePath( QStringLiteral( "probe.plainbin" ) );
        ASSERT_TRUE( writeFlatClip( path, levels, withoutPayload, numbers ) );
        QString error;
        ASSERT_TRUE( m_fixture.openClipFile( path, &error ) );
        ASSERT_EQ( static_cast<uint64_t>( levels.size() ), static_cast<uint64_t>( getMlvFrames( video() ) ) );
        ASSERT_EQ( kWidth, m_fixture.width() );
        ASSERT_EQ( kHeight, m_fixture.height() );
        for( int i = 0; i < static_cast<int>( levels.size() ); ++i )
            ASSERT_EQ( withoutPayload.count( i ) ? 1 : 0, mlvFrameIsKnownBad( video(), static_cast<uint64_t>( i ) ) );
        if( profile != kDefaultProfile ) processingSetImageProfile( m_fixture.processing(), profile );
    }
    mlvObject_t *video() { return m_fixture.video(); }
    /* The index places these frames past the end of the file, as after a cut copy, and the registry does not know it: only a
     * render finds each one unreadable. */
    void loseSilently( const std::set<int> &frames )
    {
        if( frames.empty() ) return;
        mlvCancelPreviewPrefetch( video() );
        for( int frame : frames )
        {
            video()->video_index[frame].block_offset = 1u << 30;
            video()->video_index[frame].frame_offset = ( 1u << 30 ) + 32u;
        }
        ASSERT_EQ( 0, mlvFrameHealthInit( video() ) );
        ASSERT_EQ( static_cast<int64_t>( 0 ), mlvBadFrameCount( video() ) );
    }
    double average( uint64_t frame ) { return averageOf( m_fixture.renderFrame16( frame, 1 ) ); }

private:
    QTemporaryDir m_dir; /* outlives the open clip */
    MlvPipelineFixture m_fixture;
};

struct Answer
{
    bool hdr;
    int locks;
    std::vector<int> failed;
    std::vector<int> rendered;
};

Answer probe( const char *row, mlvObject_t *video, std::function<bool( int )> fails = nullptr )
{
    CountingLock lock( video, std::move( fails ) );
    const bool hdr = hdr_clip_probe::clipIsHdr( video, lock, 1 );
    QByteArray statuses;
    for( int status : lock.failed ) statuses += status ? '1' : '0';
    if( row )
        std::printf( "[HDR-PROBE] %s hdr=%d locks=%d renderFailed=%s\n", row, hdr ? 1 : 0, lock.locks, statuses.constData() );
    std::fflush( stdout );
    ASSERT_FALSE( lock.held );
    ASSERT_FALSE( lock.nested );
    ASSERT_EQ( lock.locks, static_cast<int>( lock.failed.size() ) );
    return { hdr, lock.locks, lock.failed, lock.rendered };
}

/* The old rule, as MainWindow::startExportPipe had it: two sums, one ratio, and the frame number in a uint8_t. `sumOf` gives the
 * sum of one rendered frame. */
bool oldRule( uint64_t frames, const std::function<double( uint64_t )> &sumOf )
{
    if( frames < 2 ) return false;
    const uint8_t frameNum = static_cast<uint8_t>( frames / 2 - 1 );
    const double average1 = sumOf( frameNum );
    double average2 = sumOf( static_cast<uint64_t>( frameNum ) + 1u );
    if( average2 == 0 ) average2 = 1;
    const double quot = average1 / average2;
    return quot > 1.3 || quot < 0.7;
}

/* The averages of frames `first` and first + 1, from a clip object the probe never sees. */
double printedRatio( const char *row, const std::vector<int> &levels, uint64_t first, const std::set<int> &withoutPayload = {},
                     int profile = kDefaultProfile )
{
    FlatClip clip( levels, withoutPayload, profile );
    const double one = clip.average( first );
    const double two = clip.average( first + 1 );
    const double ratio = one / ( two == 0 ? 1.0 : two );
    std::printf( "[HDR-PROBE] %s frames %llu,%llu averages %.1f %.1f ratio %.3f\n", row, static_cast<unsigned long long>( first ),
                 static_cast<unsigned long long>( first + 1 ), one, two, ratio );
    return ratio;
}

bool clearlyHdr( double ratio ) { return ratio > 1.6 || ratio < 0.55; }
bool clearlyNormal( double ratio ) { return ratio > 0.95 && ratio < 1.05; }

const int kFrames = 16; /* the middle pair is 7 and 8 */

} // namespace

TEST(HdrClipProbe, Control_CleanNormalClipIsNotHdr)
{
    for( int profile : { kDefaultProfile, PROFILE_ALEXA_LOG } )
    {
        ASSERT_TRUE( clearlyNormal( printedRatio( "control normal", steady( kFrames ), 7, {}, profile ) ) );
        FlatClip clip( steady( kFrames ), {}, profile );
        const Answer a = probe( "control normal", clip.video() );
        ASSERT_FALSE( a.hdr );
        ASSERT_EQ( 2, a.locks );
    }
}

TEST(HdrClipProbe, Control_CleanAlternatingClipIsHdr)
{
    for( int profile : { kDefaultProfile, PROFILE_ALEXA_LOG } )
    {
        const std::vector<std::vector<int>> orders = { alternating( kFrames, kLight, kDark ), alternating( kFrames, kDark, kLight ) };
        for( const std::vector<int> &levels : orders )
        {
            ASSERT_TRUE( clearlyHdr( printedRatio( "control alternating", levels, 7, {}, profile ) ) );
            FlatClip clip( levels, {}, profile );
            const Answer a = probe( "control alternating", clip.video() );
            ASSERT_TRUE( a.hdr );
            ASSERT_EQ( 2, a.locks );
        }
    }
}

/* Fewer than two frames: there is no pair to compare. */
TEST(HdrClipProbe, Control_OneFrameIsNotHdrAndIsNotRendered)
{
    FlatClip clip( steady( 1 ) );
    const Answer a = probe( "control one frame", clip.video() );
    ASSERT_FALSE( a.hdr );
    ASSERT_EQ( 0, a.locks );
}

/* R1 (F2) */
TEST(HdrClipProbe, R1_OneUnreadableMiddleFrameDoesNotMakeANormalClipHdr)
{
    int wrong = 0;
    for( int bad : { 7, 8 } )
    {
        printedRatio( "R1", steady( kFrames ), 7, { bad } );
        FlatClip clip( steady( kFrames ), { bad } );
        if( probe( bad == 7 ? "R1 first bad" : "R1 second bad", clip.video() ).hdr ) ++wrong;
    }
    ASSERT_EQ( 0, wrong );
}

/* R2 (F2) */
TEST(HdrClipProbe, R2_TwoUnreadableMiddleFramesDoNotMakeANormalClipHdr)
{
    printedRatio( "R2", steady( kFrames ), 7, { 7, 8 } );
    FlatClip clip( steady( kFrames ), { 7, 8 } );
    ASSERT_FALSE( probe( "R2", clip.video() ).hdr );
}

/* R3 (F2): a log profile lifts black, so two unreadable frames look alike and an HDR clip was "not HDR". */
TEST(HdrClipProbe, R3_TwoUnreadableMiddleFramesDoNotHideAnHdrClipInALogProfile)
{
    printedRatio( "R3", alternating( kFrames, kLight, kDark ), 7, { 7, 8 }, PROFILE_ALEXA_LOG );
    FlatClip clip( alternating( kFrames, kLight, kDark ), { 7, 8 }, PROFILE_ALEXA_LOG );
    ASSERT_TRUE( probe( "R3", clip.video() ).hdr );
}

/* R4 (F1) */
TEST(HdrClipProbe, R4_OneFailedRenderDoesNotMakeANormalClipHdr)
{
    FlatClip clip( steady( kFrames ) );
    const Answer a = probe( "R4", clip.video(), []( int n ) { return n == 1; } );
    ASSERT_EQ( 1, a.failed.at( 0 ) );
    ASSERT_EQ( 0, mlvFrameIsKnownBad( clip.video(), 7 ) );
    for( size_t i = 1; i < a.failed.size(); ++i ) ASSERT_EQ( 0, a.failed[i] );
    ASSERT_FALSE( a.hdr );
}

/* R5 (F3): the old rule samples frames 3 and 4 of 520, not the middle pair 259 and 260, and this clip steps up once between them.
 * That sample is an older fault with its own card (HDR-PROBE-SAMPLE-WRAPS-AT-256-1); until then the answer stays the old one. */
TEST(HdrClipProbe, R5_ALongClipIsSampledWhereTheOldRuleSamplesIt)
{
    std::vector<int> levels = steady( 520, kDark );
    for( size_t i = 4; i < levels.size(); ++i ) levels[i] = kLight;
    ASSERT_TRUE( clearlyHdr( printedRatio( "R5 step", levels, 3 ) ) );
    ASSERT_TRUE( clearlyNormal( printedRatio( "R5 middle", levels, 259 ) ) );
    FlatClip clip( levels );
    const Answer a = probe( "R5", clip.video() );
    ASSERT_TRUE( a.hdr );
    ASSERT_EQ( 2, a.locks );
}

/* R6 (F2): the frame is not known bad until the probe's own render meets its damaged payload. */
TEST(HdrClipProbe, R6_AFrameFoundUnreadableByTheProbeDoesNotDecide)
{
    corrupt_clip::Workspace workspace;
    ASSERT_TRUE( workspace.ready() );
    ASSERT_EQ( static_cast<size_t>( kFrames ), workspace.vidfs().size() );
    QString error;
    {
        MlvPipelineFixture clean;
        ASSERT_TRUE( clean.openClipFile( QString::fromStdString( workspace.cleanPath() ), &error ) );
        ASSERT_FALSE( probe( "R6 clean copy", clean.video() ).hdr );
    }
    const std::string damaged = workspace.build( corrupt_clip::Damage::C1_SoiOverwritten, 7 );
    ASSERT_FALSE( damaged.empty() );
    MlvPipelineFixture fixture;
    ASSERT_TRUE( fixture.openClipFile( QString::fromStdString( damaged ), &error ) );
    /* the open's prefetch may have met frame 7 already: forget what it found */
    mlvCancelPreviewPrefetch( fixture.video() );
    ASSERT_EQ( 0, mlvFrameHealthInit( fixture.video() ) );
    ASSERT_EQ( 0, mlvFrameIsKnownBad( fixture.video(), 7 ) );
    const Answer a = probe( "R6", fixture.video() );
    ASSERT_EQ( 1, mlvFrameIsKnownBad( fixture.video(), 7 ) );
    for( int status : a.failed ) ASSERT_EQ( 0, status ); /* the render status alone does not see it */
    ASSERT_FALSE( a.hdr );
}

/* R7: an HDR clip with good pairs around its middle pair stays HDR when one picture of that pair is no use. */
TEST(HdrClipProbe, R7_OneUselessMiddleFrameDoesNotHideAnHdrClip)
{
    int wrong = 0;
    for( int bad : { 7, 8 } )
    {
        FlatClip clip( alternating( kFrames, kLight, kDark ), { bad } );
        if( !probe( "R7 unreadable", clip.video() ).hdr ) ++wrong;
    }
    for( int failing : { 1, 2 } )
    {
        FlatClip clip( alternating( kFrames, kLight, kDark ) );
        const Answer a = probe( "R7 failed render", clip.video(), [failing]( int n ) { return n == failing; } );
        ASSERT_EQ( 1, a.failed.at( static_cast<size_t>( failing - 1 ) ) );
        if( !a.hdr ) ++wrong;
    }
    ASSERT_EQ( 0, wrong );
}

/* R8: the bound on renders that fail. The probe runs on the GUI thread. */
TEST(HdrClipProbe, R8_WhenEveryRenderFailsTheAnswerIsNoAfterAFewRenders)
{
    FlatClip clip( steady( kFrames ) );
    const Answer a = probe( "R8", clip.video(), []( int ) { return true; } );
    for( int status : a.failed ) ASSERT_EQ( 1, status );
    ASSERT_FALSE( a.hdr );
    ASSERT_TRUE( a.locks <= 4 );
}

/* R10: the bound on pairs. */
TEST(HdrClipProbe, R10_ALongUnreadableMiddleEndsAfterThirtyTwoPairs)
{
    FlatClip clip( steady( 100 ) );
    std::set<int> lost;
    for( int i = 10; i <= 90; ++i ) lost.insert( i );
    clip.loseSilently( lost );
    const double picture = clip.average( 10 );
    std::printf( "[HDR-PROBE] R10 frame 10 averages %.1f, known bad after its render %d\n", picture,
                 mlvFrameIsKnownBad( clip.video(), 10 ) );
    ASSERT_EQ( 1, mlvFrameIsKnownBad( clip.video(), 10 ) );
    ASSERT_EQ( static_cast<int64_t>( 1 ), mlvBadFrameCount( clip.video() ) );
    const Answer a = probe( "R10", clip.video() );
    for( int status : a.failed ) ASSERT_EQ( 0, status );
    ASSERT_FALSE( a.hdr );
    ASSERT_EQ( 32, a.locks );
}

/* A raw level whose picture is 1.34 to 1.39 times as bright as kDark's: light / dark is above 1.3, dark / light above 0.7. */
static int slightlyBrighterThanDark()
{
    std::vector<int> ramp;
    for( int level = kDark; level <= kNormal; level += 20 ) ramp.push_back( level );
    FlatClip clip( ramp );
    const double base = clip.average( 0 );
    for( size_t i = 1; i < ramp.size(); ++i )
    {
        const double ratio = clip.average( i ) / base;
        if( ratio > 1.34 && ratio < 1.39 ) return ramp[i];
    }
    return 0;
}

/* R11 (guard): 1.3 and 0.7 are not mirror images, so the pair that replaces the middle one keeps its light and dark order.
 * Here light / dark is above 1.3 and dark / light is above 0.7: the answer depends on the order alone. */
TEST(HdrClipProbe, R11_TheReplacementPairKeepsTheOrderOfTheMiddlePair)
{
    const int brighter = slightlyBrighterThanDark();
    ASSERT_TRUE( brighter > kDark );
    const std::vector<int> lightFirst = alternating( kFrames, kDark, brighter ); /* the middle pair starts at an odd frame */
    const std::vector<int> darkFirst = alternating( kFrames, brighter, kDark );
    ASSERT_TRUE( printedRatio( "R11 light first", lightFirst, 7 ) > 1.33 );
    ASSERT_TRUE( printedRatio( "R11 dark first", darkFirst, 7 ) > 0.71 );
    const std::vector<std::set<int>> damages = { {}, { 8 } };
    for( const std::set<int> &bad : damages )
    {
        FlatClip light( lightFirst, bad );
        ASSERT_TRUE( probe( "R11 light first", light.video() ).hdr );
    }
    FlatClip dark( darkFirst );
    ASSERT_FALSE( probe( "R11 dark first", dark.video() ).hdr );
}

/* R12 (adversary cd513bbf A2): at most four renders are wasted: a failed one, or a good first one beside a bad second one. After
 * three, a pair with a good first and a failed second render would make it five, so no pair starts. */
TEST(HdrClipProbe, R12_AGoodFirstRenderBesideAFailedOneCountsAsWasted)
{
    FlatClip clip( steady( kFrames ) );
    const Answer a = probe( "R12", clip.video(), []( int n ) { return n <= 3 || n == 5; } );
    ASSERT_FALSE( a.hdr );
    ASSERT_TRUE( a.locks <= 4 );
}

/* R13 (adversary 76b3e24c A2): the recording lacks frame 8, so from there on a place in the clip has the other light and dark
 * order. The middle pair is 6 and 7, light first; 5 and 7 are unreadable. */
TEST(HdrClipProbe, R13_AMissingFrameDoesNotTurnTheOrderOfTheReplacementPair)
{
    const int brighter = slightlyBrighterThanDark();
    ASSERT_TRUE( brighter > kDark );
    std::vector<int> numbers;
    std::vector<int> levels;
    for( int number = 0; number < 16; ++number )
    {
        if( number == 8 ) continue;
        numbers.push_back( number );
        levels.push_back( number % 2 ? kDark : brighter );
    }
    FlatClip clip( levels, { 5, 7 }, kDefaultProfile, numbers );
    ASSERT_EQ( 9u, clip.video()->video_index[8].frame_number );
    ASSERT_TRUE( probe( "R13", clip.video() ).hdr );
}

/* R14 (adversary 76b3e24c A3): one change of the light beside an unreadable middle is not an HDR clip, in either direction and
 * on either side of the middle. */
TEST(HdrClipProbe, R14_OneChangeOfTheLightBesideAnUnreadableMiddleIsNotHdr)
{
    int wrong = 0;
    for( int profile : { kDefaultProfile, PROFILE_ALEXA_LOG } )
    {
        for( int change : { 6, 10 } )
        {
            for( bool darker : { true, false } )
            {
                std::vector<int> levels = steady( kFrames, darker ? kLight : kDark );
                for( size_t i = static_cast<size_t>( change ); i < levels.size(); ++i ) levels[i] = darker ? kDark : kLight;
                FlatClip clip( levels, { 7, 8 }, profile );
                if( probe( "R14", clip.video() ).hdr ) ++wrong;
            }
        }
    }
    ASSERT_EQ( 0, wrong );
}

/* R15 (adversary cd513bbf A1): the clip or a bound ends before a second pair confirms one change of the light. */
TEST(HdrClipProbe, R15_OneUnconfirmedReplacementPairIsNotHdr)
{
    const auto step = []( int frames, int change ) {
        std::vector<int> levels = steady( frames, kDark );
        for( size_t i = static_cast<size_t>( change ); i < levels.size(); ++i ) levels[i] = kLight;
        return levels;
    };
    int wrong = 0;
    {
        FlatClip clip( step( 5, 4 ), { 1 } );
        if( probe( "R15 end of the clip", clip.video() ).hdr ) ++wrong;
    }
    {
        FlatClip clip( step( kFrames, 6 ), { 7, 8 } );
        if( probe( "R15 bound on wasted renders", clip.video(), []( int n ) { return n >= 3 && n <= 6; } ).hdr ) ++wrong;
    }
    {
        FlatClip clip( step( 128, 32 ) );
        std::set<int> lost = { 63 };
        for( int away = 2; away <= 30; away += 2 )
        {
            lost.insert( 63 - away );
            lost.insert( 63 + away );
        }
        clip.loseSilently( lost );
        const Answer a = probe( "R15 bound on pairs", clip.video() );
        ASSERT_EQ( 33, a.locks ); /* 31 unreadable first frames and the pair 31, 32 */
        if( a.hdr ) ++wrong;
    }
    ASSERT_EQ( 0, wrong );
}

/* R16 (adversary cd513bbf A3): the folder lacks picture 8, but its frames are numbered by place, as in a DNG folder. The middle
 * pair is 6 and 7, light first; 6 is unreadable. The pair 8 and 9 is dark first and looks alike to the limits. */
TEST(HdrClipProbe, R16_AGapThatTheNumbersDoNotShowDoesNotHideAnHdrClip)
{
    const int brighter = slightlyBrighterThanDark();
    ASSERT_TRUE( brighter > kDark );
    std::vector<int> levels;
    for( int picture = 0; picture < 16; ++picture )
        if( picture != 8 ) levels.push_back( picture % 2 ? kDark : brighter );
    ASSERT_TRUE( printedRatio( "R16 before the gap", levels, 4 ) > 1.33 );
    ASSERT_TRUE( printedRatio( "R16 after the gap", levels, 8 ) > 0.71 );
    FlatClip clip( levels, { 6 } );
    ASSERT_TRUE( probe( "R16", clip.video() ).hdr );
}

/* R17: the recorded numbers are not asked about a readable sampled pair. The recording lacks the frame between the two middle
 * places: of 520 places they are not sampled, of 16 they are, and both pictures are dark there. The old rule says no then. */
TEST(HdrClipProbe, R17_AMissingNumberDoesNotChangeTheAnswerOfAReadablePair)
{
    for( const int frames : { 520, kFrames } )
    {
        std::vector<int> numbers;
        std::vector<int> levels;
        for( int place = 0; place < frames; ++place )
        {
            numbers.push_back( place < frames / 2 ? place : place + 1 );
            levels.push_back( numbers.back() % 2 ? kDark : kLight );
        }
        FlatClip clip( levels, {}, kDefaultProfile, numbers );
        ASSERT_EQ( static_cast<uint32_t>( frames / 2 + 1 ), clip.video()->video_index[frames / 2].frame_number );
        const Answer a = probe( frames == 520 ? "R17 alternating 520" : "R17 alternating 16", clip.video() );
        ASSERT_EQ( frames == 520, a.hdr );
        ASSERT_EQ( 2, a.locks );
        FlatClip normal( steady( frames ), {}, kDefaultProfile, numbers );
        const Answer b = probe( "R17 normal", normal.video() );
        ASSERT_FALSE( b.hdr );
        ASSERT_EQ( 2, b.locks );
    }
}

/* R18 (guard): the numbers allow no replacement pair. They never follow each other, or the only two that do (0 and 1) have the
 * other light and dark order than the sampled pair. A readable sampled pair answers; without it nothing can be asked. */
TEST(HdrClipProbe, R18_AClipWhoseNumbersNeverFollowEachOtherHasOnlyItsSampledPair)
{
    std::vector<int> apart;
    std::vector<int> onePairOfTheOtherOrder = { 0 };
    for( int place = 0; place < kFrames; ++place )
    {
        apart.push_back( place * 3 );
        if( place > 0 ) onePairOfTheOtherOrder.push_back( place * 2 - 1 );
    }
    for( const std::vector<int> &numbers : { apart, onePairOfTheOtherOrder } )
    {
        FlatClip hdr( alternating( kFrames, kLight, kDark ), {}, kDefaultProfile, numbers );
        ASSERT_EQ( static_cast<uint32_t>( numbers[8] ), hdr.video()->video_index[8].frame_number );
        const Answer yes = probe( "R18 alternating", hdr.video() );
        ASSERT_TRUE( yes.hdr );
        ASSERT_EQ( 2, yes.locks );
        FlatClip normal( steady( kFrames ), {}, kDefaultProfile, numbers );
        const Answer no = probe( "R18 normal", normal.video() );
        ASSERT_FALSE( no.hdr );
        ASSERT_EQ( 2, no.locks );
        FlatClip damaged( alternating( kFrames, kLight, kDark ), { 8 }, kDefaultProfile, numbers );
        const Answer none = probe( "R18 unreadable", damaged.video() );
        ASSERT_FALSE( none.hdr );
        ASSERT_EQ( 0, none.locks );
    }
}

/* R19 (adversary 283dc582 A1): the last two frames are copies of the first two, so both pairs around the unreadable middle are
 * the recorded pair 1, 2. One change of the light seen twice is still one change. */
TEST(HdrClipProbe, R19_ACopyOfARecordedPairDoesNotVoteAgain)
{
    FlatClip clip( { kLight, kDark, kNormal, kDark, kLight, kDark }, { 2 }, kDefaultProfile, { 1, 2, 3, 4, 1, 2 } );
    ASSERT_EQ( 1u, clip.video()->video_index[0].frame_number );
    ASSERT_EQ( 1u, clip.video()->video_index[4].frame_number );
    const Answer a = probe( "R19", clip.video() );
    ASSERT_FALSE( a.hdr );
    ASSERT_EQ( 2, a.locks );
}

/* `before` up to the frame `change`, `after` from there on: one change of the light in a normal clip. */
static std::vector<int> oneChange( int frames, int change, int before, int after )
{
    std::vector<int> levels = steady( frames, before );
    for( size_t i = static_cast<size_t>( change ); i < levels.size(); ++i ) levels[i] = after;
    return levels;
}

/* R20 (sol 9ae53a43 1): the light changes once, between the two middle pictures. Of 520 frames they are not sampled. Of 16 they
 * are, and this change is large enough (ratio about 2.7) to be HDR for the old rule. */
TEST(HdrClipProbe, R20_OneChangeOfTheLightAtTheMiddleHasTheAnswerOfTheOldRule)
{
    int wrong = 0;
    int locks = 0;
    for( const int frames : { 520, kFrames } )
    {
        for( const bool darker : { true, false } )
        {
            FlatClip clip( oneChange( frames, frames / 2, darker ? kLight : kDark, darker ? kDark : kLight ) );
            const Answer a = probe( darker ? "R20 light first" : "R20 dark first", clip.video() );
            if( a.hdr != ( frames == kFrames ) ) ++wrong;
            locks += a.locks;
        }
    }
    ASSERT_EQ( 0, wrong );
    ASSERT_EQ( 8, locks ); /* two for each clip */
}

/* R21 (sol 9ae53a43 2): the counter starts again inside the sampled pair, 3 then 0. */
TEST(HdrClipProbe, R21_ARestartOfTheCounterInsideTheSampledPairDoesNotHideAnHdrClip)
{
    const std::vector<int> numbers = { 1, 2, 3, 0, 1, 2 };
    {
        FlatClip clip( { 9000, 1100, 8000, 1300, 8800, 1200 }, {}, kDefaultProfile, numbers );
        ASSERT_EQ( 3u, clip.video()->video_index[2].frame_number );
        ASSERT_EQ( 0u, clip.video()->video_index[3].frame_number );
        const Answer a = probe( "R21 alternating", clip.video() );
        ASSERT_TRUE( a.hdr );
        ASSERT_EQ( 2, a.locks );
    }
    FlatClip normal( steady( 6 ), {}, kDefaultProfile, numbers );
    const Answer a = probe( "R21 normal", normal.video() );
    ASSERT_FALSE( a.hdr );
    ASSERT_EQ( 2, a.locks );
}

/* R22 (guard): the shortest clip that has a pair. */
TEST(HdrClipProbe, R22_AnAlternatingClipOfTwoFramesIsHdr)
{
    for( const std::vector<int> &levels : { alternating( 2, kLight, kDark ), alternating( 2, kDark, kLight ) } )
    {
        FlatClip clip( levels );
        const Answer a = probe( "R22", clip.video() );
        ASSERT_TRUE( a.hdr );
        ASSERT_EQ( 2, a.locks );
    }
}

/* R23: nothing beside the readable sampled pair 7, 8 is asked, whatever is wrong with it: a picture known bad or found unreadable,
 * a render that would fail, a gap in the numbers. An alternating clip and one change of the light inside the pair are HDR, each with
 * two renders. */
TEST(HdrClipProbe, R23_WhatLiesBesideAReadableSampledPairIsNotAsked)
{
    struct Case
    {
        const char *name;
        std::set<int> knownBad;
        std::set<int> lost;
        int gapBefore; /* the place behind a missing number; kFrames: none */
    };
    const std::vector<Case> cases = {
        { "R23 before known bad", { 6 }, {}, kFrames },       { "R23 after known bad", { 9 }, {}, kFrames },
        { "R23 both known bad", { 6, 9 }, {}, kFrames },      { "R23 before found unreadable", {}, { 6 }, kFrames },
        { "R23 after found unreadable", {}, { 9 }, kFrames }, { "R23 both found unreadable", {}, { 6, 9 }, kFrames },
        { "R23 gap before the pair", {}, {}, 7 },             { "R23 gap after the pair", {}, {}, 9 },
    };
    for( const Case &c : cases )
    {
        std::vector<int> numbers;
        std::vector<int> hdrLevels;
        for( int place = 0; place < kFrames; ++place )
        {
            numbers.push_back( place < c.gapBefore ? place : place + 1 );
            hdrLevels.push_back( numbers.back() % 2 ? kDark : kLight );
        }
        for( const std::vector<int> &levels : { hdrLevels, oneChange( kFrames, 8, kLight, kDark ) } )
        {
            FlatClip clip( levels, c.knownBad, kDefaultProfile, numbers );
            clip.loseSilently( c.lost );
            const Answer a = probe( c.name, clip.video(), []( int n ) { return n >= 3; } );
            ASSERT_TRUE( a.hdr );
            ASSERT_EQ( 2, a.locks );
        }
    }
}

/* R24 (guard): one change of the light one place before and one place behind the middle pair 7, 8. */
TEST(HdrClipProbe, R24_OneChangeOfTheLightBesideTheMiddlePairIsNotHdr)
{
    for( const int change : { 7, 9 } )
    {
        for( const bool darker : { true, false } )
        {
            FlatClip clip( oneChange( kFrames, change, darker ? kLight : kDark, darker ? kDark : kLight ) );
            const Answer a = probe( "R24", clip.video() );
            ASSERT_FALSE( a.hdr );
            ASSERT_EQ( 2, a.locks );
        }
    }
}

/* R25 (guard): an HDR clip that also gets darker between its two middle pictures. */
TEST(HdrClipProbe, R25_AnHdrClipThatGetsDarkerAtItsMiddleStaysHdr)
{
    for( const bool lightFirst : { true, false } )
    {
        std::vector<int> levels = lightFirst ? alternating( 8, kDark, kLight ) : alternating( 8, kLight, kDark );
        const std::vector<int> darker = lightFirst ? alternating( 8, 900, 7000 ) : alternating( 8, 7000, 900 );
        levels.insert( levels.end(), darker.begin(), darker.end() );
        printedRatio( "R25 middle", levels, 7 );
        printedRatio( "R25 next", levels, 8 );
        FlatClip clip( levels );
        const Answer a = probe( lightFirst ? "R25 light first" : "R25 dark first", clip.video() );
        ASSERT_TRUE( a.hdr );
        ASSERT_EQ( 2, a.locks );
    }
}

/* R26: all pictures are black (raw black level) and readable. The ratio of two sums of 0 is below 0.7, so the old rule says HDR. */
TEST(HdrClipProbe, R26_ABlackClipHasTheAnswerOfTheOldRule)
{
    printedRatio( "R26", steady( kFrames, 512 ), 7 );
    FlatClip clip( steady( kFrames, 512 ) );
    const Answer a = probe( "R26", clip.video() );
    ASSERT_TRUE( a.hdr );
    ASSERT_EQ( 2, a.locks );
}

/* The levels of an alternating clip of 16 places that lacks the picture `missing`. */
static std::vector<int> alternatingWithout( int missing, int even, int odd )
{
    std::vector<int> levels = alternating( kFrames + 1, even, odd );
    levels.erase( levels.begin() + missing );
    return levels;
}

/* R27: an HDR clip numbered by place lacks the picture directly behind or directly before its sampled pair 7, 8. The pair itself is
 * readable and decides. (There is no R28: it was about a third picture, which is not asked any more.) */
TEST(HdrClipProbe, R27_AnHdrClipThatLacksThePictureBesideItsSampledPairStaysHdr)
{
    for( const bool lightFirst : { true, false } )
    {
        const int even = lightFirst ? kDark : kLight;
        const int odd = lightFirst ? kLight : kDark;
        for( const bool behind : { true, false } )
        {
            /* without picture 7 the places 7 and 8 are the pictures 8 and 9 */
            FlatClip clip( behind ? alternatingWithout( 9, even, odd ) : alternatingWithout( 7, odd, even ) );
            const Answer a = probe( behind ? "R27 behind" : "R27 before", clip.video() );
            ASSERT_TRUE( a.hdr );
            ASSERT_EQ( 2, a.locks );
        }
    }
}

/* R29 (sol ffd43180 1): a normal clip of 520 frames with a flash on the first of its two middle pictures. */
TEST(HdrClipProbe, R29_AFlashAtTheMiddleOfALongNormalClipIsNotHdr)
{
    std::vector<int> levels = steady( 520, kDark );
    levels[259] = kLight;
    ASSERT_TRUE( clearlyHdr( printedRatio( "R29 middle", levels, 259 ) ) );
    FlatClip clip( levels );
    const Answer a = probe( "R29", clip.video() );
    ASSERT_FALSE( a.hdr );
    ASSERT_EQ( 2, a.locks );
}

namespace
{

/* A folder of DNG files, one flat picture per level, written by the app's own DNG writer and opened as a clip. */
class DngFolder
{
public:
    explicit DngFolder( const std::vector<int> &levels )
    {
        ASSERT_TRUE( m_dir.isValid() );
        {
            FlatClip source( levels );
            /* the folder reader refuses a DNG with ISO 0, an exposure bias of x / 0 or a white balance of 0 */
            source.video()->EXPO.isoValue = 100;
            source.video()->RAWI.raw_info.exposure_bias[1] = 1;
            source.video()->WBAL.wb_mode = 6; /* custom (mlv.h) */
            source.video()->WBAL.wbgain_r = source.video()->WBAL.wbgain_g = source.video()->WBAL.wbgain_b = 1024;
            int32_t par[4] = { 1, 1, 1, 1 };
            dngObject_t *dng = initDngObject( source.video(), UNCOMPRESSED_RAW, 25.0, par );
            ASSERT_TRUE( dng != nullptr );
            int errors = 0;
            for( uint32_t i = 0; i < levels.size(); ++i )
            {
                QByteArray file = QDir( m_dir.path() ).filePath( QStringLiteral( "p_%1.dng" ).arg( i, 6, 10, QChar( '0' ) ) ).toLocal8Bit();
                errors += saveDngFrame( source.video(), dng, i, file.data(), nullptr ) != 0;
            }
            freeDngObject( dng );
            ASSERT_EQ( 0, errors );
        }
        QByteArray folder = m_dir.path().toLocal8Bit();
        int error = MLV_ERR_NONE;
        char message[256] = { 0 };
        m_video = initMlvObjectWithDngFolder( folder.data(), MLV_OPEN_FULL, &error, message );
        ASSERT_TRUE( m_video != nullptr );
        if( error != MLV_ERR_NONE ) std::printf( "[HDR-PROBE] DNG folder refused: %s\n", message );
        ASSERT_EQ( MLV_ERR_NONE, error );
        ASSERT_EQ( static_cast<uint64_t>( levels.size() ), static_cast<uint64_t>( getMlvFrames( m_video ) ) );
        m_processing = initProcessingObject();
        setMlvProcessing( m_video, m_processing );
        disableMlvCaching( m_video );
        setMlvCpuCores( m_video, 1 );
    }
    ~DngFolder()
    {
        if( m_video ) freeMlvObject( m_video );
        if( m_processing ) freeProcessingObject( m_processing );
    }
    DngFolder( const DngFolder & ) = delete;
    DngFolder &operator=( const DngFolder & ) = delete;
    mlvObject_t *video() { return m_video; }

private:
    QTemporaryDir m_dir; /* outlives the open clip */
    mlvObject_t *m_video = nullptr;
    processingObject_t *m_processing = nullptr;
};

double renderedSumOf( mlvObject_t *video, uint64_t frame )
{
    std::vector<uint16_t> picture( static_cast<size_t>( getMlvWidth( video ) ) * static_cast<size_t>( getMlvHeight( video ) ) * 3u );
    getMlvProcessedFrame16( video, frame, picture.data(), 1 );
    double sum = 0;
    for( uint16_t v : picture ) sum += v;
    return sum;
}

} // namespace

/* R30 (sol ffd43180 2): DNG folders of an alternating clip that lack pictures beside the sampled pair. */
TEST(HdrClipProbe, R30_ADngFolderThatLacksPicturesBesideItsSampledPairStaysHdr)
{
    const std::vector<std::vector<int>> folders = { { kLight, kDark, kDark }, { kLight, kLight, kDark, kDark } };
    int wrong = 0;
    for( const std::vector<int> &levels : folders )
    {
        const uint64_t frames = levels.size();
        DngFolder folder( levels );
        for( uint64_t i = 0; i < frames; ++i ) ASSERT_EQ( static_cast<uint32_t>( i ), folder.video()->video_index[i].frame_number );
        const Answer a = probe( frames == 3 ? "R30 three" : "R30 four", folder.video() );
        if( !a.hdr || a.locks != 2 ) ++wrong;
        const double ratio = renderedSumOf( folder.video(), 0 ) / renderedSumOf( folder.video(), frames - 1 );
        std::printf( "[HDR-PROBE] R30 folder of %d, light / dark %.3f\n", static_cast<int>( frames ), ratio );
        ASSERT_TRUE( clearlyHdr( ratio ) );
        ASSERT_TRUE( oldRule( frames, [&folder]( uint64_t i ) { return renderedSumOf( folder.video(), i ); } ) );
    }
    ASSERT_EQ( 0, wrong );
}

/* R31: the two rendered frames are those of the old rule, on both sides of the place where its 8-bit number wraps. */
TEST(HdrClipProbe, R31_TheSampledFramesAreThoseOfTheOldRule)
{
    const std::map<int, int> firstOf = { { 511, 254 }, { 512, 255 }, { 513, 255 }, { 514, 0 }, { 515, 0 }, { 516, 1 }, { 1026, 0 } };
    int wrong = 0;
    for( const auto &entry : firstOf )
    {
        FlatClip clip( alternating( entry.first, kLight, kDark ) );
        const Answer a = probe( "R31", clip.video() );
        std::printf( "[HDR-PROBE] R31 %d frames, rendered", entry.first );
        for( int frame : a.rendered ) std::printf( " %d", frame );
        std::printf( "\n" );
        const std::vector<int> expected = { entry.second, entry.second + 1 };
        if( !a.hdr || a.rendered != expected ) ++wrong;
    }
    ASSERT_EQ( 0, wrong );
}

/* R32: over many made-up readable clips the answer is always the one of the old rule, with at most two renders. The renders are real.
 * Opening a clip takes about a second, so one clip of 1100 frames is opened, and its index is written anew for each made-up clip.
 * The seed is fixed, and only the engine is used, because the distributions of <random> differ between libraries. */
TEST(HdrClipProbe, R32_AReadableClipAlwaysHasTheAnswerOfTheOldRule)
{
    std::mt19937 engine( 1222u );
    const auto upTo = [&engine]( int count ) { return static_cast<int>( engine() % static_cast<uint32_t>( count ) ); };
    /* from black to nearly white, close enough together that many ratios lie near 0.7 and 1.3 */
    const std::vector<int> palette = { 512, 800, 950, 1100, 1250, 1400, 1700, 2000, 2400, 3000, 4000, 5500, 7000, 9000, 13000 };
    const auto anyLevel = [&]() { return palette[static_cast<size_t>( upTo( static_cast<int>( palette.size() ) ) )]; };
    const int kClips = 1000;
    const int kLongest = 1100;
    int yes = 0;
    int longClips = 0;
    int different = 0;
    int tooManyLocks = 0;
    int stale = 0;
    const auto began = std::chrono::steady_clock::now();

    std::vector<int> source;
    for( int place = 0; place < kLongest; ++place ) source.push_back( palette[static_cast<size_t>( place ) % palette.size()] );
    FlatClip opened( source );
    mlvObject_t *const video = opened.video();
    mlvCancelPreviewPrefetch( video );
    std::map<int, frame_index_t> entryOf; /* by level */
    std::map<int, double> sumOf;
    for( size_t i = 0; i < palette.size(); ++i )
    {
        entryOf[palette[i]] = video->video_index[i];
        sumOf[palette[i]] = renderedSumOf( video, i );
    }
    for( int n = 0; n < kClips; ++n )
    {
        const int frames = n == 0 ? 1 : n == 1 ? kLongest : n % 4 == 0 ? 1 + upTo( 24 ) : n % 4 == 1 ? 500 + upTo( 40 ) : 1 + upTo( kLongest );
        /* events lie near the sampled pair or near the middle of the clip */
        const int sampled = frames < 2 ? 0 : ( frames / 2 - 1 ) % 256;
        const auto anyPlace = [&]() {
            const int around = upTo( 2 ) ? sampled : frames / 2 - 1;
            return std::min( frames - 1, std::max( 0, around - 2 + upTo( 6 ) ) );
        };
        const int one = anyLevel();
        const int other = anyLevel();
        const int light = upTo( 5 );
        std::vector<int> levels = light == 1 || light == 2 ? alternating( frames, one, other ) : steady( frames, one );
        if( light == 2 )
        {
            levels.erase( levels.begin() + anyPlace() ); /* a dropped picture that the numbers do not show */
            levels.push_back( one );
        }
        if( light == 3 ) levels = oneChange( frames, anyPlace(), one, other );
        if( light == 4 )
            for( int k = 0; k < 3; ++k ) levels[static_cast<size_t>( anyPlace() )] = anyLevel();

        std::vector<int> numbers;
        const int counter = upTo( 5 ); /* by place, gaps, a restart, copies, never two that follow each other */
        const int event = anyPlace();
        const int second = anyPlace();
        for( int place = 0; place < frames; ++place )
        {
            int number = place;
            if( counter == 1 ) number += ( place > event ? 1 : 0 ) + ( place > second ? 2 : 0 );
            if( counter == 2 && place > event ) number = place - event - 1;
            if( counter == 3 && place > event ) number = place - 1;
            if( counter == 3 && place > second && place > 1 ) number -= 1;
            if( counter == 4 ) number = place * 3;
            numbers.push_back( number );
        }
        video->frames = static_cast<decltype( video->frames )>( frames );
        for( int place = 0; place < frames; ++place )
        {
            const size_t at = static_cast<size_t>( place );
            video->video_index[at] = entryOf[levels[at]];
            video->video_index[at].frame_number = static_cast<uint32_t>( numbers[at] );
        }
        const auto forgetRenders = [video]() {
            invalidateMlvProcessedPreviewCache( video );
            resetMlvCachedFrame( video );
        };
        forgetRenders();
        const Answer a = probe( nullptr, video );
        forgetRenders();
        const bool expected = oldRule( static_cast<uint64_t>( frames ), [&]( uint64_t i ) {
            const double sum = renderedSumOf( video, i );
            if( sum != sumOf[levels[static_cast<size_t>( i )]] ) ++stale; /* not the picture that the index names */
            return sum;
        } );
        if( a.hdr != expected || a.locks > 2 )
            std::printf( "[HDR-PROBE] R32 clip %d: %d frames, light %d, counter %d, hdr=%d, old rule %d, locks=%d\n", n, frames, light,
                         counter, a.hdr ? 1 : 0, expected ? 1 : 0, a.locks );
        if( a.hdr != expected ) ++different;
        if( a.locks > 2 ) ++tooManyLocks;
        if( expected ) ++yes;
        if( frames >= 514 ) ++longClips;
    }
    video->frames = static_cast<decltype( video->frames )>( kLongest );
    const double seconds = std::chrono::duration<double>( std::chrono::steady_clock::now() - began ).count();
    std::printf( "[HDR-PROBE] R32 clips=%d hdr=%d from 514 frames on=%d different=%d more than two locks=%d stale=%d seconds=%.1f\n",
                 kClips, yes, longClips, different, tooManyLocks, stale, seconds );
    ASSERT_EQ( 0, stale );
    ASSERT_EQ( 0, different );
    ASSERT_EQ( 0, tooManyLocks );
    ASSERT_TRUE( yes > kClips / 5 && yes < kClips * 4 / 5 ); /* the clips are of both kinds */
    ASSERT_TRUE( longClips > kClips / 5 );
}
