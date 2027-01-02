// OPENJPH-ENCODER-EXCEPTIONS-INTO-C-1: a JPEG 2000 export that cannot encode or decode a frame must fail with a message that
// names the frame. Before, OpenJPH's exceptions left the wrapper into C code and an OpenMP region (the app ended), a refused
// block write was forgotten (a broken frame counted as good), and a source frame that could not be decoded was exported from
// uninitialised memory.
//
// Rows 1 to 5 call the product wrapper directly (ojph_real_encoder_*); rows 6 to 9 run saveMlvAVFrame with the real codec
// behind the link seam (OjphRealCodecScope). Not covered: the failed allocations; this code has no allocation seam.
#include "../common/minitest.h"
#include "corrupt_clip_fixture.h"
#include "mlv_pipeline_fixture.h"
#include "ojph_decoder_test_stub.h"
#include "ojph_real_codec.h"

#include <QString>
#include <QTemporaryDir>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace
{

using corrupt_clip::Damage;
using corrupt_clip::VidfLoc;
using corrupt_clip::Workspace;

// ---- rows 1 to 5: the wrapper alone ----

const uint32_t kSide = 64;
const size_t kGuardBytes = 64;
const uint8_t kGuard = 0xA5;

std::vector<int32_t> noisePicture( uint32_t w, uint32_t h )
{
    std::mt19937 random( 20261228u );
    std::vector<int32_t> picture( (size_t)w * h );
    for( int32_t &sample : picture ) sample = (int32_t)( random() & 0xFFFu );   // 0 to 4095
    return picture;
}

// A new product encoder, set up as saveMlvAVFrame sets it up for MLV_JP2K_VISULOSSLESS; freed at the end of its scope.
class RealEncoder
{
public:
    RealEncoder( uint32_t w, uint32_t h ) : m_encoder( ojph_real_encoder_new() )
    {
        ASSERT_TRUE( m_encoder != nullptr );
        ojph_real_encoder_set_image( m_encoder, w, h, 1, 12, 0 );
        ojph_real_encoder_set_decompositions( m_encoder, 5 );
        ojph_real_encoder_set_lossless( m_encoder, 0 );
        ojph_real_encoder_set_quantization( m_encoder, 0.0015f );
    }
    ~RealEncoder() { ojph_real_encoder_free( m_encoder ); }
    RealEncoder( const RealEncoder & ) = delete;
    RealEncoder &operator=( const RealEncoder & ) = delete;
    void *get() const { return m_encoder; }

private:
    void *m_encoder;
};

struct EncodeResult
{
    bool threw = false;
    bool guardIntact = false;
    size_t size = 0;
    std::vector<uint8_t> bytes;   // the first `size` bytes of the output buffer
};

EncodeResult encodeWith( const RealEncoder &encoder, const std::vector<int32_t> &picture, size_t capacity )
{
    EncodeResult result;
    std::vector<uint8_t> out( capacity + kGuardBytes, kGuard );
    try
    {
        result.size = ojph_real_encoder_encode_into( encoder.get(), picture.data(), out.data(), capacity );
    }
    catch( ... )
    {
        result.threw = true;
    }
    result.guardIntact = std::all_of( out.begin() + (std::ptrdiff_t)capacity, out.end(),
                                      []( uint8_t b ) { return b == kGuard; } );
    if( result.size <= capacity ) result.bytes.assign( out.begin(), out.begin() + (std::ptrdiff_t)result.size );
    return result;
}

EncodeResult encodeNew( uint32_t w, uint32_t h, const std::vector<int32_t> &picture, size_t capacity )
{
    const RealEncoder encoder( w, h );
    return encodeWith( encoder, picture, capacity );
}

size_t ampleCapacity( uint32_t w, uint32_t h ) { return (size_t)w * h * 4 + 4096; }

// The complete codestream of the 64x64 noise picture; its size is FULL.
std::vector<uint8_t> fullCodestream( const std::vector<int32_t> &picture )
{
    const EncodeResult ample = encodeNew( kSide, kSide, picture, ampleCapacity( kSide, kSide ) );
    ASSERT_FALSE( ample.threw );
    ASSERT_TRUE( ample.guardIntact );
    ASSERT_TRUE( ample.size > 1000 );
    return ample.bytes;
}

// "" when the call failed as it must (no exception, 0, nothing written behind the capacity), else what it did.
std::string notACleanFailure( const char *what, size_t capacity, const EncodeResult &result )
{
    std::printf( "[ROW] %s capacity=%llu threw=%d size=%llu guard=%d\n", what, (unsigned long long)capacity,
                 (int)result.threw, (unsigned long long)result.size, (int)result.guardIntact );
    std::fflush( stdout );
    if( !result.threw && result.size == 0 && result.guardIntact ) return std::string();
    return std::string( what ) + " capacity=" + std::to_string( capacity ) +
           ( result.threw ? " threw" : " returned " + std::to_string( result.size ) ) +
           ( result.guardIntact ? "; " : " and wrote behind the capacity; " );
}

// ---- rows 6 to 9: saveMlvAVFrame ----

const int kMode = MLV_JP2K_VISULOSSLESS;

// An output file in a directory of its own, closed at the end of its scope.
class OutputFile
{
public:
    OutputFile()
    {
        if( m_dir.isValid() )
            m_file = std::fopen( m_dir.filePath( QStringLiteral( "out.lj92bin" ) ).toLocal8Bit().constData(), "w+b" );
    }
    ~OutputFile() { if( m_file ) std::fclose( m_file ); }
    OutputFile( const OutputFile & ) = delete;
    OutputFile &operator=( const OutputFile & ) = delete;
    FILE *get() const { return m_file; }

private:
    QTemporaryDir m_dir;
    FILE *m_file = nullptr;
};

struct ExportResult
{
    int status = 0;
    long before = -1;
    long after = -1;
    std::string message;
};

ExportResult exportFrame( mlvObject_t *video, FILE *out, uint32_t frame )
{
    ExportResult result;
    char error[1024] = { 0 };
    result.before = std::ftell( out );
    result.status = saveMlvAVFrame( video, out, 0, kMode, 0, (uint32_t)getMlvFrames( video ) - 1, frame, nullptr, error );
    result.after = std::ftell( out );
    result.message = error;
    std::printf( "[ROW] frame=%u status=%d before=%ld after=%ld message=\"%s\"\n", frame, result.status, result.before,
                 result.after, result.message.c_str() );
    std::fflush( stdout );
    return result;
}

// The export failed, said which frame, wrote nothing and left no encoder behind.
void assertFailedFrame( const ExportResult &result, uint32_t frame )
{
    ASSERT_NE( 0, result.status );
    const std::string name = "#" + std::to_string( frame );
    const size_t at = result.message.find( name );
    ASSERT_TRUE( at != std::string::npos );
    const size_t end = at + name.size();
    ASSERT_TRUE( end == result.message.size() || result.message[end] < '0' || result.message[end] > '9' );
    ASSERT_EQ( result.before, result.after );
    ASSERT_EQ( ojphStubEncoderNewCount(), ojphStubEncoderFreeCount() );
}

// The four channel sizes from the table at the start of an exported payload: version, then offset and size per channel.
std::vector<uint32_t> channelSizes( FILE *out, long block )
{
    uint32_t table[9] = { 0 };
    ASSERT_EQ( 0, std::fseek( out, block + (long)sizeof( mlv_vidf_hdr_t ), SEEK_SET ) );
    ASSERT_EQ( (size_t)1, std::fread( table, sizeof table, 1, out ) );
    ASSERT_EQ( 0, std::fseek( out, 0, SEEK_END ) );
    ASSERT_EQ( 1u, table[0] );
    return { table[2], table[4], table[6], table[8] };
}

void installLimitedPlan( int encoder, size_t capacity )
{
    OjphStubPlan limited;
    limited.real_codec = true;
    limited.limited_encoder = encoder;
    limited.limited_capacity = capacity;
    ojphStubReset( limited );
}

void openClip( MlvPipelineFixture *fixture, const QString &path )
{
    QString error;
    const bool ok = fixture->openClipFile( path, &error );
    if( !ok ) std::fprintf( stderr, "open failed: %s\n", error.toLocal8Bit().constData() );
    ASSERT_TRUE( ok );
}

} // namespace

// Row 1: whatever OpenJPH throws stays inside the wrapper.
TEST( Jpeg2kExportFailure, EncoderLetsNoExceptionOut )
{
    const std::vector<int32_t> picture = noisePicture( kSide, kSide );
    const size_t full = fullCodestream( picture ).size();
    std::string wrong = notACleanFailure( "width 0", ampleCapacity( kSide, kSide ),
                                          encodeNew( 0, kSide, picture, ampleCapacity( kSide, kSide ) ) );
    for( const size_t capacity : { (size_t)0, (size_t)1, (size_t)10, (size_t)60, full - 1 } )
        wrong += notACleanFailure( "64x64", capacity, encodeNew( kSide, kSide, picture, capacity ) );
    ASSERT_EQ( std::string(), wrong );
}

// Row 2: OpenJPH ignores a refused block write, and the end marker may still fit; the wrapper must not report a size.
TEST( Jpeg2kExportFailure, ADroppedBlockIsAFailure )
{
    const std::vector<int32_t> picture = noisePicture( kSide, kSide );
    const size_t full = fullCodestream( picture ).size();
    std::printf( "[ROW] FULL=%llu\n", (unsigned long long)full );
    std::string wrong;
    for( const size_t capacity : { full - 3, full - 100, full / 2, full / 4 } )
        wrong += notACleanFailure( "64x64", capacity, encodeNew( kSide, kSide, picture, capacity ) );
    ASSERT_EQ( std::string(), wrong );
}

// Row 3: a buffer of exactly the codestream's size is enough.
TEST( Jpeg2kExportFailure, ExactCapacityIsEnough )
{
    const std::vector<int32_t> picture = noisePicture( kSide, kSide );
    const std::vector<uint8_t> full = fullCodestream( picture );
    const EncodeResult exact = encodeNew( kSide, kSide, picture, full.size() );
    ASSERT_FALSE( exact.threw );
    ASSERT_TRUE( exact.guardIntact );
    ASSERT_EQ( full.size(), exact.size );
    ASSERT_TRUE( exact.bytes == full );
}

// Row 4: an encoder can be freed after each kind of failure, and the next one is not affected.
TEST( Jpeg2kExportFailure, AFailedEncoderCanBeFreed )
{
    const std::vector<int32_t> picture = noisePicture( kSide, kSide );
    const std::vector<uint8_t> full = fullCodestream( picture );
    struct Failure { const char *what; uint32_t width; size_t capacity; };
    const Failure failures[] = { { "width 0", 0, ampleCapacity( kSide, kSide ) },
                                 { "headers do not fit", kSide, 10 },
                                 { "a block does not fit", kSide, full.size() - 3 },
                                 { "the end marker does not fit", kSide, full.size() - 1 } };
    for( const Failure &failure : failures )
    {
        {
            const RealEncoder encoder( failure.width, kSide );
            const EncodeResult failed = encodeWith( encoder, picture, failure.capacity );
            ASSERT_EQ( std::string(), notACleanFailure( failure.what, failure.capacity, failed ) );
        }   // freed here
        const EncodeResult next = encodeNew( kSide, kSide, picture, ampleCapacity( kSide, kSide ) );
        ASSERT_FALSE( next.threw );
        ASSERT_TRUE( next.bytes == full );
    }
}

// Row 5: the capacity saveMlvAVFrame gives each channel (2 bytes per sample) holds pictures no camera can beat, so refusing
// a codestream that does not fit refuses no real frame.
TEST( Jpeg2kExportFailure, NoiseFitsTheExportCapacity )
{
    struct Case { const char *what; uint32_t side; std::vector<int32_t> picture; };
    std::vector<int32_t> checkerboard( 512u * 512u );
    for( uint32_t y = 0; y < 512; ++y )
        for( uint32_t x = 0; x < 512; ++x ) checkerboard[y * 512u + x] = ( ( x + y ) & 1u ) ? 4095 : 0;
    const Case cases[] = { { "noise 64x64", 64, noisePicture( 64, 64 ) },
                           { "noise 512x512", 512, noisePicture( 512, 512 ) },
                           { "checkerboard 512x512", 512, checkerboard } };
    std::string wrong;
    for( const Case &c : cases )
    {
        const size_t capacity = (size_t)c.side * c.side * 2;
        const EncodeResult ample = encodeNew( c.side, c.side, c.picture, ampleCapacity( c.side, c.side ) );
        const EncodeResult result = encodeNew( c.side, c.side, c.picture, capacity );
        std::printf( "[ROW] %s size=%llu capacity=%llu returned=%llu threw=%d\n", c.what, (unsigned long long)ample.size,
                     (unsigned long long)capacity, (unsigned long long)result.size, (int)result.threw );
        if( ample.threw || result.threw || !result.guardIntact || ample.size == 0 || result.size != ample.size )
            wrong += std::string( c.what ) + "; ";
    }
    ASSERT_EQ( std::string(), wrong );
}

// Row 6: a channel whose last block does not fit fails the frame; it is not written with the block missing.
TEST( Jpeg2kExportFailure, ChannelThatDoesNotFitFailsTheFrame )
{
    const OjphRealCodecScope realCodec;
    MlvPipelineFixture fixture;
    openClip( &fixture, corrupt_clip::sourceFixturePath() );
    OutputFile out;
    ASSERT_TRUE( out.get() != nullptr );

    const ExportResult good = exportFrame( fixture.video(), out.get(), 0 );
    ASSERT_EQ( 0, good.status );
    ASSERT_TRUE( good.after > good.before );
    ASSERT_EQ( 4, ojphStubEncoderNewCount() );
    ASSERT_EQ( 4, ojphStubEncoderFreeCount() );
    const std::vector<uint32_t> sizes = channelSizes( out.get(), good.before );
    ASSERT_TRUE( sizes[3] > 1000u );
    ASSERT_EQ( good.after, std::ftell( out.get() ) );

    installLimitedPlan( 3, sizes[3] - 3u );
    const ExportResult cut = exportFrame( fixture.video(), out.get(), 0 );
    assertFailedFrame( cut, 0 );
    ASSERT_EQ( 4, ojphStubEncoderNewCount() );
}

// Row 7: an error OpenJPH throws on any of the four channels, so on any thread of the team, fails the frame.
TEST( Jpeg2kExportFailure, EncoderErrorOnAnyChannel )
{
    const OjphRealCodecScope realCodec;
    MlvPipelineFixture fixture;
    openClip( &fixture, corrupt_clip::sourceFixturePath() );
    OutputFile out;
    ASSERT_TRUE( out.get() != nullptr );
    for( int channel = 0; channel < 4; ++channel )
    {
        std::printf( "[ROW] channel=%d\n", channel );
        std::fflush( stdout );
        installLimitedPlan( channel, 10 );
        const ExportResult failed = exportFrame( fixture.video(), out.get(), 0 );
        assertFailedFrame( failed, 0 );
        ASSERT_EQ( 4, ojphStubEncoderNewCount() );
    }
}

// Row 8: a source frame that cannot be decoded fails the export; its uninitialised buffer is not encoded.
TEST( Jpeg2kExportFailure, UnreadableSourceFrameFailsTheExport )
{
    Workspace workspace;
    ASSERT_TRUE( workspace.ready() );
    ASSERT_TRUE( workspace.vidfs().size() >= 2u );
    const uint32_t bad = 1;
    const std::string path = workspace.build( Damage::C1_SoiOverwritten, bad );
    ASSERT_FALSE( path.empty() );

    const OjphRealCodecScope realCodec;
    MlvPipelineFixture fixture;
    openClip( &fixture, QString::fromStdString( path ) );
    ASSERT_EQ( (uint64_t)workspace.vidfs().size(), (uint64_t)getMlvFrames( fixture.video() ) );
    OutputFile out;
    ASSERT_TRUE( out.get() != nullptr );

    const ExportResult failed = exportFrame( fixture.video(), out.get(), bad );
    assertFailedFrame( failed, bad );
    ASSERT_EQ( 0, ojphStubEncoderNewCount() );

    const ExportResult healthy = exportFrame( fixture.video(), out.get(), 0 );
    ASSERT_EQ( 0, healthy.status );
    ASSERT_TRUE( healthy.after > healthy.before );
}

// Row 9: a healthy clip still exports, and every frame of the copy decodes. The printed hash covers the VIDF blocks only (the
// VERS block holds the time of the export), so two builds can be compared.
TEST( Jpeg2kExportFailure, HealthyExportReadsBack )
{
    const OjphRealCodecScope realCodec;
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const std::string path = dir.filePath( QStringLiteral( "healthy.lj92bin" ) ).toStdString();
    uint64_t frames = 0;
    {
        MlvPipelineFixture source;
        openClip( &source, corrupt_clip::sourceFixturePath() );
        frames = getMlvFrames( source.video() );
        ASSERT_TRUE( corrupt_clip::exportCopy( source.video(), path, kMode ) );
    }
    ASSERT_EQ( ojphStubEncoderNewCount(), ojphStubEncoderFreeCount() );

    std::vector<uint8_t> bytes;
    ASSERT_TRUE( corrupt_clip::readFile( path, &bytes ) );
    const std::vector<VidfLoc> blocks = corrupt_clip::walkVidf( bytes );
    ASSERT_EQ( frames, (uint64_t)blocks.size() );
    uint64_t hash = corrupt_clip::kFnvBasis;
    for( const VidfLoc &block : blocks ) hash = corrupt_clip::fnv( hash, bytes.data() + block.block, block.blockSize );
    std::printf( "[ROW] frames=%llu vidf_fnv1a=%016llx\n", (unsigned long long)frames, (unsigned long long)hash );

    MlvPipelineFixture copy;
    openClip( &copy, QString::fromStdString( path ) );
    ASSERT_EQ( frames, (uint64_t)getMlvFrames( copy.video() ) );
    for( uint64_t i = 0; i < frames; ++i )
    {
        uint64_t decoded = 0;
        ASSERT_EQ( 0, corrupt_clip::decodedHash( copy.video(), i, &decoded ) );
    }
    ASSERT_TRUE( ojphStubDecodeCount() >= (int)( 4 * frames ) );
}
