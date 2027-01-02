// LJ92-PREFETCH-SHARED-VIDF-HEADER-RACE-1: every frame is corrected with the crop offset (panPosX/panPosY) of its OWN
// source frame. video->VIDF is the header of the last frame ANY reader read, so before the repair a frame could be
// corrected with another frame's offset whenever the two reads were not back to back on one thread:
//   R1  a raw prefetch hit (the slot is copied, no header is read; VIDF is the prefetch worker's last frame),
//   R2  a held raw frame rendered after another frame was read (getMlvProcessedFrame8ScaledFromRaw16),
//   R3  a DNG export (dng_get_frame reads the payload only, never the header),
//   R4  a bad-pixel map found on one frame and used on the next one.
// No row needs a race: each sets the order of the reads itself.
//
// Every clip is bytes this file builds and writes into a QTemporaryDir (names *.testclip, so load_all_chunks() skips its
// chunk probe). The sensor has ONE cold pixel, at a fixed SENSOR place; each frame is a 64x64 window into the sensor at
// its own offset, so the pixel's place inside the frame is the sensor place minus the frame's rounded crop.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"

#include <QByteArray>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include "../../src/dng/dng.h"
#include "../../src/mlv/liblj92/lj92.h"
}

namespace
{

const int kFrameSide = 64;
const int kFrameWords = kFrameSide * kFrameSide;
const int kSensorWidth = 256;
const int kSensorHeight = 128;
const int kBitdepth = 14;
const int kBlack = 512;
const uint16_t kFlat = 4000;
const int kColdSensorX = 60;
const int kColdSensorY = 40;
const std::size_t kPackedBytes = static_cast<std::size_t>( kFrameWords ) * kBitdepth / 8;

struct Pan
{
    uint16_t x;
    uint16_t y;
};

// The X offsets are multiples of 8 that differ by 8 or more, frame 1 differs in Y too, and every offset keeps the cold
// pixel at least 8 px inside the frame.
const std::vector<Pan> kMovingCrop = { { 16, 0 }, { 24, 2 }, { 32, 0 } };
const std::vector<Pan> kFixedCrop = { { 16, 0 }, { 16, 0 }, { 16, 0 } };

// The rounding of pixelproc.c (prepare_bad_pixel_map / interpolate_bad_pixel_map).
int localX( const Pan &pan ) { return kColdSensorX - ( ( pan.x + 7 ) & ~7 ); }
int localY( const Pan &pan ) { return kColdSensorY - ( pan.y & ~1 ); }

// Flat around the cold pixel, so a repaired sample is exactly kFlat; a ramp for the byte-for-byte controls, so a sample
// written or read at a wrong place changes the output.
enum class Content { Flat, Ramp };

std::vector<uint16_t> framePicture( const Pan &pan, Content content )
{
    std::vector<uint16_t> picture( kFrameWords, kFlat );
    if( content == Content::Ramp )
        for( int i = 0; i < kFrameWords; ++i )
            picture[i] = static_cast<uint16_t>( kFlat + 24 * ( i % kFrameSide ) + 48 * ( i / kFrameSide ) );
    picture[localY( pan ) * kFrameSide + localX( pan )] = 0;
    return picture;
}

QByteArray packedPayload( std::vector<uint16_t> picture )
{
    std::vector<uint16_t> words( kPackedBytes / 2 );
    dng_pack_image_bits( words.data(), picture.data(), kFrameSide, kFrameSide, kBitdepth, 0 );
    return QByteArray( reinterpret_cast<const char *>( words.data() ), static_cast<int>( kPackedBytes ) );
}

QByteArray lj92Payload( std::vector<uint16_t> picture )
{
    uint8_t *encoded = nullptr;
    int encodedLength = 0;
    if( lj92_encode( picture.data(), kFrameSide, kFrameSide, kBitdepth, kFrameWords, 0, nullptr, 0,
                     &encoded, &encodedLength ) != LJ92_ERROR_NONE || !encoded )
        return QByteArray();
    const QByteArray payload( reinterpret_cast<const char *>( encoded ), encodedLength );
    free( encoded );
    return payload;
}

enum class Payload { Packed, Lj92 };

// With `leftover`, every payload has 64 bytes of padding before it that end in an old header of "frame 77", crop 32,0.
QByteArray clipBytes( Payload kind, const std::vector<Pan> &pans, Content content, bool leftover )
{
    mlv_file_hdr_t mlvi;
    std::memset( &mlvi, 0, sizeof mlvi );
    std::memcpy( mlvi.fileMagic, "MLVI", 4 );
    mlvi.blockSize = static_cast<uint32_t>( sizeof mlvi );
    std::memcpy( mlvi.versionString, "v2.0", 4 );
    mlvi.fileCount = 1;
    mlvi.videoClass = static_cast<uint16_t>( MLV_VIDEO_CLASS_RAW
        | ( kind == Payload::Lj92 ? MLV_VIDEO_CLASS_FLAG_LJ92 : 0 ) );
    mlvi.videoFrameCount = static_cast<uint32_t>( pans.size() );
    mlvi.sourceFpsNom = 25000;
    mlvi.sourceFpsDenom = 1000;
    QByteArray clip( reinterpret_cast<const char *>( &mlvi ), sizeof mlvi );

    mlv_rawi_hdr_t rawi;
    std::memset( &rawi, 0, sizeof rawi );
    std::memcpy( rawi.blockType, "RAWI", 4 );
    rawi.blockSize = static_cast<uint32_t>( sizeof rawi );
    rawi.timestamp = 1000;
    rawi.xRes = kFrameSide;
    rawi.yRes = kFrameSide;
    rawi.raw_info.api_version = 1;
    rawi.raw_info.width = kSensorWidth;
    rawi.raw_info.height = kSensorHeight;
    rawi.raw_info.pitch = kSensorWidth * kBitdepth / 8;
    rawi.raw_info.frame_size = kSensorWidth * kSensorHeight * kBitdepth / 8;
    rawi.raw_info.bits_per_pixel = kBitdepth;
    rawi.raw_info.black_level = kBlack;
    rawi.raw_info.white_level = 15000;
    rawi.raw_info.active_area.y2 = kSensorHeight;
    rawi.raw_info.active_area.x2 = kSensorWidth;
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;
    clip.append( reinterpret_cast<const char *>( &rawi ), sizeof rawi );

    for( std::size_t i = 0; i < pans.size(); ++i )
    {
        const QByteArray payload = kind == Payload::Lj92 ? lj92Payload( framePicture( pans[i], content ) )
                                                         : packedPayload( framePicture( pans[i], content ) );
        if( payload.isEmpty() ) return QByteArray();
        mlv_vidf_hdr_t vidf;
        std::memset( &vidf, 0, sizeof vidf );
        std::memcpy( vidf.blockType, "VIDF", 4 );
        vidf.blockSize = static_cast<uint32_t>( sizeof vidf ) + static_cast<uint32_t>( payload.size() );
        vidf.timestamp = 2000 + 40000 * i;
        vidf.frameNumber = static_cast<uint32_t>( i );
        vidf.cropPosX = pans[i].x;
        vidf.cropPosY = pans[i].y;
        vidf.panPosX = pans[i].x;
        vidf.panPosY = pans[i].y;
        if( leftover )
        {
            vidf.frameSpace = 64;
            vidf.blockSize += 64;
        }
        clip.append( reinterpret_cast<const char *>( &vidf ), sizeof vidf );
        if( leftover )
        {
            mlv_vidf_hdr_t old;
            std::memset( &old, 0, sizeof old );
            std::memcpy( old.blockType, "VIDF", 4 );
            old.blockSize = static_cast<uint32_t>( sizeof old + payload.size() ); // long enough for the payload
            old.timestamp = 77;
            old.frameNumber = 77;
            old.panPosX = 32;
            clip.append( QByteArray( 64 - static_cast<int>( sizeof old ), '\0' ) );
            clip.append( reinterpret_cast<const char *>( &old ), sizeof old );
        }
        clip.append( payload );
    }
    return clip;
}

// The decoder override is process-wide; it goes back to "the env knob decides" even when a row fails.
struct PrefetchDecoders
{
    explicit PrefetchDecoders( int decoders ) { mlvSetRawUint16PrefetchDecodersForTesting( decoders ); }
    ~PrefetchDecoders() { mlvSetRawUint16PrefetchDecodersForTesting( -1 ); }
};

// A synthetic clip opened through openMlvClip() with raw fix on, bad pixels on auto and every other correction off.
class PanClip
{
public:
    PanClip( Payload kind, const std::vector<Pan> &pans, Content content = Content::Flat, bool leftover = false )
        : PanClip( clipBytes( kind, pans, content, leftover ), pans.size() )
    {
    }

    PanClip( const QByteArray &bytes, std::size_t frames )
    {
        if( !m_dir.isValid() ) return;
        const QString path = m_dir.filePath( "pan.testclip" );
        QFile file( path );
        if( bytes.isEmpty() || !file.open( QIODevice::WriteOnly ) || file.write( bytes ) != bytes.size() ) return;
        file.close();

        m_video = initMlvObject();
        if( !m_video ) return;
        // A new object has caching on: the open would start cache workers, which read frames of their own. Off before the
        // open, the rows' own calls (and the one prefetch decoder R1 waits for) are the only readers.
        mlvCacheSetStop( m_video, 1 );
        char message[256] = { 0 };
        QByteArray native = QDir::toNativeSeparators( path ).toLocal8Bit();
        if( openMlvClip( m_video, native.data(), MLV_OPEN_FULL, message ) != MLV_ERR_NONE ) return;
        m_processing = initProcessingObject();
        if( !m_processing ) return;
        // The clip has no IDNT block; without a known model the camera matrix is zero and every render is black.
        m_video->IDNT.cameraModel = 0x80000285;
        setMlvProcessing( m_video, m_processing );
        disableMlvCaching( m_video );
        setMlvCpuCores( m_video, 1 );
        m_video->playback_scale_factor_active = 1;

        llrpSetFixRawMode( m_video, 1 );
        llrpSetVerticalStripeMode( m_video, 0 );
        llrpSetFocusPixelMode( m_video, 0 );
        llrpSetChromaSmoothMode( m_video, 0 );
        llrpSetPatternNoiseMode( m_video, 0 );
        llrpSetDualIsoMode( m_video, 0 );
        llrpSetBadPixelMode( m_video, 1 );
        m_ok = getMlvFrames( m_video ) == frames;
    }

    ~PanClip()
    {
        if( m_video ) freeMlvObject( m_video );
        if( m_processing ) freeProcessingObject( m_processing );
    }

    PanClip( const PanClip & ) = delete;
    PanClip &operator=( const PanClip & ) = delete;

    bool ok() const { return m_ok; }
    mlvObject_t *video() const { return m_video; }
    // The MLV headers are packed, so the asserts read plain copies.
    int lastReadFrame() const { return static_cast<int>( m_video->VIDF.frameNumber ); }

    // "x,y" of every pixel of the shared bad-pixel map, in sensor places.
    std::string badPixels() const
    {
        const pixel_map &map = m_video->llrawproc->bad_pixel_map;
        std::string text;
        for( std::size_t i = 0; i < map.count; ++i )
            text += ( i ? " " : "" ) + std::to_string( map.pixels[i].x ) + "," + std::to_string( map.pixels[i].y );
        return text;
    }

    // Exports one frame as an uncompressed DNG through saveDngFrame() and returns the 14-bit samples of the FILE.
    std::vector<uint16_t> exportFrame( uint32_t frame )
    {
        int32_t par[4] = { 1, 1, 1, 1 };
        dngObject_t *dng = initDngObject( m_video, UNCOMPRESSED_RAW, 25.0, par );
        if( !dng ) return {};
        const QString path = m_dir.filePath( QString( "frame%1.dng" ).arg( frame ) );
        QByteArray native = QDir::toNativeSeparators( path ).toLocal8Bit();
        const int failed = saveDngFrame( m_video, dng, frame, native.data(), nullptr );
        freeDngObject( dng );
        QFile file( path );
        if( failed || !file.open( QIODevice::ReadOnly ) ) return {};
        const QByteArray bytes = file.readAll().right( static_cast<int>( kPackedBytes ) );
        if( bytes.size() != static_cast<int>( kPackedBytes ) ) return {};
        std::vector<uint16_t> samples( kFrameWords, 0 );
        for( int i = 0; i < kFrameWords; ++i )
            for( int bit = i * kBitdepth; bit < ( i + 1 ) * kBitdepth; ++bit )
                samples[i] = static_cast<uint16_t>( ( samples[i] << 1 )
                    | ( ( static_cast<uint8_t>( bytes[bit / 8] ) >> ( 7 - bit % 8 ) ) & 1 ) );
        return samples;
    }

private:
    QTemporaryDir m_dir;
    mlvObject_t *m_video = nullptr;
    processingObject_t *m_processing = nullptr;
    bool m_ok = false;
};

const char *const kColdSensorPlace = "60,40";

// The samples that are not the flat value, as "x,y=value". Empty for a repaired frame: around the cold pixel the picture
// is flat, so the interpolation gives the flat value itself.
std::string defects( const std::vector<uint16_t> &samples )
{
    std::string text;
    for( std::size_t i = 0; i < samples.size(); ++i )
        if( samples[i] != kFlat )
            text += ( text.empty() ? "" : " " ) + std::to_string( i % kFrameSide ) + ","
                + std::to_string( i / kFrameSide ) + "=" + std::to_string( samples[i] );
    return text;
}

std::string hashOf( const void *data, std::size_t bytes )
{
    const uint8_t *p = static_cast<const uint8_t *>( data );
    uint64_t hash = 0xcbf29ce484222325ull;
    for( std::size_t i = 0; i < bytes; ++i ) hash = ( hash ^ p[i] ) * 0x100000001b3ull;
    char text[17];
    std::snprintf( text, sizeof text, "%08x%08x", static_cast<unsigned>( hash >> 32 ), static_cast<unsigned>( hash ) );
    return text;
}

// R1's route: frame 0 is read, the one prefetch decoder reads frames 1 and 2 (so VIDF is frame 2's header), then frame 1
// is served from the ring. Returns the corrected frame 1.
std::vector<uint16_t> processedPrefetchHit( PanClip &clip )
{
    std::vector<uint16_t> raw( kFrameWords );
    ASSERT_EQ( 0, getMlvRawFrameUint16( clip.video(), 0, raw.data() ) );
    ASSERT_TRUE( mlvWaitForRawUint16PrefetchIdleForTesting( clip.video(), 10000 ) );
    ASSERT_EQ( 2, clip.lastReadFrame() );
    int shift = 0;
    ASSERT_EQ( 0, getMlvRawFrameProcessedUint16( clip.video(), 1, raw.data(), &shift ) );
    ASSERT_EQ( 1, getMlvLastRawUint16PrefetchHit() );
    return raw;
}

// R2's route: frame 0 is read and held, frame 1 is read, then frame 0 is rendered from the held raw at half scale.
std::vector<uint8_t> scaledFromHeldRaw( PanClip &clip )
{
    std::vector<uint16_t> held( kFrameWords );
    std::vector<uint16_t> other( kFrameWords );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( clip.video(), 0, held.data() ) );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( clip.video(), 1, other.data() ) );
    ASSERT_EQ( 1, clip.lastReadFrame() );
    std::vector<uint8_t> out( static_cast<std::size_t>( kFrameWords ) / 4 * 3 );
    ASSERT_EQ( 1, getMlvProcessedFrame8ScaledFromRaw16( clip.video(), 0, held.data(), out.data(), 1, 2 ) );
    return out;
}

// R3's route: frame 0 is decoded, then frame 1 is exported.
std::vector<uint16_t> exportedAfterAnotherDecode( PanClip &clip )
{
    std::vector<uint16_t> raw( kFrameWords );
    ASSERT_EQ( 0, getMlvRawFrameUint16( clip.video(), 0, raw.data() ) );
    ASSERT_EQ( 0, clip.lastReadFrame() );
    const std::vector<uint16_t> samples = clip.exportFrame( 1 );
    ASSERT_EQ( static_cast<std::size_t>( kFrameWords ), samples.size() );
    return samples;
}

} // namespace

TEST(FramePanOffset, R1_PrefetchHitUsesItsOwnFramesOffset)
{
    PrefetchDecoders decoders( 1 );
    PanClip clip( Payload::Lj92, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    const std::vector<uint16_t> frame = processedPrefetchHit( clip );
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
    ASSERT_EQ( std::string(), defects( frame ) );
}

TEST(FramePanOffset, R2_HeldRawFrameUsesItsOwnFramesOffset)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    scaledFromHeldRaw( clip );
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
}

TEST(FramePanOffset, R3_DngExportOfAPackedClipUsesTheExportedFramesOffset)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    const std::vector<uint16_t> samples = exportedAfterAnotherDecode( clip );
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
    ASSERT_EQ( std::string(), defects( samples ) );
}

TEST(FramePanOffset, R3_DngExportOfAnLj92ClipUsesTheExportedFramesOffset)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Lj92, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    const std::vector<uint16_t> samples = exportedAfterAnotherDecode( clip );
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
    ASSERT_EQ( std::string(), defects( samples ) );
}

// The map is found on frame 0 with frame 0's own offset (right on every build); frame 1 must then be repaired at the same
// SENSOR place, which is another place inside the frame.
TEST(FramePanOffset, R4_MapFoundOnOneFrameIsUsedAtTheRightPixelOfTheNext)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    std::vector<uint16_t> raw( kFrameWords );
    int shift = 0;
    ASSERT_EQ( 0, getMlvRawFrameProcessedUint16( clip.video(), 0, raw.data(), &shift ) );
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
    ASSERT_EQ( std::string(), defects( raw ) );

    const std::vector<uint16_t> samples = clip.exportFrame( 1 );
    ASSERT_EQ( static_cast<std::size_t>( kFrameWords ), samples.size() );
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() ); // kept, not searched again
    ASSERT_EQ( std::string(), defects( samples ) );
}

// R5 control: with one crop for the whole clip every route gives the bytes it gave before the repair (the hashes were
// taken from the unrepaired base).
TEST(FramePanOffset, R5_FixedCropOutputsAreUnchanged)
{
    std::string hashes;
    {
        PrefetchDecoders decoders( 1 );
        PanClip clip( Payload::Lj92, kFixedCrop, Content::Ramp );
        ASSERT_TRUE( clip.ok() );
        const std::vector<uint16_t> frame = processedPrefetchHit( clip );
        ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
        hashes += "hit=" + hashOf( frame.data(), frame.size() * 2 );
    }
    PrefetchDecoders decoders( 0 );
    for( const Payload kind : { Payload::Packed, Payload::Lj92 } )
    {
        PanClip clip( kind, kFixedCrop, Content::Ramp );
        ASSERT_TRUE( clip.ok() );
        const std::vector<uint16_t> samples = exportedAfterAnotherDecode( clip );
        ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
        hashes += " dng=" + hashOf( samples.data(), samples.size() * 2 );
    }
    ASSERT_EQ( std::string( "hit=1690ddff724d82cb dng=1690ddff724d82cb dng=1690ddff724d82cb" ), hashes );
}

TEST(FramePanOffset, R5_FixedCropScaledRenderIsUnchanged)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kFixedCrop, Content::Ramp );
    ASSERT_TRUE( clip.ok() );
    const std::vector<uint8_t> rendered = scaledFromHeldRaw( clip );
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
    // A render that is one flat value could not show a difference.
    ASSERT_TRUE( std::set<uint8_t>( rendered.begin(), rendered.end() ).size() > 16 );
#ifdef Q_OS_WIN // floating-point processing: the value is the pinned toolchain's
    ASSERT_EQ( std::string( "ba413abbabc4c9e7" ), hashOf( rendered.data(), rendered.size() ) );
#endif
}

namespace
{

std::string resolvedOffset( mlvObject_t *video, uint64_t frame )
{
    int x = -1;
    int y = -1;
    mlvFramePanOffset( video, frame, &x, &y );
    return std::to_string( x ) + "," + std::to_string( y );
}

std::string recordedOffset( mlvObject_t *video, uint64_t frame )
{
    int x = -1;
    int y = -1;
    if( !mlvRecordedFramePanOffset( video, frame, &x, &y ) ) return "none";
    return std::to_string( x ) + "," + std::to_string( y );
}

// Hides the clip's files, so a resolve that needs one cannot succeed; puts them back even when a row fails.
struct HiddenFiles
{
    explicit HiddenFiles( mlvObject_t *video ) : video( video ), file( video->file ) { video->file = nullptr; }
    ~HiddenFiles() { video->file = file; }
    mlvObject_t *video;
    FILE **file;
};

// Sends a frame's header read to another place of the file; puts the index entry back.
struct MovedHeader
{
    MovedHeader( mlvObject_t *video, int frame, uint64_t place )
        : entry( &video->video_index[frame] ), offset( video->video_index[frame].block_offset )
    {
        entry->block_offset = place;
    }
    ~MovedHeader() { entry->block_offset = offset; }
    frame_index_t *entry;
    uint64_t offset;
};

// The source text without comments (string and character literals are kept).
QString withoutComments( const QString &text )
{
    QString out;
    out.reserve( text.size() );
    const int n = text.size();
    for( int i = 0; i < n; )
    {
        const QChar c = text[i];
        const QChar next = i + 1 < n ? text[i + 1] : QChar();
        if( c == '/' && next == '/' )
            while( i < n && text[i] != '\n' ) ++i;
        else if( c == '/' && next == '*' )
        {
            const int end = text.indexOf( QStringLiteral( "*/" ), i + 2 );
            i = end < 0 ? n : end + 2;
            out += ' ';
        }
        else if( c == '"' || ( c == '\'' && !( i > 0 && text[i - 1].isLetterOrNumber() ) ) )
        {
            const int start = i++;
            while( i < n && text[i] != c && text[i] != '\n' ) i += text[i] == '\\' ? 2 : 1;
            if( i < n ) ++i;
            out += text.mid( start, i - start );
        }
        else
        {
            out += c;
            ++i;
        }
    }
    return out;
}

QString productionSource( const QString &relative )
{
    QFile file( repo_file_path( relative ) );
    return file.open( QIODevice::ReadOnly ) ? withoutComments( QString::fromUtf8( file.readAll() ) ) : QString();
}

} // namespace

// The reader records every header it reads; a recorded offset costs no file access, a missing one is read once.
TEST(FramePanOffset, R5_OffsetIsRecordedByTheReaderAndReadAgainAfterTheRegistryIsRebuilt)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();
    std::vector<uint16_t> raw( kFrameWords );
    for( uint64_t frame = 0; frame < 3; ++frame ) ASSERT_EQ( std::string( "none" ), recordedOffset( video, frame ) );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 1, raw.data() ) );
    ASSERT_EQ( std::string( "24,2" ), recordedOffset( video, 1 ) );
    ASSERT_EQ( std::string( "none" ), recordedOffset( video, 0 ) );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 0, raw.data() ) );
    {
        HiddenFiles hidden( video );
        ASSERT_EQ( std::string( "24,2" ), resolvedOffset( video, 1 ) );
        ASSERT_EQ( std::string( "16,0" ), resolvedOffset( video, 0 ) );
    }

    ASSERT_EQ( 0, mlvFrameHealthInit( video ) );
    ASSERT_EQ( std::string( "none" ), recordedOffset( video, 1 ) );
    ASSERT_EQ( std::string( "24,2" ), resolvedOffset( video, 1 ) ); // VIDF is frame 0's header: this one was read
    ASSERT_EQ( std::string( "24,2" ), recordedOffset( video, 1 ) );
    ASSERT_EQ( 0, clip.lastReadFrame() ); // the resolver does not touch VIDF
    HiddenFiles hidden( video );
    ASSERT_EQ( std::string( "24,2" ), resolvedOffset( video, 1 ) );
}

// What cannot be resolved gets the last-read header's offset, as before the repair, and is never recorded.
TEST(FramePanOffset, R5_AnUnresolvableFrameFallsBackAndRecordsNothing)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();
    std::vector<uint16_t> raw( kFrameWords );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 2, raw.data() ) );

    ASSERT_EQ( std::string( "32,0" ), resolvedOffset( video, LLRP_SOURCE_FRAME_UNKNOWN ) );
    ASSERT_EQ( std::string( "32,0" ), resolvedOffset( video, 3 ) ); // past the end
    {
        MovedHeader unreadable( video, 1, UINT64_C( 1 ) << 30 ); // past the end of the file
        ASSERT_EQ( std::string( "32,0" ), resolvedOffset( video, 1 ) );
        ASSERT_NE( 0, getMlvRawFrameUint16Uncached( video, 1, raw.data() ) );
        ASSERT_EQ( std::string( "none" ), recordedOffset( video, 1 ) );
        ASSERT_EQ( 2, clip.lastReadFrame() );
    }
    const uint32_t frameSize = video->video_index[1].frame_size;
    video->video_index[1].frame_size = 0; // a placeholder of the resilient open
    const std::string placeholder = resolvedOffset( video, 1 );
    video->video_index[1].frame_size = frameSize;
    ASSERT_EQ( std::string( "32,0" ), placeholder );
    ASSERT_EQ( std::string( "none" ), recordedOffset( video, 1 ) );

    ASSERT_EQ( std::string( "24,2" ), resolvedOffset( video, 1 ) ); // readable again: its own offset
}

// A stale index can place a frame's payload right and its header wrong. Bytes that are no VIDF block, and the VIDF block of
// another frame, must not become the frame's offset: the frame keeps what it got before the repair.
TEST(FramePanOffset, R5_BytesThatAreNotTheFramesOwnHeaderAreNotRecorded)
{
    PrefetchDecoders decoders( 0 );
    {
        PanClip clip( Payload::Packed, kFixedCrop );
        ASSERT_TRUE( clip.ok() );
        mlvObject_t *video = clip.video();
        MovedHeader moved( video, 1, video->video_index[1].block_offset - 64 ); // inside frame 0's payload
        const std::vector<uint16_t> samples = exportedAfterAnotherDecode( clip );
        ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
        ASSERT_EQ( std::string(), defects( samples ) );
        ASSERT_EQ( std::string( "none" ), recordedOffset( video, 1 ) );
    }
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();
    std::vector<uint16_t> raw( kFrameWords );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 2, raw.data() ) );
    MovedHeader moved( video, 1, video->video_index[0].block_offset ); // a VIDF block, but frame 0's
    ASSERT_EQ( std::string( "32,0" ), resolvedOffset( video, 1 ) );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 1, raw.data() ) );
    ASSERT_EQ( std::string( "none" ), recordedOffset( video, 1 ) );
}

// The payload is where the leftover header says it is and its block is long enough, so only the frame number and time tell
// the two headers apart.
TEST(FramePanOffset, R5_AnOldHeaderInThePaddingIsNotTheFramesOwn)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kFixedCrop, Content::Flat, true );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();
    ASSERT_EQ( std::string( "16,0" ), resolvedOffset( video, 2 ) ); // a header with padding is still the frame's own
    MovedHeader moved( video, 1, video->video_index[1].frame_offset - sizeof( mlv_vidf_hdr_t ) );
    const std::vector<uint16_t> samples = exportedAfterAnotherDecode( clip );
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
    ASSERT_EQ( std::string(), defects( samples ) );
    ASSERT_EQ( std::string( "none" ), recordedOffset( video, 1 ) );
}

namespace
{

// A header as an earlier recording could have left it in the padding.
mlv_vidf_hdr_t madeUpHeader( uint32_t blockSize, uint32_t frameSpace, uint32_t number, uint64_t time, const Pan &pan )
{
    mlv_vidf_hdr_t header;
    std::memset( &header, 0, sizeof header );
    std::memcpy( header.blockType, "VIDF", 4 );
    header.blockSize = blockSize;
    header.frameSpace = frameSpace;
    header.frameNumber = number;
    header.timestamp = time;
    header.panPosX = pan.x;
    header.panPosY = pan.y;
    return header;
}

// Where frame `frame` of a packed clip starts in clipBytes().
int packedBlockPlace( int frame, bool leftover )
{
    return static_cast<int>( sizeof( mlv_file_hdr_t ) + sizeof( mlv_rawi_hdr_t )
        + frame * ( sizeof( mlv_vidf_hdr_t ) + ( leftover ? 64 : 0 ) + kPackedBytes ) );
}

// What one of the two places that record an offset leaves in an empty registry: the frame reader, or the resolver.
enum class Path { Resolver, Reader };

std::string recordedBy( Path path, mlvObject_t *video, uint64_t frame )
{
    if( mlvFrameHealthInit( video ) != 0 ) return "no registry";
    std::vector<uint16_t> raw( kFrameWords );
    if( path == Path::Reader ) getMlvRawFrameUint16Uncached( video, frame, raw.data() );
    else resolvedOffset( video, frame );
    return recordedOffset( video, frame );
}

// A made-up header and the index entry that points at it.
struct HeaderCase
{
    mlv_vidf_hdr_t header;
    uint32_t frameSize;
    uint64_t placeError; // added to the payload place that the header gives
    uint32_t entryNumber;
    uint64_t entryTime;
    bool own;
};

// Puts every header into one NULL block behind the frames (the walk skips it) and points frame 1's entry at each of them.
// Returns the cases where either path did something else than `own` says.
std::string wrongCases( const std::vector<HeaderCase> &cases )
{
    QByteArray bytes = clipBytes( Payload::Packed, kFixedCrop, Content::Flat, false );
    mlv_hdr_t null;
    std::memset( &null, 0, sizeof null );
    std::memcpy( null.blockType, "NULL", 4 );
    null.blockSize = static_cast<uint32_t>( sizeof null + cases.size() * sizeof( mlv_vidf_hdr_t ) );
    bytes.append( reinterpret_cast<const char *>( &null ), sizeof null );
    const uint64_t first = static_cast<uint64_t>( bytes.size() );
    for( const HeaderCase &c : cases ) bytes.append( reinterpret_cast<const char *>( &c.header ), sizeof c.header );

    PanClip clip( bytes, kFixedCrop.size() );
    if( !clip.ok() ) return "the clip did not open";
    frame_index_t &entry = clip.video()->video_index[1];
    std::string text;
    int wrong = 0;
    for( std::size_t i = 0; i < cases.size(); ++i )
    {
        const HeaderCase &c = cases[i];
        entry.block_offset = first + i * sizeof( mlv_vidf_hdr_t );
        entry.frame_offset = entry.block_offset + sizeof( mlv_vidf_hdr_t ) + c.header.frameSpace + c.placeError;
        entry.frame_size = c.frameSize;
        entry.frame_number = c.entryNumber;
        entry.frame_time = c.entryTime;
        const std::string want = c.own ? std::to_string( c.header.panPosX ) + "," + std::to_string( c.header.panPosY )
                                       : std::string( "none" );
        for( const Path path : { Path::Resolver, Path::Reader } )
        {
            const std::string got = recordedBy( path, clip.video(), 1 );
            if( got == want || ++wrong > 4 ) continue;
            text += ( path == Path::Reader ? "reader" : "resolver" ) + std::string( " case " ) + std::to_string( i ) + " block="
                + std::to_string( c.header.blockSize ) + " space=" + std::to_string( c.header.frameSpace ) + " size="
                + std::to_string( c.frameSize ) + " want=" + want + " got=" + got + "; ";
        }
    }
    return wrong ? std::to_string( wrong ) + " wrong: " + text : text;
}

// The oracle takes the parts away from the block one by one, so it has no sum that could wrap.
bool blockHolds( uint32_t blockSize, uint32_t frameSpace, uint32_t frameSize )
{
    uint32_t left = blockSize;
    for( const uint32_t part : { static_cast<uint32_t>( sizeof( mlv_vidf_hdr_t ) ), frameSpace, frameSize } )
    {
        if( left < part ) return false;
        left -= part;
    }
    return true;
}

} // namespace

// A header in the padding right before the payload that carries the frame's own number and time, but whose block ends
// before the payload begins. Frame 0 puts the cold pixel into the map; frame 1 must be repaired at 36,38.
TEST(FramePanOffset, R5_APaddingHeaderTooShortForThePayloadIsNotTheFramesOwn)
{
    PrefetchDecoders decoders( 0 );
    const std::vector<Pan> pans = { { 24, 2 }, { 24, 2 } };
    QByteArray bytes = clipBytes( Payload::Packed, pans, Content::Flat, true );
    const int payload = packedBlockPlace( 1, true ) + static_cast<int>( sizeof( mlv_vidf_hdr_t ) ) + 64;
    const mlv_vidf_hdr_t old = madeUpHeader( sizeof( mlv_vidf_hdr_t ), 0, 1, 42000, { 16, 0 } );
    std::memcpy( bytes.data() + payload - sizeof old, &old, sizeof old );
    std::string got;
    for( const Path path : { Path::Resolver, Path::Reader } )
    {
        PanClip clip( bytes, pans.size() );
        ASSERT_TRUE( clip.ok() );
        mlvObject_t *video = clip.video();
        ASSERT_EQ( static_cast<uint64_t>( payload ), static_cast<uint64_t>( video->video_index[1].frame_offset ) );
        MovedHeader moved( video, 1, static_cast<uint64_t>( payload ) - sizeof old );
        std::vector<uint16_t> raw( kFrameWords );
        int shift = 0;
        if( path == Path::Reader ) ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 1, raw.data() ) );
        ASSERT_EQ( 0, getMlvRawFrameProcessedUint16( video, 0, raw.data(), &shift ) );
        ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
        const std::vector<uint16_t> samples = clip.exportFrame( 1 );
        ASSERT_EQ( static_cast<std::size_t>( kFrameWords ), samples.size() );
        got += ( path == Path::Reader ? "reader: " : "resolver: " ) + recordedOffset( video, 1 ) + " [" + defects( samples ) + "] ";
    }
    ASSERT_EQ( std::string( "resolver: none [] reader: none [] " ), got );
}

// Made-up block, padding and payload sizes, up to the largest 32-bit values and around every sum that wraps in 32 bits.
// Everything else in the header fits the index entry, so only the sizes decide.
TEST(FramePanOffset, R5_AHeaderIsRecordedOnlyWhenItsBlockHoldsThePayload)
{
    PrefetchDecoders decoders( 0 );
    std::vector<HeaderCase> cases;
    int holding = 0;
    const auto add = [&]( uint32_t blockSize, uint32_t frameSpace, uint32_t frameSize ) {
        const uint16_t i = static_cast<uint16_t>( cases.size() );
        const bool own = blockHolds( blockSize, frameSpace, frameSize );
        holding += own;
        cases.push_back( { madeUpHeader( blockSize, frameSpace, 1, 42000, { static_cast<uint16_t>( i + 1 ), i } ), frameSize, 0,
                           1, 42000, own } );
    };
    for( const uint32_t space : { 0u, 1u, 64u, 0x7fffffffu, 0x80000000u, 0xffffffdfu, 0xffffffe0u, 0xffffffffu } )
        for( const uint32_t size : { 1u, 64u, static_cast<uint32_t>( kPackedBytes ), 0x7fffffffu, 0x80000000u, 0xffffffdfu,
                                     0xffffffe0u, 0xffffffffu } )
        {
            const uint32_t sum = static_cast<uint32_t>( sizeof( mlv_vidf_hdr_t ) ) + space + size; // may wrap, on purpose
            for( const uint32_t block : { sum - 1, sum, sum + 1, 0u, 31u, 32u, 32u + space, size, 0xffffffffu } )
                add( block, space, size );
        }
    uint64_t state = 1233;
    const auto next = [&]() { // splitmix64, cut to a random number of bits
        state += 0x9e3779b97f4a7c15ull;
        uint64_t z = ( state ^ ( state >> 30 ) ) * 0xbf58476d1ce4e5b9ull;
        z = ( z ^ ( z >> 27 ) ) * 0x94d049bb133111ebull;
        z ^= z >> 31;
        return static_cast<uint32_t>( z >> 32 ) >> ( z & 31 );
    };
    for( int i = 0; i < 400; ++i )
    {
        const uint32_t space = next();
        const uint32_t size = next() | 1u; // 0 is a placeholder entry, which is never read
        add( i % 2 ? next() : 32u + space + size + next() % 5 - 2, space, size );
    }
    ASSERT_TRUE( holding > 150 && holding < static_cast<int>( cases.size() ) - 150 ); // both answers are tested
    ASSERT_EQ( std::string(), wrongCases( cases ) );
}

// Each check alone refuses a header that passes all the others.
TEST(FramePanOffset, R5_EveryCheckOfAHeaderRefusesAlone)
{
    PrefetchDecoders decoders( 0 );
    const uint32_t size = static_cast<uint32_t>( kPackedBytes );
    std::vector<HeaderCase> cases;
    for( const uint32_t space : { 0u, 64u } )
    {
        const HeaderCase own = { madeUpHeader( 32 + space + size, space, 1, 42000, { 48, 6 } ), size, 0, 1, 42000, true };
        cases.push_back( own );
        for( int check = 0; check < 8; ++check )
        {
            HeaderCase c = own;
            c.own = false;
            switch( check )
            {
            case 0: c.header.blockType[3] = 'X'; break;
            case 1: c.placeError = 1; break;
            case 2: c.placeError = ~UINT64_C( 0 ); break; // one byte earlier
            case 3: c.header.blockSize -= 1; break;
            case 4: c.header.frameNumber = 0; break;
            case 5: c.header.frameNumber = 2; break;
            case 6: c.header.timestamp -= 1; break;
            case 7: c.header.timestamp += UINT64_C( 1 ) << 32; break;
            }
            cases.push_back( c );
        }
    }
    ASSERT_EQ( std::string(), wrongCases( cases ) );
}

// No frame of an undamaged clip is refused: the walk makes the entry's size from the same header.
TEST(FramePanOffset, R5_EveryFrameOfAnUndamagedClipIsRecordedOnBothPaths)
{
    PrefetchDecoders decoders( 0 );
    std::string got;
    for( const Payload kind : { Payload::Packed, Payload::Lj92 } )
        for( const bool padding : { false, true } )
        {
            PanClip clip( kind, kMovingCrop, Content::Flat, padding );
            ASSERT_TRUE( clip.ok() );
            for( const Path path : { Path::Resolver, Path::Reader } )
            {
                for( uint64_t frame = 0; frame < 3; ++frame ) got += recordedBy( path, clip.video(), frame ) + " ";
                got += "| ";
            }
        }
    std::string want;
    for( int i = 0; i < 8; ++i ) want += "16,0 24,2 32,0 | ";
    ASSERT_EQ( want, got );
}

// The one real frame that the block check refuses: its blockSize was damaged and pointed into its payload, and the walk
// repaired the entry's size. It decodes, and it gets the last-read header's offset, as before the repair of this card.
TEST(FramePanOffset, R5_AFrameWhoseBlockSizeWasDamagedIsNotRecorded)
{
    PrefetchDecoders decoders( 0 );
    QByteArray bytes = clipBytes( Payload::Packed, kMovingCrop, Content::Flat, false );
    const uint32_t damaged = static_cast<uint32_t>( sizeof( mlv_vidf_hdr_t ) ) + 100;
    std::memcpy( bytes.data() + packedBlockPlace( 1, false ) + offsetof( mlv_vidf_hdr_t, blockSize ), &damaged, sizeof damaged );
    PanClip clip( bytes, kMovingCrop.size() );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();
    ASSERT_EQ( kPackedBytes, static_cast<std::size_t>( video->video_index[1].frame_size ) );
    for( const Path path : { Path::Resolver, Path::Reader } )
        ASSERT_EQ( std::string( "16,0 none 32,0" ), recordedBy( path, video, 0 ) + " " + recordedBy( path, video, 1 ) + " "
                                                        + recordedBy( path, video, 2 ) );
    std::vector<uint16_t> raw( kFrameWords );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 1, raw.data() ) );
    ASSERT_EQ( std::string( "24,2" ), resolvedOffset( video, 1 ) ); // its own header was the last one read
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 2, raw.data() ) );
    ASSERT_EQ( std::string( "32,0" ), resolvedOffset( video, 1 ) );
}

// The internal dark frame is read from the clip's own FILE, which the resolver may seek: its read waits for the file lock.
TEST(FramePanOffset, R5_TheInternalDarkFrameIsReadUnderTheFileLock)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kFixedCrop );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();
    std::memcpy( video->DARK.blockType, "DARK", 4 );
    video->DARK.blockSize = static_cast<uint32_t>( sizeof( mlv_dark_hdr_t ) + kPackedBytes );
    video->DARK.xRes = kFrameSide;
    video->DARK.yRes = kFrameSide;
    video->DARK.bits_per_pixel = kBitdepth;
    video->dark_frame_offset = video->video_index[1].frame_offset; // any packed picture will do
    video->llrawproc->dark_frame = 2;                              // DF_INT (darkframe.h)
    std::atomic<bool> loaded( false );
    int status = -1;
    pthread_mutex_lock( video->main_file_mutex );
    std::thread loader( [&]() { status = df_init( video ); loaded = true; } );
    std::this_thread::sleep_for( std::chrono::milliseconds( 200 ) );
    const bool loadedWithoutTheLock = loaded;
    pthread_mutex_unlock( video->main_file_mutex );
    loader.join();
    ASSERT_TRUE( !loadedWithoutTheLock );
    ASSERT_EQ( 0, status );
}

// A resolver that waited for the file while another reader recorded the frame uses that entry and does not read again. The
// recorded value here is not the file's, so a second read would show.
TEST(FramePanOffset, R5_AnOffsetRecordedWhileWaitingForTheFileIsNotReadAgain)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();
    std::string resolved;
    pthread_mutex_lock( video->main_file_mutex );
    std::thread waiter( [&]() { resolved = resolvedOffset( video, 1 ); } );
    std::this_thread::sleep_for( std::chrono::milliseconds( 200 ) ); // too short only makes the row pass without the wait
    mlvRecordFramePanOffset( video, 1, 96, 8 );
    pthread_mutex_unlock( video->main_file_mutex );
    waiter.join();
    ASSERT_EQ( std::string( "96,8" ), resolved );
    ASSERT_EQ( std::string( "96,8" ), recordedOffset( video, 1 ) );
}

// MCRAW and CinemaDNG-folder clips have no VIDF block: 0,0, whatever VIDF holds, with no file to open.
TEST(FramePanOffset, R5_ContainersWithoutVidfBlocksResolveToZeroWithoutAFile)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();
    std::vector<uint16_t> raw( kFrameWords );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 2, raw.data() ) );
    const uint16_t videoClass = video->MLVI.videoClass;
    std::string got;
    {
        HiddenFiles hidden( video );
        for( const uint16_t container : { uint16_t( MLV_VIDEO_CLASS_FLAG_MCRAW ), uint16_t( MLV_VIDEO_CLASS_FLAG_DNGSEQ ) } )
        {
            video->MLVI.videoClass = static_cast<uint16_t>( videoClass | container );
            got += resolvedOffset( video, 0 ) + " ";
        }
        video->MLVI.videoClass = videoClass;
    }
    ASSERT_EQ( std::string( "0,0 0,0 " ), got );
}

// The playback worker's case: the slot holds frame 0 while another frame was read (and asked for) since. Each entry point
// must use the frame it is told the samples came from.
TEST(FramePanOffset, R5_EveryEntryPointUsesTheSourceFrameItIsGiven)
{
    PrefetchDecoders decoders( 0 );
    for( int entry = 0; entry < 5; ++entry )
    {
        PanClip clip( Payload::Packed, kMovingCrop );
        ASSERT_TRUE( clip.ok() );
        mlvObject_t *video = clip.video();
        std::vector<uint16_t> held( kFrameWords );
        std::vector<uint16_t> other( kFrameWords );
        ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 0, held.data() ) );
        ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 1, other.data() ) );
        const std::size_t bytes = held.size() * sizeof( uint16_t );
        llrawprocWorkerState_t worker;
        llrpInitWorkerState( &worker );
        switch( entry )
        {
        case 0: applyLLRawProcObjectForFrame( video, held.data(), bytes, 0 ); break;
        case 1: applyLLRawProcObjectWorkerForFrame( video, held.data(), bytes, &worker, 0, 0 ); break;
        case 2: applyLLRawProcObjectPreDualIsoFixesForFrame( video, held.data(), bytes, 0 ); break;
        case 3: applyLLRawProcObjectWorkerIsolatedAnalysisForFrame( video, held.data(), bytes, &worker, 0, 0 ); break;
        case 4: applyLLRawProcObjectWorkerIsolatedAnalysisWithChromaSmoothForFrame( video, held.data(), bytes, &worker, 0,
                                                                                   0, 0 ); break;
        }
        llrpFreeWorkerState( &worker );
        ASSERT_EQ( std::to_string( entry ) + " " + kColdSensorPlace, std::to_string( entry ) + " " + clip.badPixels() );
        ASSERT_EQ( std::string(), defects( held ) );
    }
}

// The reduced dual-ISO recon runs the full-resolution fixes itself: the plan carries the source frame to them.
TEST(FramePanOffset, R5_ReducedPlanCarriesTheSourceFrame)
{
    PrefetchDecoders decoders( 0 );
    PanClip clip( Payload::Packed, kMovingCrop );
    ASSERT_TRUE( clip.ok() );
    mlvObject_t *video = clip.video();

    mlvDualIsoPreviewScaleRecon_t plan;
    std::memset( &plan, 0xff, sizeof plan );
    ASSERT_EQ( 0, mlvDualIsoPreviewScaleReconPlan( video, 2, &plan ) );
    ASSERT_EQ( 0, plan.hasSourceFrame );
    std::memset( &plan, 0xff, sizeof plan );
    ASSERT_EQ( 0, mlvDualIsoGpuPreviewScaleReconPlan( video, 2, 1, &plan ) );
    ASSERT_EQ( 0, plan.hasSourceFrame );

    std::vector<uint16_t> held( kFrameWords );
    std::vector<uint16_t> other( kFrameWords );
    std::vector<uint16_t> reduced( kFrameWords / 4 );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 0, held.data() ) );
    ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, 1, other.data() ) );
    std::memset( &plan, 0, sizeof plan );
    plan.scale = 2;
    plan.fullWidth = kFrameSide;
    plan.fullHeight = kFrameSide;
    plan.sourceHeight = kFrameSide;
    plan.reducedWidth = kFrameSide / 2;
    plan.reducedHeight = kFrameSide / 2;
    plan.fullResFixes = 1;
    plan.phaseTentShrink = 1;
    plan.hasSourceFrame = 1;
    plan.sourceFrame = 0;
    llrawprocWorkerState_t worker;
    llrpInitWorkerState( &worker );
    const int shrunk = mlvDualIsoPreviewScaleReconShrink( video, &plan, held.data(), reduced.data(), &worker, 1,
                                                          nullptr, nullptr );
    llrpFreeWorkerState( &worker );
    ASSERT_EQ( 2, shrunk ); // shrunk, and the fixes ran on the full-resolution frame
    ASSERT_EQ( std::string( kColdSensorPlace ), clip.badPixels() );
    ASSERT_EQ( std::string(), defects( held ) );
}

// Source row: no product file corrects a frame without naming it, and the render thread names the frame its slot HOLDS
// (slot.rawImage16SourceFrame), not the frame that was asked for.
TEST(FramePanOffset, R5_ProductCodeAlwaysNamesTheSourceFrame)
{
    const QRegularExpression oldName( QStringLiteral(
        "\\bapplyLLRawProcObject(WorkerIsolatedAnalysisWithChromaSmooth|WorkerIsolatedAnalysis|Worker|PreDualIsoFixes)?\\s*\\(" ) );
    const QRegularExpression newName( QStringLiteral( "\\bapplyLLRawProcObject\\w*ForFrame\\s*\\(" ) );
    const QRegularExpression reducedRun( QStringLiteral( "\\bmlvDualIso(Gpu)?PreviewScaleReconRun\\s*\\(" ) );
    int newNameFiles = 0;
    int reducedRunFiles = 0;
    std::string offenders;
    for( const char *tree : { "src", "platform" } )
    {
        const QString root = repo_file_path( QString::fromLatin1( tree ) );
        QDirIterator files( root, { "*.c", "*.cc", "*.cpp", "*.h", "*.hpp", "*.inc", "*.mm" }, QDir::Files,
                            QDirIterator::Subdirectories );
        while( files.hasNext() )
        {
            const QString path = files.next();
            const QString name = files.fileName();
            if( name == QStringLiteral( "llrawproc.c" ) || name == QStringLiteral( "llrawproc.h" ) ) continue;
            QFile file( path );
            ASSERT_TRUE( file.open( QIODevice::ReadOnly ) );
            const QByteArray bytes = file.readAll();
            if( !bytes.contains( "applyLLRawProcObject" ) && !bytes.contains( "PreviewScaleReconRun" )
                && !bytes.contains( "LLRP_SOURCE_FRAME_UNKNOWN" ) ) continue;
            const QString text = withoutComments( QString::fromUtf8( bytes ) );
            if( text.contains( oldName ) ) offenders += name.toStdString() + ": old entry point; ";
            if( text.contains( newName ) ) ++newNameFiles;
            if( name == QStringLiteral( "video_mlv.c" ) || name == QStringLiteral( "video_mlv.h" ) ) continue;
            if( text.contains( QStringLiteral( "LLRP_SOURCE_FRAME_UNKNOWN" ) ) )
                offenders += name.toStdString() + ": unknown source frame; ";
            const int runs = static_cast<int>( text.count( reducedRun ) );
            if( runs ) ++reducedRunFiles;
            if( runs != text.count( QStringLiteral( "hasSourceFrame = 1;" ) )
                || runs != text.count( QStringLiteral( ".sourceFrame = " ) ) ) // one assignment per run, none after it
                offenders += name.toStdString() + ": reduced recon run without a source frame; ";
        }
    }
    ASSERT_EQ( std::string(), offenders );
    ASSERT_EQ( 4, newNameFiles );    // video_mlv.c, dng.c, RenderFrameThread.cpp, PlaybackReconWarmRun.h
    ASSERT_EQ( 3, reducedRunFiles ); // RenderFrameThread.cpp, PlaybackReconWarmRun.h, Debayered16ReconReusePolicy.h

    // video_mlv.c names "unknown" once, for a reduced plan whose caller set no source frame.
    const QString engine = productionSource( QStringLiteral( "src/mlv/video_mlv.c" ) );
    ASSERT_EQ( 1, engine.count( QStringLiteral( "LLRP_SOURCE_FRAME_UNKNOWN" ) ) );
    ASSERT_TRUE( engine.contains( QStringLiteral(
        "plan->hasSourceFrame ? plan->sourceFrame : LLRP_SOURCE_FRAME_UNKNOWN" ) ) );

    const QString render = productionSource( QStringLiteral( "platform/qt/RenderFrameThread.cpp" ) ).simplified();
    ASSERT_TRUE( render.contains( QStringLiteral( "gpuPlan.sourceFrame = slot.rawImage16SourceFrame;" ) ) );
    ASSERT_TRUE( render.contains( QStringLiteral( "reducedPlan.sourceFrame = slot.rawImage16SourceFrame;" ) ) );
    ASSERT_TRUE( render.contains( QStringLiteral(
        "applyLLRawProcObjectWorkerForFrame( m_pMlvObject, slot.rawImage16.data(), rawPixelCount * sizeof(uint16_t),"
        " workerState, 0, slot.rawImage16SourceFrame );" ) ) );

    // The two helpers decode the frame themselves and name that frame.
    const QString warm = productionSource( QStringLiteral( "platform/qt/PlaybackReconWarmRun.h" ) ).simplified();
    ASSERT_TRUE( warm.contains( QStringLiteral( "plan.sourceFrame = frame;" ) ) );
    ASSERT_TRUE( warm.contains( QStringLiteral(
        "applyLLRawProcObjectWorkerForFrame( video, raw.data(), words * sizeof( uint16_t ), worker, 0, frame );" ) ) );
    const QString reuse = productionSource( QStringLiteral( "platform/qt/Debayered16ReconReusePolicy.h" ) ).simplified();
    ASSERT_TRUE( reuse.contains( QStringLiteral( "plan.sourceFrame = frameNumber;" ) ) );
}
