// PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: the one helper that builds damaged clips at runtime (LJ92 copy, then damage).
// The source is tests/fixtures/clips/large_dual_iso.mlv; nothing binary is committed and every file lives in a
// QTemporaryDir that is removed with the Workspace. Generated copies use the neutral extension ".lj92bin" (openMlvClip
// does not look at the extension; the .MAPP sidecar replaces it).
#ifndef MLV_APP_CORRUPT_CLIP_FIXTURE_H
#define MLV_APP_CORRUPT_CLIP_FIXTURE_H

#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"

#include <QByteArray>
#include <QString>
#include <QTemporaryDir>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace corrupt_clip
{

enum class Damage
{
    C1_SoiOverwritten,          // SOI and header bytes of frame k's payload overwritten: lj92_open fails
    C2_EntropyZeroed,           // the second half of frame k's entropy data zeroed
    C3_SizePastEof,             // VIDF k's blockSize set past EOF
    C4_ShrunkWithPlantedMagic,  // VIDF k's blockSize shrunk into its payload, plus a planted "VIDF" further on
    C5_HeaderZeroed,            // VIDF k's 16-byte block header zeroed (blockSize 0)
    C6a_TruncatedMidPayload,    // file cut in the middle of frame k's payload
    C6b_TruncatedMidHeader,     // file cut in the middle of frame k's block header
    C7_SizeBelowHeader          // VIDF k's blockSize below sizeof(vidf) + frameSpace (frame_size underflow)
};

inline const char *damageName( Damage d )
{
    switch( d )
    {
    case Damage::C1_SoiOverwritten: return "C1";
    case Damage::C2_EntropyZeroed: return "C2";
    case Damage::C3_SizePastEof: return "C3";
    case Damage::C4_ShrunkWithPlantedMagic: return "C4";
    case Damage::C5_HeaderZeroed: return "C5";
    case Damage::C6a_TruncatedMidPayload: return "C6a";
    case Damage::C6b_TruncatedMidHeader: return "C6b";
    case Damage::C7_SizeBelowHeader: return "C7";
    }
    return "?";
}

static const char *const kExt = ".lj92bin";

// The planted header's frame number, so a test can prove it never reached the index.
static const uint32_t kPlantedFrameNumber = 0x00C0FFEEu;

// R7 pins, printed by R7_CleanClipsIndexAndHashAsBefore at 37aa191669420b2ae69ac0d4826c4ece934d4668.
static const uint64_t kPinSourceIndex = 0x6cbf33dc9f774d21ull;
static const uint64_t kPinLj92Index = 0x030744e249059b93ull;
static const uint64_t kPinLj92SourceHashes = 0x44b6b5dffe66ff36ull;
static const uint64_t kPinDecompressedIndex = 0x1af00d0f4ded7267ull;
static const uint64_t kPinDecompressedSourceHashes = 0xded4368572ddafc7ull;

struct VidfLoc
{
    uint64_t block = 0;
    uint32_t blockSize = 0;
    uint32_t frameSpace = 0;
    uint32_t frameNumber = 0;
    uint64_t timestamp = 0;
    uint64_t payload = 0;
    uint32_t payloadSize = 0;
};

inline uint32_t rd32( const std::vector<uint8_t> &b, uint64_t at )
{
    uint32_t v = 0;
    std::memcpy( &v, b.data() + at, 4 );
    return v;
}

inline uint64_t rd64( const std::vector<uint8_t> &b, uint64_t at )
{
    uint64_t v = 0;
    std::memcpy( &v, b.data() + at, 8 );
    return v;
}

inline void wr32( std::vector<uint8_t> *b, uint64_t at, uint32_t v ) { std::memcpy( b->data() + at, &v, 4 ); }
inline void wr64( std::vector<uint8_t> *b, uint64_t at, uint64_t v ) { std::memcpy( b->data() + at, &v, 8 ); }

inline bool readFile( const std::string &path, std::vector<uint8_t> *out )
{
    FILE *f = std::fopen( path.c_str(), "rb" );
    if( !f ) return false;
    std::fseek( f, 0, SEEK_END );
    const long size = std::ftell( f );
    std::fseek( f, 0, SEEK_SET );
    out->assign( size > 0 ? (size_t)size : 0u, 0 );
    const bool ok = size > 0 && std::fread( out->data(), 1, out->size(), f ) == out->size();
    std::fclose( f );
    return ok;
}

inline bool writeFile( const std::string &path, const std::vector<uint8_t> &bytes, size_t length )
{
    FILE *f = std::fopen( path.c_str(), "wb" );
    if( !f ) return false;
    const bool ok = std::fwrite( bytes.data(), 1, length, f ) == length;
    std::fclose( f );
    return ok;
}

// Walks a CLEAN file block by block and lists its VIDF blocks in file order.
inline std::vector<VidfLoc> walkVidf( const std::vector<uint8_t> &b )
{
    std::vector<VidfLoc> out;
    uint64_t pos = 0;
    while( pos + 16 <= b.size() )
    {
        const uint32_t size = rd32( b, pos + 4 );
        if( size < 16 || pos + size > b.size() ) break;
        if( std::memcmp( b.data() + pos, "VIDF", 4 ) == 0 && size >= 32 )
        {
            VidfLoc v;
            v.block = pos;
            v.blockSize = size;
            v.timestamp = rd64( b, pos + 8 );
            v.frameNumber = rd32( b, pos + 16 );
            v.frameSpace = rd32( b, pos + 28 );
            v.payload = pos + 32 + v.frameSpace;
            v.payloadSize = size - 32 - v.frameSpace;
            out.push_back( v );
        }
        pos += size;
    }
    return out;
}

inline uint64_t fnv( uint64_t h, const void *data, size_t n )
{
    const uint8_t *p = (const uint8_t *)data;
    for( size_t i = 0; i < n; ++i )
    {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static const uint64_t kFnvBasis = 0xcbf29ce484222325ull;

// The decoded raw frame's hash (0 = decoded; the decoder's status otherwise).
inline int decodedHash( mlvObject_t *video, uint64_t frame, uint64_t *hash )
{
    std::vector<uint16_t> raw( (size_t)video->RAWI.xRes * (size_t)video->RAWI.yRes );
    const int status = getMlvRawFrameUint16Uncached( video, frame, raw.data() );
    *hash = fnv( kFnvBasis, raw.data(), raw.size() * sizeof( uint16_t ) );
    return status;
}

// Exports `src` (open) with saveMlvHeaders/saveMlvAVFrame in `mode` to `path`.
inline bool exportCopy( mlvObject_t *src, const std::string &path, int mode )
{
    FILE *f = std::fopen( path.c_str(), "wb" );
    if( !f ) return false;
    char error[1024] = { 0 };
    const uint32_t frames = (uint32_t)getMlvFrames( src );
    bool ok = saveMlvHeaders( src, f, 0, mode, 0, frames - 1, "corrupt-frame-test", error ) == 0;
    for( uint32_t i = 0; ok && i < frames; ++i )
    {
        ok = saveMlvAVFrame( src, f, 0, mode, 0, frames - 1, i, nullptr, error ) == 0;
    }
    std::fclose( f );
    if( !ok ) std::fprintf( stderr, "corrupt_clip export failed: %s\n", error );
    return ok;
}

inline QString sourceFixturePath()
{
    return repo_file_path( QStringLiteral( "tests/fixtures/clips/large_dual_iso.mlv" ) );
}

class Workspace
{
public:
    Workspace()
    {
        if( !m_dir.isValid() ) return;
        MlvPipelineFixture source;
        QString error;
        if( !source.openClipFile( sourceFixturePath(), &error ) ) return;
        mlvObject_t *video = source.video();
        m_lj92Mode = isMlvCompressed( video ) ? MLV_FAST_PASS : MLV_LJ92;
        m_clean = path( "clean_lj92" );
        if( !exportCopy( video, m_clean, m_lj92Mode ) ) return;
        if( !readFile( m_clean, &m_cleanBytes ) ) return;
        m_vidfs = walkVidf( m_cleanBytes );
        if( m_vidfs.size() != getMlvFrames( video ) ) return;

        MlvPipelineFixture clean;
        if( !clean.openClipFile( QString::fromStdString( m_clean ), &error ) ) return;
        for( uint64_t i = 0; i < getMlvFrames( clean.video() ); ++i )
        {
            uint64_t h = 0;
            if( decodedHash( clean.video(), i, &h ) != 0 ) return;
            m_hashes.push_back( h );
        }
        m_ready = true;
    }

    bool ready() const { return m_ready; }
    const std::vector<uint64_t> &cleanHashes() const { return m_hashes; }
    const std::vector<VidfLoc> &vidfs() const { return m_vidfs; }
    const std::string &cleanPath() const { return m_clean; }
    uint64_t plantedMagicOffset() const { return m_planted; }
    // A file in the workspace: `stem` plus the neutral clip extension.
    std::string path( const char *stem ) const
    {
        return ( m_dir.path() + QLatin1Char( '/' ) + QLatin1String( stem ) + QLatin1String( kExt ) ).toStdString();
    }
    // The .MAPP sidecar openMlvClip reads and writes for `clipPath`.
    static std::string mappPath( const std::string &clipPath )
    {
        const size_t dot = clipPath.rfind( '.' );
        return clipPath.substr( 0, dot ) + ".MAPP";
    }

    // Writes the clean LJ92 copy with `cls` applied to frame k (file order) and returns its path ("" on failure).
    std::string build( Damage cls, uint64_t k ) { return buildMany( cls, std::vector<uint64_t>{ k }, nullptr ); }

    std::string buildMany( Damage cls, const std::vector<uint64_t> &ks, const char *stemOverride )
    {
        std::vector<uint8_t> b = m_cleanBytes;
        size_t length = b.size();
        for( uint64_t k : ks )
        {
            if( k >= m_vidfs.size() ) return std::string();
            const VidfLoc v = m_vidfs[k];
            switch( cls )
            {
            case Damage::C1_SoiOverwritten:
                std::memset( b.data() + v.payload, 0x5A, 32 );
                break;
            case Damage::C2_EntropyZeroed:
                std::memset( b.data() + v.payload + v.payloadSize / 2, 0, v.payloadSize - v.payloadSize / 2 );
                break;
            case Damage::C3_SizePastEof:
                wr32( &b, v.block + 4, 0x7FFFFFF0u );
                break;
            case Damage::C4_ShrunkWithPlantedMagic:
            {
                wr32( &b, v.block + 4, 32u + v.frameSpace + v.payloadSize / 4 );
                // A plausible VIDF header past the shrunk end, inside the same payload: its size stays in the file but
                // lands mid-payload of the next frame, so the chain check must refuse it.
                m_planted = ( v.payload + v.payloadSize / 2 ) & ~(uint64_t)3;
                std::memcpy( b.data() + m_planted, "VIDF", 4 );
                wr32( &b, m_planted + 4, v.blockSize );
                wr64( &b, m_planted + 8, v.timestamp + 1 );
                wr32( &b, m_planted + 16, kPlantedFrameNumber );
                wr32( &b, m_planted + 20, 0 );
                wr32( &b, m_planted + 24, 0 );
                wr32( &b, m_planted + 28, 0 );
                break;
            }
            case Damage::C5_HeaderZeroed:
                std::memset( b.data() + v.block, 0, 16 );
                break;
            case Damage::C6a_TruncatedMidPayload:
                length = (size_t)( v.payload + v.payloadSize / 2 );
                break;
            case Damage::C6b_TruncatedMidHeader:
                length = (size_t)( v.block + 10 );
                break;
            case Damage::C7_SizeBelowHeader:
                wr32( &b, v.block + 4, 20u );
                break;
            }
        }
        char stem[96];
        if( stemOverride )
            std::snprintf( stem, sizeof stem, "%s", stemOverride );
        else
            std::snprintf( stem, sizeof stem, "%s_k%llu", damageName( cls ),
                           (unsigned long long)( ks.empty() ? 0u : ks.front() ) );   // pass-2 advisory A8
        const std::string out = path( stem );
        if( !writeFile( out, b, length ) ) return std::string();
        return out;
    }

    // r2: the clean LJ92 copy with any byte edit `mutate` makes (given the clean VIDF list), written as `stem`.
    template <typename Mutate>
    std::string buildCustom( const char *stem, Mutate mutate )
    {
        std::vector<uint8_t> b = m_cleanBytes;
        mutate( &b, m_vidfs );
        const std::string out = path( stem );
        if( !writeFile( out, b, b.size() ) ) return std::string();
        return out;
    }

    int lj92Mode() const { return m_lj92Mode; }

private:
    QTemporaryDir m_dir;
    std::string m_clean;
    std::vector<uint8_t> m_cleanBytes;
    std::vector<VidfLoc> m_vidfs;
    std::vector<uint64_t> m_hashes;
    uint64_t m_planted = ~0ull;
    int m_lj92Mode = MLV_LJ92;
    bool m_ready = false;
};

struct CleanPins
{
    uint64_t sourceIndex = 0;
    uint64_t lj92Index = 0;
    uint64_t lj92SourceHashes = 0;
    uint64_t decompressedIndex = 0;
    uint64_t decompressedSourceHashes = 0;
    uint64_t sourceFrames = 0;
    uint64_t lj92Frames = 0;
    uint64_t decompressedFrames = 0;
};

// Every index field. `relative` subtracts the first entry's offsets (an exported copy's header length is not pinned).
inline uint64_t indexDigest( mlvObject_t *video, bool relative )
{
    uint64_t h = kFnvBasis;
    const uint64_t frames = getMlvFrames( video );
    const uint64_t frameBase = relative && frames ? video->video_index[0].frame_offset : 0;
    const uint64_t blockBase = relative && frames ? video->video_index[0].block_offset : 0;
    for( uint64_t i = 0; i < frames; ++i )
    {
        const frame_index_t &e = video->video_index[i];
        const uint64_t fields[7] = { e.frame_type, e.chunk_num, e.frame_number, e.frame_size,
                                     e.frame_offset - frameBase, e.frame_time, e.block_offset - blockBase };
        h = fnv( h, fields, sizeof fields );
    }
    return h;
}

inline bool sourceHashDigest( mlvObject_t *video, uint64_t *out )
{
    uint64_t h = kFnvBasis;
    for( uint64_t i = 0; i < getMlvFrames( video ); ++i )
    {
        uint64_t s = 0;
        if( getMlvFrameSourceHash64( video, i, &s ) != 0 ) return false;
        h = fnv( h, &s, sizeof s );
    }
    *out = h;
    return true;
}

inline bool computeCleanPins( Workspace *ws, CleanPins *pins )
{
    QString error;
    MlvPipelineFixture source;
    if( !source.openClipFile( sourceFixturePath(), &error ) ) return false;
    pins->sourceFrames = getMlvFrames( source.video() );
    pins->sourceIndex = indexDigest( source.video(), false );

    MlvPipelineFixture lj92;
    if( !lj92.openClipFile( QString::fromStdString( ws->cleanPath() ), &error ) ) return false;
    pins->lj92Frames = getMlvFrames( lj92.video() );
    pins->lj92Index = indexDigest( lj92.video(), true );
    if( !sourceHashDigest( lj92.video(), &pins->lj92SourceHashes ) ) return false;

    const std::string decompressed = ws->path( "clean_decompressed" );
    if( !exportCopy( source.video(), decompressed, isMlvCompressed( source.video() ) ? MLV_DECOMPRESS : MLV_FAST_PASS ) )
        return false;
    MlvPipelineFixture plain;
    if( !plain.openClipFile( QString::fromStdString( decompressed ), &error ) ) return false;
    pins->decompressedFrames = getMlvFrames( plain.video() );
    pins->decompressedIndex = indexDigest( plain.video(), true );
    if( !sourceHashDigest( plain.video(), &pins->decompressedSourceHashes ) ) return false;
    return true;
}

} // namespace corrupt_clip

#endif
