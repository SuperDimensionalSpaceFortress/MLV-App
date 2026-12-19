// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r7 pass 2 (adversary fc79fa4d A4): preview_evidence::producerDisplaySizeFromHeader
// over each file named on the command line (its first 1 MiB, as the producer reads it). One line per file:
// "SIZE <width> <height>" or "REFUSED <code>". tools/repo_hygiene/test_preview_presentation_runtime.py generates the
// files and compares every line with gpu_preview_matrix.read_clip_header, the producer itself.
#include <cstdio>
#include <vector>

#include "../../platform/qt/PreviewEvidenceClipHeader.h"

int main(int argc, char **argv)
{
    std::vector<unsigned char> buffer( preview_evidence::kProducerHeaderReadBytes );
    for( int i = 1; i < argc; ++i )
    {
        std::FILE *file = std::fopen( argv[i], "rb" );
        if( !file ) { std::printf( "OPEN_FAILED\n" ); continue; }
        const std::size_t got = std::fread( buffer.data(), 1, buffer.size(), file );
        std::fclose( file );
        const preview_evidence::ProducerDisplaySize size =
            preview_evidence::producerDisplaySizeFromHeader( buffer.data(), got );
        if( size.refusal )
        {
            const char *end = size.refusal;
            while( *end && *end != ' ' ) ++end;
            std::printf( "REFUSED %.*s\n", static_cast<int>( end - size.refusal ), size.refusal );
        }
        else
            std::printf( "SIZE %d %d\n", size.width, size.height );
    }
    return 0;
}
