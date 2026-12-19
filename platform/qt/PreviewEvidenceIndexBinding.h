#ifndef PREVIEWEVIDENCEINDEXBINDING_H
#define PREVIEWEVIDENCEINDEXBINDING_H

// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r7 (adversary 8b07f68d A4): a preview-evidence row names the ORIGINAL frame number
// (getMlvFrameNumber, the video index entry's frame_number) of the pixels it shows, and the decoder reads those pixels
// from the same entry's chunk and frame_offset. A loaded .MAPP sidecar supplies that index with nothing binding it to
// the clip's bytes, so an entry can say frame 101 while its offset points into VIDF 100. Before a session publishes,
// every entry with data is checked against the VIDF header the file holds at its block_offset
// (getMlvVideoFrameHeaderBytes): the block is a VIDF, its frameNumber is the entry's, the entry's payload starts right
// after that header and its frameSpace, and the payload ends inside the block. Header-only and Qt-free, so
// tests/console/preview_evidence_index_binding_oracle.cpp drives it.

#include <cstdint>
#include <cstring>

namespace preview_evidence {

// mlv_vidf_hdr_t (src/mlv/mlv.h): blockType[4] @0, blockSize u32 @4, timestamp u64 @8, frameNumber u32 @16,
// cropPos/panPos 4 x u16 @20, frameSpace u32 @28; 32 bytes, little-endian as MLV writes it.
constexpr std::uint64_t kVidfHeaderBytes = 32;

inline std::uint32_t vidfU32At(const unsigned char *header, int at)
{
    return static_cast<std::uint32_t>( header[at] )
         | ( static_cast<std::uint32_t>( header[at + 1] ) << 8 )
         | ( static_cast<std::uint32_t>( header[at + 2] ) << 16 )
         | ( static_cast<std::uint32_t>( header[at + 3] ) << 24 );
}

// nullptr when the entry is bound to the VIDF at its block_offset; otherwise the reason. header is the 32 bytes read
// there, or nullptr when the read failed. An entry with no data (frame_size 0, a placeholder of the resilient walk)
// decodes as a DATA failure and is never shown as a frame, so the caller skips it.
// r7 pass 2 (adversary fc79fa4d A5): decodeReadBytes is what the decoder READS at frame_offset, not the index's
// frame_size: an LJ92 / JPEG2K frame reads frame_size bytes, an uncompressed one the packed size its RAWI gives
// (getMlvRawFrameUint16Direct, mlvRawFrameInputCapacity). The whole read must lie inside the VIDF block.
inline const char *vidfBindingRefusal(std::uint32_t frameNumber, std::uint64_t decodeReadBytes, std::uint64_t frameOffset,
                                      std::uint64_t blockOffset, const unsigned char *header)
{
    if( !header ) return "the VIDF header at block_offset could not be read";
    if( std::memcmp( header, "VIDF", 4 ) != 0 ) return "the block at block_offset is not a VIDF";
    if( vidfU32At( header, 16 ) != frameNumber ) return "frame_number is not the VIDF's frameNumber";
    const std::uint64_t blockSize = vidfU32At( header, 4 );
    const std::uint64_t frameSpace = vidfU32At( header, 28 );
    // the sums below are of 32-bit values and one 64-bit offset, so they cannot wrap unless blockOffset is near 2^64
    if( blockOffset > UINT64_MAX - kVidfHeaderBytes - frameSpace ) return "block_offset is past any file";
    if( frameOffset != blockOffset + kVidfHeaderBytes + frameSpace )
        return "frame_offset is not the payload of the VIDF at block_offset";
    if( decodeReadBytes > blockSize || kVidfHeaderBytes + frameSpace > blockSize - decodeReadBytes )
        return "the decoder's read runs past the VIDF block";
    return nullptr;
}

} // namespace preview_evidence

#endif // PREVIEWEVIDENCEINDEXBINDING_H
