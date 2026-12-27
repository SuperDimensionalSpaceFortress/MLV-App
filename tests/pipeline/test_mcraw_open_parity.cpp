// LOOK-ASSIST-MCRAW-OPEN-PARITY-1: which MotionCam files open when nobody asked for a stop.
//
// The rows pin what the parser accepts and refuses, with small files made here: an oracle written from its rules, not
// from the code under test, judges every made file. A damaged or cut audio index costs the audio, never the video.
// A stopped parse gives kMrErrorCancelled, never a clip and never the result of a bad file.
//
// MCRAW-PACKET-RESIZE-OVERFLOW-1: a size or a time stamp in the file is a claim, not a fact. A size the file cannot
// hold is refused before a buffer is made for it, and a time stamp without a local time gives a clip without a date.
#include "../common/minitest.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/mlv/mcraw/mcraw.h"

#include <QByteArray>
#include <QFile>
#include <QString>
#include <QTemporaryDir>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

extern "C" int dngFormatDateTimeForFrameForTesting( mlvObject_t *mlv_data, uint32_t frame_index, char *datetime,
                                                    size_t datetime_capacity );

namespace
{

const int kWidth = 64;    // one encoded block wide, one tile high
const int kHeight = 4;
const int kAudioBytes = 64;
const int kEntryBytes = int( sizeof( mr_buffer_offset_t ) );
const int kFooterBytes = int( sizeof( mr_item_t ) + sizeof( mr_buffer_index_t ) );

enum class Text { Valid, Bracket, EmptyObject, Number, None };
enum class FirstOffset { Good, Negative, PastEnd, LastBytes };
enum class Footer { Good, WrongType, WrongMagic, NoFrames, TooManyFrames, TableNegative, TablePastEnd };

struct Recipe
{
    int frames = 2;
    int audioDeclared = 4;               // offsets the audio index says it has; -1 = the file has no audio index
    int audioKept = 4 * kEntryBytes;     // bytes of the offset table that are really there
    Text firstText = Text::Valid;
    FirstOffset firstOffset = FirstOffset::Good;
    Footer footer = Footer::Good;
    QByteArray time = QByteArrayLiteral( "1700000000000" );    // recvdTimestampMs as written; empty = no such field
};

template <typename T> void append( QByteArray *out, const T &value )
{
    out->append( reinterpret_cast<const char *>( &value ), int( sizeof( value ) ) );
}

void appendItem( QByteArray *out, mr_item_type type, const QByteArray &payload )
{
    append( out, mr_item_t{ type, uint32_t( payload.size() ) } );
    out->append( payload );
}

uint16_t frameValue( int frame ) { return uint16_t( 0x120 + 0x31 * frame ); }

// A real encoded frame: every block has zero bits, so the picture is the reference value of the frame.
QByteArray encodedFrame( int frame )
{
    QByteArray out;
    const uint32_t blockTable = 64;
    const uint32_t bitsOffset = 16, refsOffset = bitsOffset + sizeof( blockTable ) + 2;
    for( uint32_t v : { uint32_t( kWidth ), uint32_t( kHeight ), bitsOffset, refsOffset } ) append( &out, v );
    append( &out, blockTable );
    out.append( char( 0 ) ).append( char( 0 ) );
    append( &out, blockTable );
    out.append( char( ( frameValue( frame ) >> 8 ) & 0x0f ) ).append( char( frameValue( frame ) & 0xff ) );
    return out;
}

QByteArray frameText( Text kind, const QByteArray &time )
{
    switch( kind )
    {
        case Text::Valid: return QByteArrayLiteral( "{\"width\":64,\"height\":4,\"originalWidth\":64,\"originalHeight\":4,"
                                                    "\"iso\":400,\"exposureTime\":10000000," )
                                 + ( time.isEmpty() ? QByteArray() : "\"recvdTimestampMs\":" + time + "," )
                                 + QByteArrayLiteral( "\"orientation\":0,\"compressionType\":7,\"asShotNeutral\":[0.5,1.0,0.75]}" );
        case Text::Bracket: return QByteArrayLiteral( "[" );
        case Text::EmptyObject: return QByteArrayLiteral( "{}" );
        case Text::Number: return QByteArrayLiteral( "7" );
        case Text::None: break;
    }
    return QByteArray();
}

QByteArray audioPacket( int packet ) { return QByteArray( kAudioBytes, char( 0x11 * ( packet + 1 ) ) ); }

int64_t frameTime( int frame ) { return int64_t( 1000000000 ) + int64_t( 40000000 ) * frame; }

QByteArray makeMcraw( const Recipe &recipe )
{
    QByteArray out;
    mr_hdr_t header{};
    std::memcpy( header.ident, MCRAW_CONTAINER_ID, 7 );
    header.version = MCRAW_CONTAINER_VERSION;
    append( &out, header );
    appendItem( &out, METADATA, QByteArrayLiteral(
        "{\"apertures\":[1.8],\"focalLengths\":[6.9],\"whiteLevel\":1023,\"blackLevel\":64,\"sensorArrangement\":\"rggb\","
        "\"extraData\":{\"audioChannels\":2,\"audioSampleRate\":48000},"
        "\"deviceSpecificProfile\":{\"deviceModel\":\"synthetic\"}}" ) );

    std::vector<mr_buffer_offset_t> audio;
    for( int i = 0; i < std::max( recipe.audioDeclared, 0 ); ++i )
    {
        audio.push_back( { out.size(), frameTime( 0 ) + int64_t( 1000000 ) * i } );
        appendItem( &out, AUDIO_DATA, audioPacket( i ) );
    }

    std::vector<mr_buffer_offset_t> video;
    for( int i = 0; i < recipe.frames; ++i )
    {
        video.push_back( { out.size(), frameTime( i ) } );
        appendItem( &out, BUFFER, encodedFrame( i ) );
        appendItem( &out, METADATA, frameText( i == 0 ? recipe.firstText : Text::Valid, recipe.time ) );
    }

    // The audio index follows the last frame and the frame table follows the audio table, so the first bytes a cut
    // audio table lacks are frame offsets, which look just like audio offsets.
    if( recipe.audioDeclared >= 0 )
    {
        append( &out, mr_item_t{ AUDIO_INDEX, uint32_t( sizeof( mr_audio_index_t ) + audio.size() * kEntryBytes ) } );
        append( &out, mr_audio_index_t{ recipe.audioDeclared, 1000 } );
        const QByteArray table( reinterpret_cast<const char *>( audio.data() ), int( audio.size() ) * kEntryBytes );
        out.append( table.left( recipe.audioKept ) );
    }

    const int64_t tableOffset = out.size();
    out.append( QByteArray( int( video.size() ) * kEntryBytes, 0 ) );

    const int64_t size = out.size() + kFooterBytes;
    mr_buffer_index_t index{ int32_t( MCRAW_INDEX_MAGIC_NUMBER ), recipe.frames, tableOffset };
    if( recipe.footer == Footer::WrongMagic ) index.magicNumber ^= 1;
    if( recipe.footer == Footer::NoFrames ) index.numOffsets = 0;
    if( recipe.footer == Footer::TooManyFrames ) index.numOffsets = int32_t( size );
    if( recipe.footer == Footer::TableNegative ) index.indexDataOffset = -16;
    if( recipe.footer == Footer::TablePastEnd ) index.indexDataOffset = size + 16;
    append( &out, mr_item_t{ recipe.footer == Footer::WrongType ? BUFFER : BUFFER_INDEX, uint32_t( sizeof( index ) ) } );
    append( &out, index );

    if( recipe.firstOffset == FirstOffset::Negative ) video[0].offset = -8;
    if( recipe.firstOffset == FirstOffset::PastEnd ) video[0].offset = size + 100;
    if( recipe.firstOffset == FirstOffset::LastBytes ) video[0].offset = size - 4;
    std::memcpy( out.data() + tableOffset, video.data(), video.size() * kEntryBytes );
    return out;
}

// What the parser makes of a file, from its rules alone: header, camera metadata, footer, frame table and the place of
// the last frame are needed; the audio and the text of the first frame are optional.
struct Expected
{
    bool opens = false;
    int frames = 0;
    int64_t audioDeclared = 0;
    bool audioWhole = false;
    int width = 0;
};

Expected judge( const QByteArray &file, Text firstText )
{
    const auto fits = [&]( int64_t at, int64_t count, int64_t end ) { return at >= 0 && count >= 0 && at <= end && count <= end - at; };
    const auto item = [&]( int64_t at ) { mr_item_t v{}; if( fits( at, sizeof( v ), file.size() ) ) std::memcpy( &v, file.constData() + at, sizeof( v ) ); return v; };
    Expected out;
    if( file.size() < kFooterBytes ) return out;
    const int64_t footer = file.size() - kFooterBytes;
    mr_buffer_index_t index;
    std::memcpy( &index, file.constData() + footer + sizeof( mr_item_t ), sizeof( index ) );
    if( item( footer ).type != BUFFER_INDEX || index.magicNumber != int32_t( MCRAW_INDEX_MAGIC_NUMBER ) ) return out;
    if( index.numOffsets <= 0 || !fits( index.indexDataOffset, int64_t( index.numOffsets ) * kEntryBytes, file.size() ) ) return out;
    std::vector<mr_buffer_offset_t> video( size_t( index.numOffsets ) );
    std::memcpy( video.data(), file.constData() + index.indexDataOffset, video.size() * kEntryBytes );

    int64_t at = video.back().offset;
    if( at < 0 ) return out;    // the last frame has no place in the file
    out.opens = true;
    out.frames = index.numOffsets;
    // The audio index lies between the last frame and the frame table; nothing at or behind the frame table is audio.
    const int64_t end = index.indexDataOffset;
    while( fits( at, sizeof( mr_item_t ), end ) )
    {
        const mr_item_t head = item( at );
        at += int64_t( sizeof( head ) );
        if( head.type == AUDIO_INDEX )
        {
            mr_audio_index_t audio{};
            if( !fits( at, sizeof( audio ), end ) ) break;
            std::memcpy( &audio, file.constData() + at, sizeof( audio ) );
            out.audioDeclared = audio.numOffsets;
            out.audioWhole = audio.numOffsets > 0 && fits( at + int64_t( sizeof( audio ) ), audio.numOffsets * kEntryBytes, end );
        }
        if( head.type != BUFFER && head.type != METADATA && head.type != AUDIO_DATA && head.type != AUDIO_DATA_METADATA ) break;
        at += head.size;
    }

    // The text of the first frame gives the geometry, or none; it never decides whether the file opens.
    const int64_t first = video.front().offset;
    if( !fits( first, sizeof( mr_item_t ), file.size() ) ) return out;
    const int64_t text = first + int64_t( sizeof( mr_item_t ) ) + item( first ).size;
    if( fits( text, sizeof( mr_item_t ), file.size() ) && firstText == Text::Valid
        && fits( text + int64_t( sizeof( mr_item_t ) ), item( text ).size, file.size() ) )
        out.width = kWidth;
    return out;
}

// Where the METADATA item of the first frame of a good file starts.
int64_t firstTextItem( const QByteArray &file )
{
    mr_buffer_index_t index;
    std::memcpy( &index, file.constData() + file.size() - sizeof( index ), sizeof( index ) );
    mr_buffer_offset_t first;
    std::memcpy( &first, file.constData() + index.indexDataOffset, sizeof( first ) );
    mr_item_t pixels;
    std::memcpy( &pixels, file.constData() + first.offset, sizeof( pixels ) );
    return first.offset + int64_t( sizeof( pixels ) ) + pixels.size;
}

uint32_t bytesLeftForFirstText( const QByteArray &file )
{
    return uint32_t( file.size() - firstTextItem( file ) - int64_t( sizeof( mr_item_t ) ) );
}

// The same file, but the text of the first frame claims to have another size. Nothing moves.
QByteArray withFirstTextSize( QByteArray file, uint32_t size )
{
    const mr_item_t item{ METADATA, size };
    std::memcpy( file.data() + firstTextItem( file ), &item, sizeof( item ) );
    return file;
}

using Decoder = std::unique_ptr<mr_ctx_t, void (*)( mr_ctx_t * )>;

Decoder newDecoder()
{
    return Decoder( mr_decoder_new( 0 ), []( mr_ctx_t *ctx ) { mr_decoder_close( ctx ); mr_decoder_free( ctx ); } );
}

using Clip = std::unique_ptr<mlvObject_t, decltype( &freeMlvObject )>;

Clip newClip()
{
    Clip clip( initMlvObject(), freeMlvObject );
    disableMlvCaching( clip.get() );
    return clip;
}

using Stream = std::unique_ptr<FILE, int (*)( FILE * )>;

Stream openStream( const QByteArray &path ) { return Stream( std::fopen( path.constData(), "rb" ), std::fclose ); }

struct Packet : mr_packet_t
{
    Packet() : mr_packet_t{} {}
    ~Packet() { mr_packet_free( this ); }
    Packet( const Packet & ) = delete;
    Packet &operator=( const Packet & ) = delete;
};

using Reader = int (*)( FILE *, int64_t, mr_packet_t * );
const Reader kReaders[] = { mr_read_video_frame, mr_read_audio_packet };

struct FailingAllocation
{
    FailingAllocation() { mrSetPacketAllocationFailureForTesting( 1 ); }
    ~FailingAllocation() { mrSetPacketAllocationFailureForTesting( 0 ); }
};

struct Folder
{
    QTemporaryDir dir;
    QByteArray write( const QByteArray &bytes )
    {
        QFile file( dir.filePath( QStringLiteral( "clip.mcraw" ) ) );
        if( !file.open( QIODevice::WriteOnly | QIODevice::Truncate ) || file.write( bytes ) != bytes.size() ) return QByteArray();
        file.close();
        return QFile::encodeName( file.fileName() );
    }
};

// The parser prints a refusal without a line end; the next line of the runner must start on its own.
struct EndLine { ~EndLine() { std::printf( "\n" ); std::fflush( stdout ); } };

void expectJudgement( Folder *folder, const Recipe &recipe )
{
    const QByteArray bytes = makeMcraw( recipe );
    const Expected expected = judge( bytes, recipe.firstText );
    const QByteArray path = folder->write( bytes );
    ASSERT_FALSE( path.isEmpty() );
    Decoder ctx = newDecoder();
    ASSERT_EQ( 0, mr_decoder_open( ctx.get(), path.constData() ) );
    const int result = mr_decoder_parse( ctx.get() );
    ASSERT_EQ( expected.opens, result == 0 );
    ASSERT_NE( int( kMrErrorCancelled ), result );
    if( !expected.opens ) return;
    ASSERT_EQ( expected.frames, int( mr_get_frame_count( ctx.get() ) ) );
    ASSERT_EQ( expected.audioWhole ? expected.audioDeclared : 0, int64_t( mr_get_audio_packet_count( ctx.get() ) ) );
    ASSERT_EQ( expected.width, int( mr_get_width( ctx.get() ) ) );
}

void expectBothFramesReadable( mlvObject_t *video )
{
    ASSERT_EQ( 2, int( getMlvFrames( video ) ) );
    ASSERT_EQ( kWidth, int( getMlvWidth( video ) ) );
    ASSERT_EQ( kHeight, int( getMlvHeight( video ) ) );
    for( int frame = 0; frame < 2; ++frame )
    {
        std::vector<uint16_t> pixels( size_t( kWidth ) * kHeight, 0xffff );
        ASSERT_EQ( 0, getMlvRawFrameUint16Uncached( video, uint64_t( frame ), pixels.data() ) );
        ASSERT_TRUE( std::all_of( pixels.begin(), pixels.end(), [&]( uint16_t v ) { return v == frameValue( frame ); } ) );
    }
}

void expectNoAudio( const mlvObject_t *video )
{
    ASSERT_EQ( 0, int( video->audios ) );
    ASSERT_FALSE( doesMlvHaveAudio( video ) );
    ASSERT_TRUE( video->audio_data == nullptr );
    ASSERT_EQ( uint64_t( 0 ), uint64_t( video->audio_size ) );
}

// The ruled answer for a first frame whose text cannot be read: the frame table and the audio, but no picture size.
void expectOpensWithoutGeometry( QByteArray path )
{
    char error[1024] = {};
    Clip clip = newClip();
    ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
    ASSERT_EQ( 2, int( getMlvFrames( clip.get() ) ) );
    ASSERT_EQ( 0, int( getMlvWidth( clip.get() ) ) );
    ASSERT_EQ( 0, int( getMlvHeight( clip.get() ) ) );
    ASSERT_EQ( 4, int( clip->audios ) );
    // Neither frame can be drawn at that size; asking for one is an error, not a crash.
    uint16_t pixel = 0xffff;
    ASSERT_TRUE( getMlvRawFrameUint16Uncached( clip.get(), 0, &pixel ) != 0 );
    ASSERT_EQ( 0xffff, int( pixel ) );
}

// The clip carries the local time of these seconds, or no date at all when they have none.
void expectDate( const mlvObject_t *video, int64_t seconds )
{
    const time_t t = time_t( seconds );
    const std::tm *local = std::localtime( &t );
    const std::tm date = local ? *local : std::tm{};
    ASSERT_EQ( int( uint16_t( date.tm_year ) ), int( video->RTCI.tm_year ) );
    ASSERT_EQ( int( uint16_t( date.tm_mon ) ), int( video->RTCI.tm_mon ) );
    ASSERT_EQ( int( uint16_t( date.tm_mday ) ), int( video->RTCI.tm_mday ) );
    ASSERT_EQ( int( uint16_t( date.tm_hour ) ), int( video->RTCI.tm_hour ) );
    ASSERT_EQ( int( uint16_t( date.tm_sec ) ), int( video->RTCI.tm_sec ) );
}

Recipe cutAudioIndex()
{
    Recipe recipe;
    recipe.audioKept = 2 * kEntryBytes;    // two of four offsets, then the frame table: 32 bytes where 64 are declared
    return recipe;
}

Recipe bracketFirstFrame()
{
    Recipe recipe;
    recipe.firstText = Text::Bracket;
    return recipe;
}

} // namespace

TEST(McrawOpenParity, ACutAudioIndexCostsTheAudioNotTheVideo)
{
    Folder folder;
    QByteArray path = folder.write( makeMcraw( cutAudioIndex() ) );
    char error[1024] = {};
    Clip clip = newClip();
    ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
    expectNoAudio( clip.get() );
    expectBothFramesReadable( clip.get() );
}

TEST(McrawOpenParity, UnreadableFirstFrameTextOpensWithoutGeometry)
{
    Folder folder;
    expectOpensWithoutGeometry( folder.write( makeMcraw( bracketFirstFrame() ) ) );
}

TEST(McrawOpenParity, IntactFileKeepsItsAudio)
{
    Folder folder;
    QByteArray path = folder.write( makeMcraw( Recipe() ) );
    char error[1024] = {};
    Clip clip = newClip();
    ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
    expectBothFramesReadable( clip.get() );
    ASSERT_EQ( 4, int( clip->audios ) );
    ASSERT_TRUE( doesMlvHaveAudio( clip.get() ) );
    ASSERT_TRUE( clip->audio_data != nullptr && clip->audio_size >= uint64_t( 4 * kAudioBytes ) );
    QByteArray packets;
    for( int i = 0; i < 4; ++i ) packets.append( audioPacket( i ) );
    ASSERT_EQ( 0, std::memcmp( clip->audio_data, packets.constData(), size_t( packets.size() ) ) );
}

TEST(McrawOpenParity, FileWithoutAudioIndexOpensSilent)
{
    Folder folder;
    Recipe recipe;
    recipe.audioDeclared = -1;
    QByteArray path = folder.write( makeMcraw( recipe ) );
    char error[1024] = {};
    Clip clip = newClip();
    ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
    expectNoAudio( clip.get() );
    expectBothFramesReadable( clip.get() );
}

TEST(McrawOpenParity, BrokenVideoFooterIsRefused)
{
    const EndLine line;
    Folder folder;
    for( Footer footer : { Footer::WrongType, Footer::WrongMagic, Footer::NoFrames, Footer::TooManyFrames,
                           Footer::TableNegative, Footer::TablePastEnd } )
    {
        Recipe recipe;
        recipe.footer = footer;
        QByteArray path = folder.write( makeMcraw( recipe ) );
        char error[1024] = {};
        Clip clip = newClip();
        ASSERT_EQ( int( MLV_ERR_OPEN ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
        ASSERT_FALSE( isMlvActive( clip.get() ) );
    }
}

TEST(McrawOpenParity, EveryCutOfTheAudioTableKeepsTheVideo)
{
    // Every number of table bytes from none to all four offsets. Only the uncut table keeps the audio: a single missing
    // byte would be filled from the frame table.
    Folder folder;
    for( int kept = 0; kept <= 4 * kEntryBytes; ++kept )
    {
        Recipe recipe;
        recipe.audioKept = kept;
        const Expected expected = judge( makeMcraw( recipe ), recipe.firstText );
        ASSERT_TRUE( expected.opens );
        ASSERT_EQ( kept == 4 * kEntryBytes, expected.audioWhole );
        expectJudgement( &folder, recipe );
    }
}

TEST(McrawOpenParity, MadeFilesAreJudgedAsBeforeTheCancellableParse)
{
    const EndLine line;
    Folder folder;
    for( Text text : { Text::Valid, Text::Bracket, Text::EmptyObject, Text::Number, Text::None } )
        for( FirstOffset offset : { FirstOffset::Good, FirstOffset::Negative, FirstOffset::PastEnd, FirstOffset::LastBytes } )
            for( int frames : { 1, 2 } )
            {
                Recipe recipe;
                recipe.frames = frames;
                recipe.firstText = text;
                recipe.firstOffset = offset;
                expectJudgement( &folder, recipe );
            }

    std::mt19937 random( 1167 );
    const auto pick = [&]( int count ) { return int( random() % uint32_t( count ) ); };
    int opened = 0, refused = 0, cut = 0;
    for( int i = 0; i < 400; ++i )
    {
        Recipe recipe;
        recipe.frames = 1 + pick( 4 );
        recipe.audioDeclared = pick( 8 ) - 1;
        recipe.audioKept = pick( std::max( recipe.audioDeclared, 0 ) * kEntryBytes + 1 );
        recipe.firstText = Text( pick( 5 ) );
        recipe.firstOffset = pick( 3 ) ? FirstOffset::Good : FirstOffset( pick( 4 ) );
        recipe.footer = pick( 4 ) ? Footer::Good : Footer( pick( 7 ) );
        const Expected expected = judge( makeMcraw( recipe ), recipe.firstText );
        ( expected.opens ? opened : refused ) += 1;
        if( expected.opens && expected.audioDeclared > 0 && !expected.audioWhole ) ++cut;
        expectJudgement( &folder, recipe );
    }
    ASSERT_TRUE( opened > 100 && refused > 40 && cut > 40 );    // the draw reaches every kind of file
}

TEST(McrawOpenParity, AStopAtAnyBoundaryIsCancelledAndNeverABadFile)
{
    Folder folder;
    for( const Recipe &recipe : { Recipe(), cutAudioIndex(), bracketFirstFrame() } )
    {
        const QByteArray path = folder.write( makeMcraw( recipe ) );
        int boundaries = 0;
        {
            Decoder ctx = newDecoder();
            ASSERT_EQ( 0, mr_decoder_open( ctx.get(), path.constData() ) );
            ReceiptApplier::AnalysisIoScope count( [&] { ++boundaries; return false; } );
            ASSERT_EQ( 0, mr_decoder_parse( ctx.get() ) );
        }
        ASSERT_TRUE( boundaries > 20 );
        for( int limit = 1; limit <= boundaries; ++limit )
        {
            Decoder ctx = newDecoder();
            ASSERT_EQ( 0, mr_decoder_open( ctx.get(), path.constData() ) );
            FILE *stream = mr_get_file_handle( ctx.get() );
            int checks = 0;
            long stoppedAt = -1;
            ReceiptApplier::AnalysisIoScope stop( [&] {
                if( ++checks == limit ) stoppedAt = ftell( stream );
                return checks >= limit;
            } );
            ASSERT_EQ( int( kMrErrorCancelled ), mr_decoder_parse( ctx.get() ) );
            ASSERT_EQ( stoppedAt, ftell( stream ) );    // no read and no seek after the stop
        }
    }
}

TEST(McrawOpenParity, AStopAtAnyBoundaryNeverGivesAClip)
{
    Folder folder;
    QByteArray path = folder.write( makeMcraw( Recipe() ) );
    char error[1024] = {};
    int boundaries = 0, inParse = 0;
    {
        Clip clip = newClip();
        ReceiptApplier::AnalysisIoScope count( [&] { ++boundaries; return false; } );
        ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
    }
    {
        Decoder ctx = newDecoder();
        ASSERT_EQ( 0, mr_decoder_open( ctx.get(), path.constData() ) );
        ReceiptApplier::AnalysisIoScope count( [&] { ++inParse; return false; } );
        ASSERT_EQ( 0, mr_decoder_parse( ctx.get() ) );
    }
    ASSERT_TRUE( inParse > 20 && boundaries > inParse + 5 );
    // A clip object costs half a second and the row above stops at every boundary of the parse, so this one takes
    // the first four boundaries, one amid the parse and every one after it.
    for( int limit = 1; limit <= boundaries; ++limit )
    {
        if( limit > 4 && limit <= inParse && limit != inParse / 2 ) continue;
        int checks = 0;
        Clip clip = newClip();
        ReceiptApplier::AnalysisIoScope stop( [&] { return ++checks >= limit; } );
        const int result = openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error );
        ASSERT_TRUE( result == int( MLV_ERR_OPEN ) || result == int( MLV_ERR_IO ) );
        ASSERT_FALSE( isMlvActive( clip.get() ) );
    }
    Clip again = newClip();
    ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( again.get(), path.data(), MLV_OPEN_FULL, error ) );
}

TEST(McrawOpenParity, AnItemLargerThanTheFileAllocatesNothing)
{
    // The file ends directly behind the item header, so no reader can write anything, whatever it allocated.
    Folder folder;
    for( uint32_t size : { 0xCCCCCCCDu, 0xFFFFFFFFu, 0xCCCCCCCCu, 1000u } )
    {
        QByteArray bytes;
        append( &bytes, mr_item_t{ BUFFER, size } );
        const QByteArray path = folder.write( bytes );
        for( Reader read : kReaders )
        {
            Stream stream = openStream( path );
            ASSERT_TRUE( stream != nullptr );
            Packet packet;
            ASSERT_EQ( int( kMrErrorRead ), read( stream.get(), 0, &packet ) );
            // A packet that claims more bytes than it has is a write past its block as soon as the file has the bytes.
            const std::string held = packet.size <= packet.allocated ? std::string()
                : "size " + std::to_string( packet.size ) + ", allocated " + std::to_string( packet.allocated );
            ASSERT_EQ( std::string(), held );
            ASSERT_TRUE( packet.data == nullptr && packet.allocated == 0 );
        }
    }
}

TEST(McrawOpenParity, ADamagedFirstFrameSizeOpensLikeUnreadableText)
{
    Folder folder;
    const QByteArray file = makeMcraw( Recipe() );
    for( uint32_t size : { 0xCCCCCCCDu, 0xFFFFFFFFu, bytesLeftForFirstText( file ) + 1 } )
    {
        std::printf( "first text size %u\n", unsigned( size ) );    // names the size when the process ends here
        std::fflush( stdout );
        expectOpensWithoutGeometry( folder.write( withFirstTextSize( file, size ) ) );
    }
}

TEST(McrawOpenParity, TheLastSizeThatFitsKeepsItsAnswer)
{
    // The text ends with its closing brace: a size that takes in the bytes behind it still gives the geometry, up to
    // the last byte of the file. One byte more gives none.
    Folder folder;
    const QByteArray file = makeMcraw( Recipe() );
    const uint32_t trueSize = uint32_t( frameText( Text::Valid, Recipe().time ).size() );
    const uint32_t left = bytesLeftForFirstText( file );
    ASSERT_TRUE( trueSize < left );
    ASSERT_TRUE( withFirstTextSize( file, trueSize ) == file );
    for( uint32_t size : { trueSize, left } )
    {
        QByteArray path = folder.write( withFirstTextSize( file, size ) );
        char error[1024] = {};
        Clip clip = newClip();
        ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
        expectBothFramesReadable( clip.get() );
        ASSERT_EQ( 4, int( clip->audios ) );
        expectDate( clip.get(), 1700000000 );
    }
    expectOpensWithoutGeometry( folder.write( withFirstTextSize( file, left + 1 ) ) );
}

TEST(McrawOpenParity, AFailedAllocationKeepsThePacket)
{
    Folder folder;
    const QByteArray small( 1000, char( 0x5a ) ), large( 4000, char( 0xa5 ) );
    QByteArray bytes;
    appendItem( &bytes, BUFFER, small );
    const int64_t largeOffset = bytes.size();
    appendItem( &bytes, BUFFER, large );
    const QByteArray path = folder.write( bytes );
    for( Reader read : kReaders )
    {
        Stream stream = openStream( path );
        ASSERT_TRUE( stream != nullptr );
        Packet packet;
        ASSERT_EQ( 0, read( stream.get(), 0, &packet ) );
        ASSERT_EQ( size_t( 1000 ), packet.size );
        const mr_packet_t before = packet;
        {
            const FailingAllocation failing;
            ASSERT_EQ( int( kMrErrorRead ), read( stream.get(), largeOffset, &packet ) );
        }
        ASSERT_TRUE( packet.data == before.data );
        ASSERT_EQ( before.size, packet.size );
        ASSERT_EQ( before.allocated, packet.allocated );
        ASSERT_EQ( 0, std::memcmp( packet.data, small.constData(), size_t( small.size() ) ) );

        ASSERT_EQ( 0, read( stream.get(), largeOffset, &packet ) );
        ASSERT_EQ( size_t( 4000 ), packet.size );
        ASSERT_TRUE( packet.allocated >= packet.size );
        ASSERT_EQ( 0, std::memcmp( packet.data, large.constData(), size_t( large.size() ) ) );
    }

    const FailingAllocation failing;
    expectOpensWithoutGeometry( folder.write( makeMcraw( Recipe() ) ) );
}

TEST(McrawOpenParity, ATimeOutOfRangeGivesNoDate)
{
    Folder folder;
    const struct { const char *text; int64_t seconds; } times[] = {
        { "-1000", -1 },
        { "100000000000000000", int64_t( 100000000000000 ) },
        { "\"99999999999999999999\"", int64_t( 9223372036854775 ) },    // read as the largest 64-bit number
    };
    for( const auto &time : times )
    {
        std::printf( "recvdTimestampMs %s\n", time.text );    // names the time when the process ends here
        std::fflush( stdout );
        Recipe recipe;
        recipe.time = time.text;
        QByteArray path = folder.write( makeMcraw( recipe ) );
        char error[1024] = {};
        Clip clip = newClip();
        ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
        expectBothFramesReadable( clip.get() );
        expectDate( clip.get(), time.seconds );
#ifdef _WIN32
        const time_t t = time_t( time.seconds );
        ASSERT_TRUE( std::localtime( &t ) == nullptr );    // so the row above is about a time without a date
        char date[32] = {};
        ASSERT_EQ( 1, dngFormatDateTimeForFrameForTesting( clip.get(), 0, date, sizeof( date ) ) );
        ASSERT_EQ( std::string( "1900:01:00 00:00:00" ), std::string( date ) );
#endif
    }
}

TEST(McrawOpenParity, AGoodTimeKeepsItsDate)
{
    Folder folder;
    const struct { const char *text; int64_t seconds; } times[] = {
        { "1700000000000", 1700000000 }, { "0", 0 }, { "-1", 0 }, { "", 0 } };
    for( const auto &time : times )
    {
        const time_t t = time_t( time.seconds );
        ASSERT_TRUE( std::localtime( &t ) != nullptr );
        Recipe recipe;
        recipe.time = time.text;
        QByteArray path = folder.write( makeMcraw( recipe ) );
        char error[1024] = {};
        Clip clip = newClip();
        ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
        expectDate( clip.get(), time.seconds );
        ASSERT_TRUE( clip->RTCI.tm_mday > 0 );
    }
}

TEST(McrawOpenParity, AGoodClipAfterADamagedOneIsReadFresh)
{
    const EndLine line;
    Folder folder;
    const QByteArray good = makeMcraw( Recipe() );
    Recipe brokenFooter;
    brokenFooter.footer = Footer::WrongMagic;
    const struct { QByteArray bytes; bool opens; } damaged[] = {
        { withFirstTextSize( good, bytesLeftForFirstText( good ) + 1 ), true },
        { makeMcraw( brokenFooter ), false },
    };
    for( const auto &bad : damaged )
    {
        {
            const QByteArray path = folder.write( bad.bytes );
            Decoder ctx = newDecoder();
            ASSERT_EQ( 0, mr_decoder_open( ctx.get(), path.constData() ) );
            ASSERT_EQ( bad.opens, mr_decoder_parse( ctx.get() ) == 0 );
        }
        {
            const QByteArray path = folder.write( good );
            Decoder ctx = newDecoder();
            ASSERT_EQ( 0, mr_decoder_open( ctx.get(), path.constData() ) );
            ASSERT_EQ( 0, mr_decoder_parse( ctx.get() ) );
            ASSERT_EQ( 2, int( mr_get_frame_count( ctx.get() ) ) );
            ASSERT_EQ( kWidth, int( mr_get_width( ctx.get() ) ) );
            ASSERT_EQ( 4, int( mr_get_audio_packet_count( ctx.get() ) ) );
        }
        char error[1024] = {};
        {
            QByteArray path = folder.write( bad.bytes );
            Clip clip = newClip();
            ASSERT_EQ( bad.opens, openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) == int( MLV_ERR_NONE ) );
        }
        QByteArray path = folder.write( good );
        Clip clip = newClip();
        ASSERT_EQ( int( MLV_ERR_NONE ), openMcrawClip( clip.get(), path.data(), MLV_OPEN_FULL, error ) );
        expectBothFramesReadable( clip.get() );
        ASSERT_EQ( 4, int( clip->audios ) );
    }
}
