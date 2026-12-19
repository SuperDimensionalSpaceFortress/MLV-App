// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r7 (adversary 8b07f68d A4): generated (index entry, on-disk VIDF header) cases
// judged by preview_evidence::vidfBindingRefusal. tools/repo_hygiene/test_preview_presentation_runtime.py recomputes
// every verdict with an independent oracle (struct.unpack over the same bytes) and requires them to agree, and requires
// each mutation kind to be refused and the untouched entry to be admitted.
//
// One line per case: "CASE <kind> <frame_number> <frame_size> <frame_offset> <block_offset> <header hex or -> <ok>".
// Kinds: 0 untouched; 1 frame_number off by one (the adversary's input: index 101, VIDF 100); 2 block type not VIDF;
// 3 frame_offset off by one; 4 frame_size past the block; 5 header unreadable; 6 header frameSpace changed;
// 7 block_offset at a neighbouring block; 8 blockSize shrunk under the payload; 9 block_offset near 2^64.
// --no-gate admits every case: the rule before r7 (the index trusted as it was loaded).
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../platform/qt/PreviewEvidenceIndexBinding.h"

namespace {

std::uint64_t g_state = 0x9e3779b97f4a7c15ull;

std::uint64_t next()
{
    // splitmix64: deterministic, so the same cases every run
    std::uint64_t z = ( g_state += 0x9e3779b97f4a7c15ull );
    z = ( z ^ ( z >> 30 ) ) * 0xbf58476d1ce4e5b9ull;
    z = ( z ^ ( z >> 27 ) ) * 0x94d049bb133111ebull;
    return z ^ ( z >> 31 );
}

void putU32(unsigned char *h, int at, std::uint32_t v)
{
    for( int i = 0; i < 4; ++i ) h[at + i] = static_cast<unsigned char>( v >> ( 8 * i ) );
}

} // namespace

int main(int argc, char **argv)
{
    const bool noGate = argc > 1 && std::strcmp( argv[1], "--no-gate" ) == 0;
    const std::uint32_t spaces[] = { 0u, 4u, 112u, 65536u };
    int cases = 0;
    for( int round = 0; round < 400; ++round )
    {
        for( int kind = 0; kind <= 9; ++kind )
        {
            const std::uint32_t frameSpace = spaces[next() % 4];
            const std::uint32_t frameSize = 1u + static_cast<std::uint32_t>( next() % 50000000u );
            const std::uint32_t slack = static_cast<std::uint32_t>( next() % 4u );
            const std::uint32_t blockSize = 32u + frameSpace + frameSize + slack;
            std::uint32_t frameNumber = static_cast<std::uint32_t>( next() % 1000000u ) + 1u;
            std::uint64_t blockOffset = next() % ( 1ull << 40 );
            unsigned char header[32];
            std::memset( header, 0, sizeof( header ) );
            std::memcpy( header, "VIDF", 4 );
            putU32( header, 4, blockSize );
            putU32( header, 8, static_cast<std::uint32_t>( next() ) );
            putU32( header, 16, frameNumber );
            putU32( header, 28, frameSpace );
            std::uint64_t frameOffset = blockOffset + 32u + frameSpace;
            std::uint32_t indexFrameSize = frameSize;
            bool readable = true;
            switch( kind )
            {
            case 1: frameNumber = ( next() & 1 ) ? frameNumber + 1u : frameNumber - 1u; break;
            case 2: header[next() % 4] ^= static_cast<unsigned char>( 1u + next() % 255u ); break;
            case 3: frameOffset = ( next() & 1 ) ? frameOffset + 1u : frameOffset - 1u; break;
            case 4: indexFrameSize = frameSize + slack + 1u; break;
            case 5: readable = false; break;
            case 6: putU32( header, 28, frameSpace + 16u ); break;
            case 7: blockOffset += ( next() & 1 ) ? 32u : static_cast<std::uint64_t>( blockSize ); break;
            case 8: putU32( header, 4, 32u + frameSpace + frameSize - 1u ); break;
            case 9: blockOffset = UINT64_MAX - ( next() % 64u ); frameOffset = blockOffset; break;
            default: break;
            }
            const bool ok = noGate || preview_evidence::vidfBindingRefusal(
                frameNumber, indexFrameSize, frameOffset, blockOffset, readable ? header : nullptr ) == nullptr;
            std::printf( "CASE %d %u %u %llu %llu ", kind, frameNumber, indexFrameSize,
                         static_cast<unsigned long long>( frameOffset ), static_cast<unsigned long long>( blockOffset ) );
            if( readable )
                for( int i = 0; i < 32; ++i ) std::printf( "%02x", header[i] );
            else
                std::printf( "-" );
            std::printf( " %d\n", ok ? 1 : 0 );
            ++cases;
        }
    }
    // the adversary's input, verbatim: index frame_number 101, VIDF 100 at the entry's unchanged offsets
    {
        unsigned char header[32];
        std::memset( header, 0, sizeof( header ) );
        std::memcpy( header, "VIDF", 4 );
        putU32( header, 4, 32u + 4096u );
        putU32( header, 16, 100u );
        const bool ok = noGate || preview_evidence::vidfBindingRefusal( 101u, 4096u, 1000u + 32u, 1000u, header ) == nullptr;
        std::printf( "ADVERSARY_A4 ok=%d\n", ok ? 1 : 0 );
    }
    // r7 pass 2 (adversary fc79fa4d A5): an uncompressed 64x64 14-bit frame whose block holds frame_size 4096 while the
    // decoder reads the 7168 packed bytes RAWI gives; the read is what must fit, so it is refused, and a block that
    // holds all 7168 bytes is admitted
    {
        unsigned char header[32];
        std::memset( header, 0, sizeof( header ) );
        std::memcpy( header, "VIDF", 4 );
        putU32( header, 4, 4128u );
        putU32( header, 16, 100u );
        const bool shortBlock = noGate || preview_evidence::vidfBindingRefusal( 100u, 7168u, 4128u, 4096u, header ) == nullptr;
        putU32( header, 4, 32u + 7168u );
        const bool wholeBlock = noGate || preview_evidence::vidfBindingRefusal( 100u, 7168u, 4128u, 4096u, header ) == nullptr;
        std::printf( "ADVERSARY_A5 short_block_ok=%d whole_block_ok=%d\n", shortBlock ? 1 : 0, wholeBlock ? 1 : 0 );
    }
    std::printf( "ORACLE_CASES cases=%d\n", cases );
    return 0;
}
