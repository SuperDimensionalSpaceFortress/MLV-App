// LOOK-ASSIST-WORKER-THROW-GUARDS-1 r2: a C++ exception where C code is waiting for an answer.
//
// The MotionCam decoder is C++ and its caller is C. When a vector of the decoder found no memory, the exception went through the C
// caller: the packed frame leaked, the first-decode claim on the frame stayed (every later reader waited for it), and so did the claim
// of the foreground reader (every later reader of that frame waited 250 ms). The decoder answers now, and says that the data is not bad.
//
// The second half: a Look Assist measurement that throws frees its copy of the processing settings.
//
// r6: the answer alone reads like a bad frame. A measurement that lost a picture to a throw of the decoder fails, and the
// JPEG 2000 export makes no frame of a buffer that was never written.
//
// The seams are in this program only: pipeline_tests.pro links with --wrap for operator new, for the two functions that make and free a
// copy, for the seven that render a thumbnail, and for the solve of the white balance. Without a row that arms them, each passes its
// call on. The wrap of operator new itself is in curve_engine_faults.cpp, which has a seam of its own there.
#include "../common/minitest.h"

#include <QtGlobal>

#ifdef Q_OS_WIN

#include "../../platform/qt/LookAssistAnalysisPump.h"
#include "../../platform/qt/SessionThumbnailLookAssistWorker.h"
#include "../../src/batch/BatchLogger.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/mlv/mcraw/mcraw.h"
#include "../../src/mlv_include.h"
#include "curve_engine_faults.h"
#include "mlv_pipeline_fixture.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QFile>
#include <QObject>
#include <QString>
#include <QTemporaryDir>

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern "C" processingObject_t *__real_processingCloneForAnalysis( const processingObject_t *processing );
extern "C" void __real_processingFreeClone( processingObject_t *processing );
extern "C" int __real_get_area_average_downscale_thumnail_with_processing(
    mlvObject_t *, int, int, int, processingObject_t *, const mlv_processed_thumbnail_settings_t *, unsigned char * );
extern "C" int __real_get_area_average_downscale_thumnail_with_processing_cachefree(
    mlvObject_t *, int, int, int, processingObject_t *, const mlv_processed_thumbnail_settings_t *, unsigned char * );
extern "C" int __real_prepare_area_average_downscale_thumnail_source_cachefree(
    mlvObject_t *, int, int, int, processingObject_t *, const mlv_processed_thumbnail_settings_t *, uint16_t * );
extern "C" int __real_render_area_average_downscale_thumnail_from_prepared_rgb16(
    int, int, int, int, int, processingObject_t *, const processingObject_t *, const mlv_processed_thumbnail_settings_t *,
    const uint16_t *, unsigned char * );
extern "C" int __real_get_area_average_downscale_thumnail( mlvObject_t *, int, int, int, unsigned char * );
extern "C" void __real_get_area_average_downscale_raw_thumnail( mlvObject_t *, int, int, unsigned char * );
extern "C" void __real_get_fast_subsampled_raw_thumbnail( mlvObject_t *, int, int, unsigned char * );
extern "C" int __real_findMlvWhiteBalanceAtAnalysisLevels( mlvObject_t *, uint64_t, int, int, int *, int *, int );

namespace
{

std::atomic<int> g_armed{ 0 };              // threads with an allocation that has to fail; 0 = the wrap only passes on
thread_local int t_allocationsLeft = 0;     // the allocation of this thread that fails, counted down; 0 = none
thread_local const std::function<void()> *t_beforeTheThrow = nullptr;
thread_local bool t_everyOneAfter = false;  // the ones after it fail too
thread_local int t_throws = 0;              // how many did

std::atomic<int> g_frameWithoutMemory{ -1 };   // the cache-free render of this frame, on any thread, finds none; -1 = no frame
std::atomic<bool> g_everyDecodeOfIt{ false };  // or its first decode only
std::atomic<int> g_throwsOfIt{ 0 };
constexpr int kEveryFrameButTheFirst = -2;     // as such a frame: all of them, without frame 0
std::atomic<int> g_cachefreeRenders{ 0 };      // cache-free renders that were asked for

std::atomic<int> g_liveClones{ 0 };         // copies made minus copies freed
thread_local int t_rendersLeft = 0;         // the same for the renders of a thumbnail

// The n-th allocation that this thread makes through operator new throws, as it does without memory.
struct FailingAllocation
{
    explicit FailingAllocation( int n, const std::function<void()> *beforeTheThrow = nullptr, bool everyOneAfter = false )
    {
        t_allocationsLeft = n;
        t_beforeTheThrow = beforeTheThrow;
        t_everyOneAfter = everyOneAfter;
        t_throws = 0;
        ++g_armed;
    }
    ~FailingAllocation()
    {
        --g_armed;
        t_allocationsLeft = 0;
        t_beforeTheThrow = nullptr;
        t_everyOneAfter = false;
    }
    bool thrown() const { return t_throws > 0; }
};

// While it lives, the decoder throws on one frame each time a cache-free render asks for it, or the first time only.
struct FrameWithoutMemory
{
    FrameWithoutMemory( int frame, bool everyDecode )
    {
        g_throwsOfIt = 0;
        g_everyDecodeOfIt = everyDecode;
        g_frameWithoutMemory = frame;
    }
    ~FrameWithoutMemory() { g_frameWithoutMemory = -1; }
    int throws() const { return g_throwsOfIt.load(); }
};

void throwWhenItsTurnComes()
{
    if( t_rendersLeft > 0 && --t_rendersLeft == 0 ) throw std::runtime_error( "a render that throws" );
}

constexpr uint16_t kPixel = 1000;   // of every synthetic frame that does not ask for another one

void appendLe( QByteArray *to, quint64 value, int bytes )
{
    for( int i = 0; i < bytes; ++i ) to->append( static_cast<char>( ( value >> ( 8 * i ) ) & 0xFF ) );
}

void appendItem( QByteArray *to, mr_item_type type, const QByteArray &payload )
{
    appendLe( to, type, 4 );
    appendLe( to, static_cast<quint64>( payload.size() ), 4 );
    to->append( payload );
}

// One header of a block without bits: every value is the reference.
void appendFlatBlock( QByteArray *to, uint16_t reference )
{
    to->append( static_cast<char>( ( reference >> 8 ) & 0x0F ) );
    to->append( static_cast<char>( reference & 0xFF ) );
}

QByteArray flatFrame( int compression, int width, int height, uint16_t pixel = kPixel )
{
    QByteArray frame;
    if( compression == MOTIONCAM_COMPRESSION_TYPE_LEGACY )
    {
        for( int block = 0; block < width / 16 * height; ++block ) appendFlatBlock( &frame, pixel );
        frame.append( QByteArray( 16, '\0' ) );   // the decoder stops before the last bytes, and no table of offsets follows
        return frame;
    }
    const int blocks = width / 64 * height;       // four for each 64 pixels of four rows
    QByteArray bits, references;
    appendLe( &bits, blocks, 4 );
    appendLe( &references, blocks, 4 );
    for( int i = 0; i < blocks; i += 64 )
    {
        appendFlatBlock( &bits, 0 );
        appendFlatBlock( &references, pixel );
    }
    appendLe( &frame, width, 4 );
    appendLe( &frame, height, 4 );
    appendLe( &frame, 16, 4 );
    appendLe( &frame, 16 + bits.size(), 4 );
    return frame + bits + references + QByteArray( 16, '\0' );
}

// How many decoders read ahead for playback. Their ring also answers the reader of the export and of the float renders, without a decode
// for a frame that it holds. Opening a clip reads frames on threads of its own, and how far those came decides whether the ring keeps the
// next frame that is read. So a row that needs a decode from that reader takes the ring out with 0. Made before the clip: the number is
// fixed once the decoders of an object run.
struct PrefetchDecoders
{
    explicit PrefetchDecoders( int k ) { mlvSetRawUint16PrefetchDecodersForTesting( k ); }
    ~PrefetchDecoders() { mlvSetRawUint16PrefetchDecodersForTesting( -1 ); }
    PrefetchDecoders( const PrefetchDecoders & ) = delete;
    PrefetchDecoders &operator=( const PrefetchDecoders & ) = delete;
};

// A MotionCam clip of flat frames, two or as many as asked for, and the open object for it.
struct McrawClip
{
    QTemporaryDir folder;
    QString path;
    mlvObject_t *video = nullptr;
    processingObject_t *processing = nullptr;
    size_t pixels = 0;

    McrawClip( int compression, int width, int height, int frames = 2, uint16_t pixel = kPixel )
    {
        mlvSetPlaybackAggressivePreviewMode( 0 );
        processingSetPlaybackPreviewMode( 0 );
        path = folder.filePath( QStringLiteral( "flat.mcraw" ) );
        if( !folder.isValid() || !writeFile( path, compression, width, height, frames, pixel ) ) return;
        QByteArray name = path.toLocal8Bit();
        int error = MLV_ERR_NONE;
        char message[256] = {};
        video = initMlvObjectWithMcrawClip( name.data(), MLV_OPEN_FULL, &error, message );
        if( error != MLV_ERR_NONE || !video ) return;
        processing = initProcessingObject();
        setMlvProcessing( video, processing );
        disableMlvCaching( video );
        setMlvCpuCores( video, 1 );
        video->cache_next = 0;
        if( getMlvWidth( video ) == width && getMlvHeight( video ) == height ) pixels = static_cast<size_t>( width ) * height;
        // Opening it may have read frames, and only a first decode takes a claim.
        mlvWaitForRawUint16PrefetchIdleForTesting( video, 10000 );
        mlvCancelPreviewPrefetch( video );
        mlvResetRawUint16PrefetchStats( video );
        if( mlvFrameHealthInit( video ) != 0 ) pixels = 0;
    }
    McrawClip( const McrawClip & ) = delete;
    McrawClip &operator=( const McrawClip & ) = delete;
    ~McrawClip()
    {
        if( video ) freeMlvObject( video );
        if( processing ) freeProcessingObject( processing );
    }

private:
    static bool writeFile( const QString &path, int compression, int width, int height, int frames, uint16_t pixel )
    {
        QByteArray data( MCRAW_CONTAINER_ID, 7 );
        data.append( static_cast<char>( MCRAW_CONTAINER_VERSION ) );
        appendItem( &data, METADATA, "{\"blackLevel\":64,\"whiteLevel\":16383,\"sensorArrangement\":\"rggb\"}" );
        const QByteArray about = "{\"width\":" + QByteArray::number( width ) + ",\"height\":" + QByteArray::number( height )
            + ",\"compressionType\":" + QByteArray::number( compression )
            + ",\"iso\":100,\"exposureTime\":10000000,\"recvdTimestampMs\":1700000000000}";
        std::vector<qint64> offsets( static_cast<size_t>( frames ) );
        for( qint64 &offset : offsets )
        {
            offset = data.size();
            appendItem( &data, BUFFER, flatFrame( compression, width, height, pixel ) );
            appendItem( &data, METADATA, about );
        }
        const qint64 table = data.size();
        for( int i = 0; i < frames; ++i )
        {
            appendLe( &data, static_cast<quint64>( offsets[static_cast<size_t>( i )] ), 8 );
            appendLe( &data, 1000000000ull + 40000000ull * i, 8 );
        }
        appendLe( &data, BUFFER_INDEX, 4 );
        appendLe( &data, 16, 4 );
        appendLe( &data, MCRAW_INDEX_MAGIC_NUMBER, 4 );
        appendLe( &data, static_cast<quint64>( frames ), 4 );
        appendLe( &data, static_cast<quint64>( table ), 8 );
        QFile file( path );
        return file.open( QIODevice::WriteOnly ) && file.write( data ) == data.size();
    }
};

enum Answer { Picture, NoPicture, Escaped };

Answer readFrame( int ( *read )( mlvObject_t *, uint64_t, uint16_t * ), McrawClip &clip, std::vector<uint16_t> *out )
{
    try { return read( clip.video, 0, out->data() ) == 0 ? Picture : NoPicture; }
    catch( ... ) { return Escaped; }
}

bool isFlat( const std::vector<uint16_t> &picture )
{
    return !picture.empty() && std::all_of( picture.begin(), picture.end(), []( uint16_t p ) { return p == kPixel; } );
}

// A reader that a claim holds up for ever ends here instead.
std::function<bool()> after( std::chrono::milliseconds limit )
{
    const auto end = std::chrono::steady_clock::now() + limit;
    return [end]() { return std::chrono::steady_clock::now() >= end; };
}

qint64 committedBytes()
{
    PROCESS_MEMORY_COUNTERS_EX counters = {};
    counters.cb = sizeof counters;
    K32GetProcessMemoryInfo( GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>( &counters ), sizeof counters );
    return static_cast<qint64>( counters.PrivateUsage );
}

bool waitUntil( const std::atomic<bool> &flag )
{
    const auto late = after( std::chrono::seconds( 20 ) );
    while( !flag.load() )
    {
        if( late() ) return false;
        std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
    }
    return true;
}

std::atomic<int> g_rendersToTheThrow{ 0 };     // counted down by each render, on any thread; 0 = none is left to throw in
std::atomic<McrawClip *> g_otherClip{ nullptr };
std::atomic<bool> g_decoderThrew{ false };
std::atomic<int> g_rendersAfterTheThrow{ 0 };

// While it lives, the decoder throws in the n-th render or solve of a measurement, and that render has its picture all the same, as from a
// second decode. The throw is a real one on the thread of the render: a read of another clip, whose decoder finds no memory.
struct ThrowInRender
{
    ThrowInRender( McrawClip &other, int n )
    {
        g_otherClip = &other;
        g_decoderThrew = false;
        g_rendersAfterTheThrow = 0;
        g_rendersToTheThrow = n;
    }
    ~ThrowInRender()
    {
        g_rendersToTheThrow = 0;
        g_decoderThrew = false;
    }
    bool thrown() const { return g_decoderThrew.load(); }
    // The n-th render came and nothing threw in it: such a run proves nothing, and is no run with fewer renders than n either.
    bool missed() const { return g_rendersToTheThrow.load() <= 0 && !thrown(); }
    int rendersAfterIt() const { return g_rendersAfterTheThrow.load(); }
};

// One in the wrap of each call that reads a frame: it counts a start after the throw, and throws at the end of the call whose turn it is.
struct MeasuredRender
{
    MeasuredRender() { if( g_decoderThrew.load() ) ++g_rendersAfterTheThrow; }
    ~MeasuredRender()
    {
        if( g_rendersToTheThrow.load() <= 0 || --g_rendersToTheThrow != 0 ) return;
        McrawClip &other = *g_otherClip.load();
        std::vector<uint16_t> picture( other.pixels );
        const FailingAllocation fails( 1 );
        g_decoderThrew = readFrame( getMlvRawFrameUint16Uncached, other, &picture ) == NoPicture && fails.thrown();
    }
};

std::atomic<bool> g_pictureWithAPatch{ false };
std::atomic<uint32_t> g_decodesOfTheRender{ 0 };

// While it lives, each cache-free render has a dark picture with one neutral pixel that a white balance can be solved on, and the decodes
// of frame 1 are counted. The solve reads the frame again, so it is every decode that comes after the one render of that frame.
struct PictureWithAPatch
{
    PictureWithAPatch()
    {
        mlvResetRawUint16DecodeCountsForTesting( 1 );
        g_decodesOfTheRender = 0;
        g_pictureWithAPatch = true;
    }
    ~PictureWithAPatch()
    {
        g_pictureWithAPatch = false;
        mlvResetRawUint16DecodeCountsForTesting( 0 );
    }
    PictureWithAPatch( const PictureWithAPatch & ) = delete;
    PictureWithAPatch &operator=( const PictureWithAPatch & ) = delete;
    uint32_t decodesOfTheRender() const { return g_decodesOfTheRender.load(); }
    uint32_t decodesOfTheSolve() const { return mlvRawUint16DecodeCountForTesting( 1 ) - decodesOfTheRender(); }

    static void paint( mlvObject_t *video, int frame, int scale, unsigned char *out )
    {
        if( !g_pictureWithAPatch.load() ) return;
        const int width = getMlvWidth( video ) / scale, height = getMlvHeight( video ) / scale;
        std::fill( out, out + width * height * 3, static_cast<unsigned char>( 50 ) );
        std::fill_n( out + ( height / 2 * width + width / 2 ) * 3, 3, static_cast<unsigned char>( 128 ) );
        if( frame == 1 ) g_decodesOfTheRender = mlvRawUint16DecodeCountForTesting( 1 );
    }
};

} // namespace

// The __wrap__Znwy of curve_engine_faults.cpp calls this before each operator new of the program.
// It reads the atomic first and touches no thread_local until a row has armed it. After that, the first touch on a thread can take
// memory, because GCC keeps these variables on the heap here. It takes it with malloc, never with operator new, and the wrapped malloc
// reads atomics and plain variables only. So nothing on that way comes back into this function.
void mcrawThrowWhenItsTurnComes()
{
    if( g_armed.load( std::memory_order_relaxed ) <= 0 ) return;
    if( t_allocationsLeft <= 0 || --t_allocationsLeft != 0 ) return;
    if( t_beforeTheThrow ) ( *t_beforeTheThrow )();
    if( t_everyOneAfter ) t_allocationsLeft = 1;
    ++t_throws;
    throw std::bad_alloc();
}

extern "C" processingObject_t *__wrap_processingCloneForAnalysis( const processingObject_t *processing )
{
    processingObject_t *const clone = __real_processingCloneForAnalysis( processing );
    if( clone ) ++g_liveClones;
    return clone;
}

extern "C" void __wrap_processingFreeClone( processingObject_t *processing )
{
    if( processing ) --g_liveClones;
    __real_processingFreeClone( processing );
}

extern "C" int __wrap_get_area_average_downscale_thumnail_with_processing(
    mlvObject_t *video, int frame, int scale, int cores, processingObject_t *processing,
    const mlv_processed_thumbnail_settings_t *settings, unsigned char *out )
{
    throwWhenItsTurnComes();
    const MeasuredRender measured;
    return __real_get_area_average_downscale_thumnail_with_processing( video, frame, scale, cores, processing, settings, out );
}

extern "C" int __wrap_get_area_average_downscale_thumnail_with_processing_cachefree(
    mlvObject_t *video, int frame, int scale, int cores, processingObject_t *processing,
    const mlv_processed_thumbnail_settings_t *settings, unsigned char *out )
{
    throwWhenItsTurnComes();
    const MeasuredRender measured;
    ++g_cachefreeRenders;
    const int lost = g_frameWithoutMemory.load();
    if( frame != lost && !( lost == kEveryFrameButTheFirst && frame > 0 ) )
    {
        const int answer = __real_get_area_average_downscale_thumnail_with_processing_cachefree(
            video, frame, scale, cores, processing, settings, out );
        if( answer ) PictureWithAPatch::paint( video, frame, scale, out );
        return answer;
    }
    const FailingAllocation fails( 1, nullptr, g_everyDecodeOfIt.load() );
    const int rendered = __real_get_area_average_downscale_thumnail_with_processing_cachefree(
        video, frame, scale, cores, processing, settings, out );
    g_throwsOfIt += t_throws;
    return rendered;
}

extern "C" int __wrap_prepare_area_average_downscale_thumnail_source_cachefree(
    mlvObject_t *video, int frame, int scale, int cores, processingObject_t *processing,
    const mlv_processed_thumbnail_settings_t *settings, uint16_t *out )
{
    throwWhenItsTurnComes();
    const MeasuredRender measured;
    return __real_prepare_area_average_downscale_thumnail_source_cachefree( video, frame, scale, cores, processing, settings, out );
}

extern "C" int __wrap_render_area_average_downscale_thumnail_from_prepared_rgb16(
    int frame, int width, int height, int scale, int cores, processingObject_t *processing, const processingObject_t *levels,
    const mlv_processed_thumbnail_settings_t *settings, const uint16_t *prepared, unsigned char *out )
{
    throwWhenItsTurnComes();
    return __real_render_area_average_downscale_thumnail_from_prepared_rgb16(
        frame, width, height, scale, cores, processing, levels, settings, prepared, out );
}

extern "C" int __wrap_get_area_average_downscale_thumnail( mlvObject_t *video, int frame, int scale, int cores, unsigned char *out )
{
    const MeasuredRender measured;
    return __real_get_area_average_downscale_thumnail( video, frame, scale, cores, out );
}

extern "C" void __wrap_get_area_average_downscale_raw_thumnail( mlvObject_t *video, int frame, int scale, unsigned char *out )
{
    const MeasuredRender measured;
    __real_get_area_average_downscale_raw_thumnail( video, frame, scale, out );
}

extern "C" void __wrap_get_fast_subsampled_raw_thumbnail( mlvObject_t *video, int frame, int scale, unsigned char *out )
{
    const MeasuredRender measured;
    __real_get_fast_subsampled_raw_thumbnail( video, frame, scale, out );
}

extern "C" int __wrap_findMlvWhiteBalanceAtAnalysisLevels( mlvObject_t *video, uint64_t frame, int x, int y, int *kelvin, int *tint, int mode )
{
    const MeasuredRender measured;
    return __real_findMlvWhiteBalanceAtAnalysisLevels( video, frame, x, y, kelvin, tint, mode );
}

// Two seams share the one wrapped operator new: the one of this file and MemoryRefusal of curve_engine_faults.h. A row that arms one of
// them does not move the counters of the other. When both are armed on one thread, which no other row does, this one is asked first,
// and a request that it refuses does not reach the other.
TEST(McrawDecoderThrow, TheTwoSeamsOfOperatorNewDoNotCountForEachOther)
{
    using curve_engine_faults::MemoryRefusal;
    constexpr size_t kBytes = 54321;
    const auto served = []()
    {
        try
        {
            void *volatile p = ::operator new( 16 );
            ::operator delete( p );
            return true;
        }
        catch( const std::bad_alloc & ) { return false; }
    };

    // The other one is armed. The counters of this file stay, also with a count that would be due at once.
    const int throwsBefore = t_throws;
    bool first, second, third;
    t_allocationsLeft = 1;
    {
        const MemoryRefusal other( MemoryRefusal::OperatorNew, 2 );
        first = served();
        second = served();
        third = served();
    }
    const int left = t_allocationsLeft;
    t_allocationsLeft = 0;
    ASSERT_TRUE( first && !second && third );
    ASSERT_EQ( 1, left );
    ASSERT_EQ( throwsBefore, t_throws );

    // This one is armed, while the other waits for a malloc of one size. That malloc is still its first.
    bool thrown, refusedTooEarly, refused;
    void *volatile scratch;
    {
        const MemoryRefusal other( MemoryRefusal::ScratchBuffer, 1, kBytes );
        {
            const FailingAllocation fails( 2 );
            first = served();
            second = served();
            third = served();
            thrown = fails.thrown();
        }
        refusedTooEarly = other.refused();
        scratch = std::malloc( kBytes );
        refused = other.refused();
    }
    std::free( scratch );
    ASSERT_TRUE( first && !second && third && thrown );
    ASSERT_FALSE( refusedTooEarly );
    ASSERT_TRUE( refused && !scratch );

    // Both are armed for the first operator new. The request that this one refuses does not reach the other, which refuses the next.
    {
        const MemoryRefusal other( MemoryRefusal::OperatorNew, 1 );
        {
            const FailingAllocation fails( 1 );
            first = served();
            refusedTooEarly = other.refused();
            second = served();
            thrown = t_throws == 1;
        }
        refused = other.refused();
    }
    ASSERT_TRUE( !first && !second && thrown );
    ASSERT_FALSE( refusedTooEarly );
    ASSERT_TRUE( refused );
}

// Every allocation of both decoders fails once. The frame is not bad after that, and the next read shows it.
TEST(McrawDecoderThrow, AFrameWithoutMemoryIsAskedForAgainAndIsNotBad)
{
    const struct { int compression, allocations; } decoders[] = { { MOTIONCAM_COMPRESSION_TYPE, 6 }, { MOTIONCAM_COMPRESSION_TYPE_LEGACY, 2 } };
    for( const auto &decoder : decoders )
    {
        McrawClip clip( decoder.compression, 128, 64 );
        ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
        for( int n = 1; n <= decoder.allocations + 1; ++n )
        {
            ASSERT_EQ( 0, mlvFrameHealthInit( clip.video ) );
            std::vector<uint16_t> picture( clip.pixels );
            Answer answer;
            bool thrown;
            {
                const FailingAllocation fails( n );
                answer = readFrame( getMlvRawFrameUint16Uncached, clip, &picture );
                thrown = fails.thrown();
            }
            // Control: one allocation more than the decoder makes, and it finds nothing to fail.
            ASSERT_EQ( n <= decoder.allocations, thrown );
            ASSERT_EQ( int( thrown ? NoPicture : Picture ), int( answer ) );
            ASSERT_EQ( 0, mlvFrameIsKnownBad( clip.video, 0 ) );
            ASSERT_EQ( int64_t( 0 ), mlvBadFrameCount( clip.video ) );

            const ReceiptApplier::AnalysisIoScope limit( after( std::chrono::seconds( 5 ) ) );
            std::fill( picture.begin(), picture.end(), uint16_t( 0 ) );
            ASSERT_EQ( int( Picture ), int( readFrame( getMlvRawFrameUint16Uncached, clip, &picture ) ) );
            ASSERT_TRUE( isFlat( picture ) );
        }
    }
}

// Both callers keep the answer in an int64_t and take more than 0 as a picture. So it has to be a failure also where size_t has 32 bits.
TEST(McrawDecoderThrow, TheAnswerAfterAThrowIsAFailureInEveryWidth)
{
    for( const int compression : { int( MOTIONCAM_COMPRESSION_TYPE ), int( MOTIONCAM_COMPRESSION_TYPE_LEGACY ) } )
    {
        QByteArray frame = flatFrame( compression, 128, 64 );
        const uint32_t size = static_cast<uint32_t>( frame.size() );
        frame.append( QByteArray( 64, '\0' ) );   // the slack behind a frame that the reader of a clip adds
        std::vector<uint16_t> picture( 128 * 64 );
        const auto decode = [&]()
        {
            return mr_decode_video_frame( reinterpret_cast<uint8_t *>( picture.data() ), reinterpret_cast<uint8_t *>( frame.data() ),
                                          size, 128, 64, compression );
        };
        ASSERT_TRUE( decode() > 0 && isFlat( picture ) );
        size_t answer = 1;
        int reason = 0;
        {
            const FailingAllocation fails( 1 );
            errno = 0;
            answer = decode();
            reason = errno;
            ASSERT_TRUE( fails.thrown() );
        }
        ASSERT_EQ( int64_t( 0 ), static_cast<int64_t>( static_cast<uint32_t>( answer ) ) );
        ASSERT_EQ( ENOMEM, reason );
    }
}

// Bytes that the decoder refuses are still the frame's fault.
TEST(McrawDecoderThrow, ControlAFrameThatTheDecoderRefusesIsBad)
{
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    clip.video->RAWI.xRes = 192;   // wider than what is encoded
    std::vector<uint16_t> picture( 192 * 64 );
    const Answer answer = readFrame( getMlvRawFrameUint16Uncached, clip, &picture );
    clip.video->RAWI.xRes = 128;
    ASSERT_EQ( int( NoPicture ), int( answer ) );
    ASSERT_EQ( 1, mlvFrameIsKnownBad( clip.video, 0 ) );
}

// 64 failed reads of a frame of 0.9 MB. The packed frame of each one stayed before.
TEST(McrawDecoderThrow, AFailedReadKeepsNoPackedFrame)
{
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 1024, 512 );
    ASSERT_EQ( size_t( 1024 * 512 ), clip.pixels );
    std::vector<uint16_t> picture( clip.pixels );
    ASSERT_EQ( int( Picture ), int( readFrame( getMlvRawFrameUint16Uncached, clip, &picture ) ) );
    const qint64 before = committedBytes();
    ASSERT_TRUE( before > 0 );
    for( int i = 0; i < 64; ++i )
    {
        ASSERT_EQ( 0, mlvFrameHealthInit( clip.video ) );
        const FailingAllocation fails( 1 );
        ASSERT_TRUE( readFrame( getMlvRawFrameUint16Uncached, clip, &picture ) != Picture && fails.thrown() );
    }
    const qint64 grown = committedBytes() - before;
    ASSERT_TRUE( grown < 16 * 1024 * 1024 );
}

// The foreground reader of playback tells the prefetch threads which frame it decodes. A note that stays costs 250 ms for each read.
TEST(McrawDecoderThrow, AFailedReadOfPlaybackLeavesNoClaimToWaitFor)
{
    const PrefetchDecoders one( 1 );
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    clip.video->playback_scale_factor_active = 1;
    ASSERT_EQ( 1, mlvRawUint16PrefetchAllowedForTesting( clip.video ) );
    std::vector<uint16_t> picture( clip.pixels );
    {
        const FailingAllocation fails( 1 );
        ASSERT_TRUE( readFrame( getMlvRawFrameUint16, clip, &picture ) != Picture && fails.thrown() );
    }
    ASSERT_EQ( 0, mlvFrameHealthInit( clip.video ) );   // this row is about the other claim
    ASSERT_EQ( int( Picture ), int( readFrame( getMlvRawFrameUint16, clip, &picture ) ) );
    ASSERT_TRUE( isFlat( picture ) );
    mlvRawUint16PrefetchStats_t stats;
    getMlvRawUint16PrefetchStats( clip.video, &stats );
    ASSERT_EQ( uint64_t( 0 ), stats.fg_inflight_waits );
    ASSERT_TRUE( mlvWaitForRawUint16PrefetchIdleForTesting( clip.video, 10000 ) );
    mlvCancelPreviewPrefetch( clip.video );
}

// Two readers of one frame. The first holds its claim when it throws, and the second one is already waiting for it.
TEST(McrawDecoderThrow, AReaderThatWaitsForTheFrameDecodesItItself)
{
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    std::atomic<bool> inTheDecoder{ false }, waits{ false };
    bool sawItWait = false, thrown = false;
    std::vector<uint16_t> first( clip.pixels ), second( clip.pixels );
    Answer firstAnswer = Picture, secondAnswer = Escaped;
    const std::function<void()> untilTheOtherWaits = [&]() { inTheDecoder = true; sawItWait = waitUntil( waits ); };
    std::thread reader( [&]()
    {
        const FailingAllocation fails( 1, &untilTheOtherWaits );
        firstAnswer = readFrame( getMlvRawFrameUint16Uncached, clip, &first );
        thrown = fails.thrown();
    } );
    const bool started = waitUntil( inTheDecoder );
    {
        // While the claim is taken, the wait for it is the only place that asks this.
        const auto late = after( std::chrono::seconds( 10 ) );
        const ReceiptApplier::AnalysisIoScope limit( [&]() { waits = true; return late(); } );
        secondAnswer = readFrame( getMlvRawFrameUint16Uncached, clip, &second );
    }
    reader.join();
    ASSERT_TRUE( started && sawItWait && thrown );
    ASSERT_TRUE( firstAnswer != Picture );
    ASSERT_EQ( int( Picture ), int( secondAnswer ) );
    ASSERT_TRUE( isFlat( second ) );
    ASSERT_EQ( int64_t( 0 ), mlvBadFrameCount( clip.video ) );
}

// The meter reads frames 1, 4 and 6 of nine. One of them that the decoder threw on each time is not a frame that the clip lacks.
TEST(McrawDecoderThrow, AMeterThatLosesASampleToTheDecoderFails)
{
    const auto meter = []( McrawClip &clip, int *samples )
    {
        lookassist::LookAssistStats stats;
        try { return ReceiptApplier::lookAssistDisplayMeter( clip.video, 0, 6, 1, &stats, samples ) ? int( Picture ) : int( NoPicture ); }
        catch( const std::exception & ) { return int( Escaped ); }
    };
    // Also when only the first decode throws, and a later one of the same render has the picture: the caller could not use the answer.
    for( const bool everyDecode : { true, false } )
    {
        McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
        ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
        ASSERT_EQ( 9, int( getMlvFrames( clip.video ) ) );
        const FrameWithoutMemory lost( 4, everyDecode );
        int samples = 0;
        const int answer = meter( clip, &samples );
        ASSERT_TRUE( everyDecode ? lost.throws() > 1 : lost.throws() == 1 );
        ASSERT_EQ( int( Escaped ), answer );
        ASSERT_EQ( 0, samples );
        ASSERT_EQ( int64_t( 0 ), mlvBadFrameCount( clip.video ) );
    }
    // Control: a sample that is a bad frame is missing, and the other two answer, as before.
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    ASSERT_EQ( 1, mlvMarkFrameBad( clip.video, 4 ) );
    int samples = 0;
    ASSERT_EQ( int( Picture ), meter( clip, &samples ) );
    ASSERT_EQ( 2, samples );
}

// The batch path went on without the meter when it had no answer. The exception has to reach the catch of the batch instead.
TEST(McrawDecoderThrow, ABatchClipWhoseMeterLostASampleGetsNoGrade)
{
    for( const bool fails : { false, true } )
    {
        McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
        ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
        ReceiptSettings receipt;
        receipt.setLookAssistEnabled( true );
        const int exposure = receipt.exposure();
        int answer = Escaped, throws = 0;
        {
            const FrameWithoutMemory lost( fails ? 4 : -1, true );
            try { answer = ReceiptApplier::applyHeadlessLookAssist( &receipt, clip.video, clip.processing, 0 ) ? Picture : NoPicture; }
            catch( const std::exception & ) {}
            throws = lost.throws();
        }
        ASSERT_EQ( fails, throws > 0 );
        ASSERT_EQ( int( fails ? Escaped : Picture ), answer );
        if( fails ) ASSERT_EQ( exposure, receipt.exposure() );
    }
}

// Not every render of an analysis says that it lost its frame, so one throw anywhere in it is enough, also when the next decode has the
// picture: in the meter (frame 4), or in the other renders (frame 0). Nothing of the analysis stays, in the receipt or in the answer.
TEST(McrawDecoderThrow, ABatchClipInWhoseAnalysisTheDecoderThrewOnceGetsNoGrade)
{
    for( const int frame : { 4, 0 } )
    {
        McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
        ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
        ReceiptSettings receipt;
        receipt.setLookAssistEnabled( true );
        ReceiptSettings before = receipt;
        ReceiptApplier::AnalysisResult decision;
        const FrameWithoutMemory lost( frame, false );
        int answer = Escaped;
        try { answer = ReceiptApplier::applyHeadlessLookAssist( &receipt, clip.video, clip.processing, 0, false, &decision ) ? Picture : NoPicture; }
        catch( const std::exception & ) {}
        ASSERT_TRUE( lost.throws() > 0 );
        ASSERT_EQ( int( Escaped ), answer );
        ASSERT_TRUE( decision.scene.isEmpty() );
        ASSERT_EQ( before.lookAssistBaselineValid(), receipt.lookAssistBaselineValid() );
        ASSERT_EQ( before.exposure(), receipt.exposure() );
        ASSERT_EQ( before.temperature(), receipt.temperature() );
        ASSERT_EQ( before.rawWhite(), receipt.rawWhite() );
    }
}

namespace
{

enum Light { Night, Daylight, DaylightWithoutASurface };

// The level of the frames and the balance that they are shown at. The first one is black in the picture.
struct Look
{
    uint16_t pixel = kPixel;
    int kelvin = 6000;
};

struct BatchRun
{
    int answer = Escaped;
    bool thrown = false;
    int rendersAfterIt = 0;
    QByteArray log;
};

// One batch analysis of a flat clip, in whose n-th render the decoder throws. A clip that records daylight and has no surface that the
// white balance can trust is analysed a second time, in master's pass, from inside of the first one.
BatchRun analyseWithAThrowIn( int n, Light light, const Look &look, McrawClip &other )
{
    struct RefineOff
    {
        const bool off;
        explicit RefineOff( bool set ) : off( set ) { if( off ) qputenv( "MLVAPP_LOOK_ASSIST_REFINE_DAYLIGHT", "0" ); }
        ~RefineOff() { if( off ) qunsetenv( "MLVAPP_LOOK_ASSIST_REFINE_DAYLIGHT" ); }
    } const refine( light == DaylightWithoutASurface );
    BatchRun run;
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9, look.pixel );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    if( light != Night ) clip.video->LENS.aperture = 800;   // f/8 with ISO 100 and 1/100 s
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( true );
    receipt.setTemperature( look.kelvin );
    processingSetWhiteBalance( clip.processing, look.kelvin, 0.0 );
    QFile log( clip.folder.filePath( QStringLiteral( "look_assist.log" ) ) );
    BatchLogger::init( log.fileName() );
    {
        const ThrowInRender decoder( other, n );
        try { run.answer = ReceiptApplier::applyHeadlessLookAssist( &receipt, clip.video, clip.processing, 0 ) ? Picture : NoPicture; }
        catch( const std::exception & ) {}
        ASSERT_FALSE( decoder.missed() );
        run.thrown = decoder.thrown();
        run.rendersAfterIt = decoder.rendersAfterIt();
    }
    BatchLogger::shutdown();
    if( log.open( QIODevice::ReadOnly ) ) run.log = log.readAll();
    return run;
}

constexpr int kMoreRendersThanAnyAnalysis = 400;

// A flat clip that the analysis takes for daylight, and in which it finds no surface to balance on: dark in the raw thumbnail, lit in the
// picture, and with a cast. Which level and which balance that is depends on the colour of the render, so it is looked for.
Look daylightWithoutASurface( McrawClip &other )
{
    for( const int kelvin : { 6000, 2500, 10000 } )
    {
        for( const int pixel : { 2400, 2800, 3200, 3600, 4000 } )
        {
            const Look look{ static_cast<uint16_t>( pixel ), kelvin };
            const BatchRun healthy = analyseWithAThrowIn( kMoreRendersThanAnyAnalysis, DaylightWithoutASurface, look, other );
            if( healthy.answer == Picture && healthy.log.contains( "daylight_fallback_to_master" ) )
            {
                std::printf( "[throw] daylight pixel=%d kelvin=%d\n", pixel, kelvin );
                return look;
            }
            std::printf( "[throw] no fallback pixel=%d kelvin=%d:\n%s\n", pixel, kelvin, healthy.log.constData() );
        }
    }
    minitest::fail( __FILE__, __LINE__, "daylightWithoutASurface", "no clip of these is analysed again in master's pass" );
}

} // namespace

// The analysis asks before each render whether it goes on, for its time budget. After a throw of the decoder it does not, whichever
// render that was in: its answer is thrown away at the end.
TEST(McrawDecoderThrow, ABatchAnalysisStartsNoRenderAfterAThrow)
{
    McrawClip other( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), other.pixels );
    const Look daylight = daylightWithoutASurface( other );
    for( const Light light : { Night, Daylight, DaylightWithoutASurface } )
    {
        int renders = 0;
        for( int n = 1; n < kMoreRendersThanAnyAnalysis; ++n )
        {
            const BatchRun run = analyseWithAThrowIn( n, light, light == Night ? Look{} : daylight, other );
            if( !run.thrown )
            {
                ASSERT_EQ( int( Picture ), run.answer );   // control: more renders than there are, so nothing threw
                const bool daylit = run.log.contains( "daylight_gate=pass" ) || run.log.contains( "daylight_fallback_to_master" );
                ASSERT_EQ( light != Night, daylit );
                break;
            }
            ++renders;
            ASSERT_EQ( int( Escaped ), run.answer );
            if( run.rendersAfterIt != 0 ) std::printf( "[throw] light=%d render=%d after=%d\n", int( light ), n, run.rendersAfterIt );
            ASSERT_EQ( 0, run.rendersAfterIt );
        }
        ASSERT_TRUE( renders >= 5 && renders < kMoreRendersThanAnyAnalysis - 1 );
    }
}

// The pass inside of the first one knew nothing of a throw before it, so it ran to its end and said that a grade was applied.
TEST(McrawDecoderThrow, ABatchAnalysisThatThrewWritesNoAppliedLineFromMastersPass)
{
    McrawClip other( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), other.pixels );
    const Look daylight = daylightWithoutASurface( other );
    const BatchRun healthy = analyseWithAThrowIn( kMoreRendersThanAnyAnalysis, DaylightWithoutASurface, daylight, other );
    ASSERT_FALSE( healthy.thrown );   // control: the pass runs and writes its line
    ASSERT_TRUE( healthy.log.contains( "daylight_fallback_to_master" ) );
    ASSERT_TRUE( healthy.log.contains( "LOOK_ASSIST applied" ) && healthy.log.contains( "masterScenePass=true" ) );
    int renders = 0, applied = 0;
    for( int n = 1; n < kMoreRendersThanAnyAnalysis; ++n )
    {
        const BatchRun run = analyseWithAThrowIn( n, DaylightWithoutASurface, daylight, other );
        if( !run.thrown ) break;
        ++renders;
        applied += run.log.contains( "LOOK_ASSIST applied" );
    }
    ASSERT_TRUE( renders >= 5 );
    ASSERT_EQ( 0, applied );
}

namespace
{

struct ThumbnailRun
{
    bool over = false;   // the job has ended, and everything that it queued was given out
    int delivered = 0;
};

// One job for a clip, through the queue and the threads of the worker. The job holds a copy of the callback until it has ended, and what
// it queued holds one until it was given out, so with no copy left nothing can come any more. A second job behind this one would not
// show that: the worker has two threads. The 60 s only end the row; a run that needs them is not over.
ThumbnailRun runThumbnailJob( const McrawClip &clip, const std::function<bool()> &threw )
{
    ThumbnailRun run;
    QObject receiver;
    const auto held = std::make_shared<int>( 0 );
    SessionThumbnailLookAssistWorker worker;
    worker.setCallback( &receiver, [&run, held]( const SessionThumbnailLookAssistWorker::Result & ) { ++run.delivered; } );
    const long idle = held.use_count();
    SessionThumbnailLookAssistWorker::Job job;
    job.clipPtrKey = 1;
    job.clipPath = clip.path;
    job.initialReceipt.setLookAssistEnabled( true );
    worker.enqueue( job );
    const auto late = after( std::chrono::seconds( 60 ) );
    while( !run.over && !late() )
    {
        QCoreApplication::processEvents();
        run.over = ( threw() || run.delivered ) && held.use_count() == idle;
        if( !run.over ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
    }
    worker.shutdown();
    return run;
}

} // namespace

// The same for the job of a thumbnail, whose cancel question every render asks.
TEST(McrawDecoderThrow, AThumbnailJobStartsNoRenderAfterAThrow)
{
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
    McrawClip other( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    ASSERT_EQ( size_t( 128 * 64 ), other.pixels );
    int renders = 0;
    for( int n = 1; n < kMoreRendersThanAnyAnalysis; ++n )
    {
        const ThrowInRender decoder( other, n );
        const ThumbnailRun run = runThumbnailJob( clip, [&decoder]() { return decoder.thrown(); } );
        ASSERT_TRUE( run.over );
        ASSERT_FALSE( decoder.missed() );
        if( !decoder.thrown() )
        {
            ASSERT_EQ( 1, run.delivered );   // control: more renders than there are, so nothing threw
            break;
        }
        ++renders;
        ASSERT_EQ( 0, run.delivered );
        if( decoder.rendersAfterIt() != 0 ) std::printf( "[throw] thumbnail render=%d after=%d\n", n, decoder.rendersAfterIt() );
        ASSERT_EQ( 0, decoder.rendersAfterIt() );
    }
    ASSERT_TRUE( renders >= 5 && renders < kMoreRendersThanAnyAnalysis - 1 );
}

// The thumbnail of an imported clip, through its own queue and threads: no result comes back for a clip without a measurement.
TEST(McrawDecoderThrow, AThumbnailWhoseMeterLostASampleIsNotDelivered)
{
    for( const bool fails : { false, true } )
    {
        McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
        ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
        const FrameWithoutMemory lost( fails ? 4 : -1, true );
        const ThumbnailRun run = runThumbnailJob( clip, [&lost]() { return lost.throws() > 0; } );
        ASSERT_TRUE( run.over );
        ASSERT_EQ( fails, lost.throws() > 0 );
        ASSERT_EQ( fails ? 0 : 1, run.delivered );
    }
}

// A render that reads its frame as float gets no status: after a throw it paints black and says nothing. The call of the window that asked
// for it fails all the same.
TEST(McrawDecoderThrow, ACallOfTheWindowFailsWhenItsPictureIsBlackAfterAThrow)
{
    const PrefetchDecoders none( 0 );
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    for( const bool lost : { false, true } )
    {
        look_assist_pump::AnalysisPump pump;
        std::vector<unsigned char> thumb( ( 128 / 6 ) * ( 64 / 6 ) * 3, 1 );
        bool thrown = false;
        const bool answered = pump.call( std::chrono::steady_clock::time_point::max(), [&]()
        {
            const FailingAllocation fails( lost ? 1 : 0, nullptr, lost );
            get_area_average_downscale_raw_thumnail( clip.video, 0, 6, thumb.data() );
            thrown = fails.thrown();
        } );
        ASSERT_EQ( lost, thrown );
        ASSERT_EQ( lost, std::all_of( thumb.begin(), thumb.end(), []( unsigned char p ) { return p == 0; } ) );
        ASSERT_EQ( !lost, answered );
        ASSERT_EQ( lost ? 1ull : 0ull, pump.failedCalls() );
    }
}

// A call of the window takes memory itself before its measurement begins, and that exception went up through the window in front of the
// count, past the undo and past the end of the session. Each of those allocations fails once here, on both routes. The measurement below
// holds more than a std::function has room for, as those of the window do, so handing it over is one of them.
TEST(McrawDecoderThrow, ACallOfTheWindowThatFindsNoMemoryToStartWithIsAFailedCall)
{
    look_assist_pump::AnalysisWorker worker;
    for( const bool onTheWorker : { false, true } )
    {
        int refused = 0;
        for( int n = 1; n <= 20; ++n )
        {
            look_assist_pump::AnalysisPump pump;
            if( onTheWorker ) pump.beginSession( &worker );
            int a = 0, b = 0, c = 0, d = 0;
            bool answered = false, escaped = false, thrown;
            {
                const FailingAllocation fails( n );
                try { answered = pump.call( std::chrono::steady_clock::time_point::max(), [&a, &b, &c, &d]() { a = b = c = d = 1; } ); }
                catch( ... ) { escaped = true; }
                thrown = fails.thrown();
            }
            const bool again = pump.call( std::chrono::steady_clock::time_point::max(), []() {} );
            if( onTheWorker ) pump.endSession();
            ASSERT_FALSE( escaped );
            ASSERT_EQ( !thrown, answered );
            ASSERT_EQ( thrown ? 0 : 4, a + b + c + d );
            ASSERT_EQ( thrown ? 1ull : 0ull, pump.failedCalls() );
            ASSERT_TRUE( again );
            if( !thrown ) break;
            ++refused;
        }
        std::printf( "[throw] worker=%d allocations before a measurement=%d\n", int( onTheWorker ), refused );
        ASSERT_EQ( onTheWorker, refused >= 2 );   // what the worker needs to be asked; the other route needs none
        ASSERT_TRUE( refused < 20 );
    }
}

// The cleanup of an analysis thread has to come back later while a thread is counted, or while a session is open, and that takes memory.
// Without it nothing gets out, and the clip does not stay in progress.
TEST(McrawDecoderThrow, AQueuedCleanupThatFindsNoMemoryToComeBackWithIsGivenUp)
{
    look_assist_pump::AnalysisWorker worker;
    for( const bool inASession : { false, true } )
    {
        int refused = 0;
        for( int n = 1; n <= 20; ++n )
        {
            QObject window;
            look_assist_pump::AnalysisPump pump;
            if( inASession ) pump.beginSession( &worker );
            int ran = 0, lost = 0;
            bool escaped = false, thrown;
            {
                const FailingAllocation fails( n );
                try { pump.runWhenIdle( &window, []() { return true; }, [&ran]() { ++ran; }, [&lost]() { ++lost; } ); }
                catch( ... ) { escaped = true; }
                thrown = fails.thrown();
            }
            const auto held = inASession ? pump.endSession().size() : 0;
            ASSERT_FALSE( escaped );
            ASSERT_EQ( 0, ran );
            ASSERT_EQ( thrown ? 1 : 0, lost );
            ASSERT_EQ( inASession && !thrown ? 1 : 0, static_cast<int>( held ) );
            if( !thrown ) break;
            ++refused;
        }
        ASSERT_TRUE( refused >= 1 && refused < 20 );
    }
}

// The moving look refuses a curve with a missing reading. After a throw it does not measure the rest of the clip for that either.
TEST(McrawDecoderThrow, TheMovingLookStopsAtAFrameThatTheDecoderThrewOn)
{
    for( const bool fails : { false, true } )
    {
        McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
        ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
        const FrameWithoutMemory lost( fails ? 4 : -1, true );
        lookassist::LookAssistDynamicConfig config;
        config.sampleIntervalSeconds = 0.055;   // every frame at 25 a second; up to 0.05 is not taken
        lookassist::LookAssistKeyframeCurve curve;
        int readings = 0, wanted = 0;
        const bool sampled = ReceiptApplier::sampleDynamicLookAssistCurve( clip.video, clip.processing, 0, 8,
            lookassist::LookAssistKeyframe{ 0, 140, 5600, 0 }, lookassist::LookAssistWhiteBalanceBounds{}, 6, 1, config, &curve, nullptr,
            [&]( int done, int all ) { readings = done; wanted = all; } );
        ASSERT_EQ( fails, lost.throws() > 0 );
        ASSERT_TRUE( wanted > 6 );
        ASSERT_TRUE( fails ? readings < wanted : readings == wanted );
        ASSERT_FALSE( fails && ( sampled || !curve.isEmpty() ) );
    }
}

// A render that has its picture from a second decode says nothing of the throw in the first one. The sample ends there all the same: the
// solve of its white balance would read the frame again for a curve that is refused.
TEST(McrawDecoderThrow, TheMovingLookSolvesNoBalanceAfterAThrow)
{
    const PrefetchDecoders none( 0 );
    McrawClip other( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), other.pixels );
    for( const bool fails : { false, true } )
    {
        McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
        ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
        lookassist::LookAssistDynamicConfig config;
        config.sampleIntervalSeconds = 0.055;
        lookassist::LookAssistKeyframeCurve curve;
        const PictureWithAPatch picture;
        const ThrowInRender decoder( other, fails ? 2 : kMoreRendersThanAnyAnalysis );   // the anchor is the first, frame 1 the second
        const bool sampled = ReceiptApplier::sampleDynamicLookAssistCurve( clip.video, clip.processing, 0, 8,
            lookassist::LookAssistKeyframe{ 0, 140, 5600, 0 }, lookassist::LookAssistWhiteBalanceBounds{}, 8, 1, config, &curve );
        ASSERT_FALSE( decoder.missed() );
        ASSERT_EQ( fails, decoder.thrown() );
        ASSERT_TRUE( picture.decodesOfTheRender() > 0 );
        ASSERT_EQ( !fails, picture.decodesOfTheSolve() > 0 );   // control: a healthy sample solves on the patch
        ASSERT_FALSE( fails && ( sampled || !curve.isEmpty() ) );
    }
}

// The copy of the receipt that an analysis can fall back on needs memory. A clip without Look Assist has no analysis and needs none, and
// when the copy cannot be made, the answer of an older analysis does not stay either.
TEST(McrawDecoderThrow, TheCopyOfTheReceiptIsMadeForAnAnalysisOnlyAndLeavesNoOlderAnswer)
{
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    for( const bool enabled : { false, true } )
    {
        ReceiptSettings receipt;
        receipt.setLookAssistEnabled( enabled );
        ReceiptApplier::AnalysisResult decision;
        decision.measuredAnchor = 42;
        int answer = Escaped;
        bool thrown = false;
        {
            const FailingAllocation fails( 1 );
            try { answer = ReceiptApplier::applyHeadlessLookAssist( &receipt, clip.video, clip.processing, 0, false, &decision ) ? Picture : NoPicture; }
            catch( const std::exception & ) {}
            thrown = fails.thrown();
        }
        ASSERT_EQ( -1, decision.measuredAnchor );
        ASSERT_EQ( enabled, thrown );
        ASSERT_EQ( int( enabled ? Escaped : NoPicture ), answer );
    }
}

// Two threads share the frames. The one that comes first to its render waits for the other, or it could lose its frame before the other
// has one. The second waits until the first has lost its own frame, and then it starts no decode: one render for the anchor and one for
// the first thread.
TEST(McrawDecoderThrow, AnotherThreadOfTheMovingLookStartsNoDecodeAfterAThrow)
{
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
    McrawClip second( MOTIONCAM_COMPRESSION_TYPE, 128, 64, 9 );
    ASSERT_EQ( size_t( 128 * 64 ), clip.pixels );
    ASSERT_EQ( size_t( 128 * 64 ), second.pixels );
    const FrameWithoutMemory lost( kEveryFrameButTheFirst, true );
    lookassist::LookAssistDynamicConfig config;
    config.sampleIntervalSeconds = 0.055;
    lookassist::LookAssistKeyframeCurve curve;
    const std::thread::id caller = std::this_thread::get_id();
    std::atomic<int> atTheRender{ 0 };
    std::atomic<bool> bothAreThere{ false }, met{ false }, oneIsLost{ false }, waited{ false };
    const auto question = [&]()
    {
        // The second question of a sampler thread is the one directly before its first render.
        thread_local int asked = 0;
        if( std::this_thread::get_id() == caller || ++asked != 2 ) return false;
        if( atTheRender.fetch_add( 1 ) == 0 ) met = waitUntil( bothAreThere );
        else
        {
            bothAreThere = true;
            waited = waitUntil( oneIsLost );
        }
        return false;
    };
    const int before = g_cachefreeRenders.load();
    const bool sampled = ReceiptApplier::sampleDynamicLookAssistCurve( clip.video, clip.processing, 0, 8,
        lookassist::LookAssistKeyframe{ 0, 140, 5600, 0 }, lookassist::LookAssistWhiteBalanceBounds{}, 6, 2, config, &curve, question,
        [&]( int, int ) { oneIsLost = true; }, { second.video } );
    ASSERT_TRUE( met.load() && waited.load() );
    ASSERT_TRUE( lost.throws() > 0 );
    ASSERT_FALSE( sampled || !curve.isEmpty() );
    ASSERT_EQ( 2, g_cachefreeRenders.load() - before );
}

// The export converted the buffer without a look at the answer of the read. The encoder of this program refuses every frame, so its
// message is the proof that a frame came as far as the conversion.
TEST(McrawDecoderThrow, AJpeg2000ExportStopsAtAFrameThatWasNotRead)
{
    const PrefetchDecoders none( 0 );
    McrawClip clip( MOTIONCAM_COMPRESSION_TYPE, 1024, 512 );
    ASSERT_EQ( size_t( 1024 * 512 ), clip.pixels );
    QFile file( clip.folder.filePath( QStringLiteral( "export.bin" ) ) );
    FILE *const out = std::fopen( file.fileName().toLocal8Bit().constData(), "wb" );
    ASSERT_TRUE( out != nullptr );
    char read[256] = {}, unread[256] = {};
    const auto save = [&]( char *message )
    {
        return saveMlvAVFrame( clip.video, out, 0, MLV_JP2K_HIGH, 0, 1, 0, nullptr, message );
    };
    const int control = save( read );
    const qint64 before = committedBytes();
    int refused = 0, thrown = 0;
    for( int i = 0; i < 64; ++i )
    {
        const FailingAllocation fails( 1 );
        refused += save( unread ) == 1;
        thrown += fails.thrown();
    }
    const qint64 grown = committedBytes() - before;
    std::fclose( out );
    ASSERT_EQ( 1, control );
    ASSERT_EQ( std::string( "JPEG2000 encoding failed" ), std::string( read ) );
    ASSERT_EQ( 64, thrown );
    ASSERT_EQ( 64, refused );
    ASSERT_EQ( std::string( "Could not decompress frame #0" ), std::string( unread ) );
    ASSERT_TRUE( grown < 16 * 1024 * 1024 );
    ASSERT_EQ( qint64( 0 ), file.size() );

    // A frame that the ring holds was read before, so an export without memory for a decode goes on with it. The ring keeps it from the
    // second read on, whatever the threads of the opening did.
    const PrefetchDecoders one( 1 );
    McrawClip held( MOTIONCAM_COMPRESSION_TYPE, 128, 64 );
    ASSERT_EQ( size_t( 128 * 64 ), held.pixels );
    ASSERT_EQ( 1, mlvRawUint16PrefetchAllowedForTesting( held.video ) );   // MLVAPP_DISABLE_RAW_UINT16_PREFETCH takes the ring out as well
    std::vector<uint16_t> picture( held.pixels );
    for( int i = 0; i < 2; ++i ) ASSERT_EQ( int( Picture ), int( readFrame( getMlvRawFrameUint16, held, &picture ) ) );
    std::fill( picture.begin(), picture.end(), uint16_t( 0 ) );
    FILE *const again = std::fopen( file.fileName().toLocal8Bit().constData(), "wb" );
    ASSERT_TRUE( again != nullptr );
    char fromTheRing[256] = {};
    int answer = 0, saved = 0;
    bool decoded = true;
    {
        const FailingAllocation fails( 1 );
        answer = readFrame( getMlvRawFrameUint16, held, &picture );
        saved = saveMlvAVFrame( held.video, again, 0, MLV_JP2K_HIGH, 0, 1, 0, nullptr, fromTheRing );
        decoded = fails.thrown();
    }
    std::fclose( again );
    ASSERT_FALSE( decoded );
    ASSERT_EQ( int( Picture ), answer );
    ASSERT_TRUE( isFlat( picture ) );
    ASSERT_EQ( 1, saved );
    ASSERT_EQ( std::string( "JPEG2000 encoding failed" ), std::string( fromTheRing ) );
}

namespace
{

// What a measurement leaves behind on this thread when its n-th render throws, for n = 1, 2, ... up to the last render that it makes.
// The read-only mark has to be as it was: a measurement inside another one finds it on, and must not take it off.
void leavesNothingWhereverItThrows( const char *what, const std::function<void()> &measure, int readOnlyBefore = 0, int atMost = 64 )
{
    int renders = 0;
    for( int n = 1; n <= atMost; ++n )
    {
        const int clones = g_liveClones.load();
        t_rendersLeft = n;
        llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( readOnlyBefore );
        try { measure(); }
        catch( const std::runtime_error & ) {}
        const bool thrown = t_rendersLeft == 0;
        t_rendersLeft = 0;
        const int left = g_liveClones.load() - clones;
        const int readOnly = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( 0 );
        minitest::note_assertion();
        if( left != 0 || readOnly != readOnlyBefore )
        {
            minitest::fail( __FILE__, __LINE__, what, "render " + std::to_string( n ) + " copies left=" + std::to_string( left )
                + " read-only before=" + std::to_string( readOnlyBefore ) + " after=" + std::to_string( readOnly ) );
        }
        if( !thrown ) break;
        ++renders;
    }
    if( renders == 0 ) minitest::fail( __FILE__, __LINE__, what, "no render threw: the seam is not in this path" );
}

} // namespace

TEST(LookAssistThrowOwnership, AMeasurementThatThrowsFreesItsCopyOfTheSettings)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    ASSERT_TRUE( fixture.applyReceipt( &error ) );
    mlvObject_t *const video = fixture.video();
    const int scale = 4, width = fixture.width() / scale, height = fixture.height() / scale;
    ASSERT_TRUE( width > 0 && height > 0 );
    std::vector<unsigned char> thumb( static_cast<size_t>( width ) * height * 3 );

    leavesNothingWhereverItThrows( "the display meter", [&]()
    {
        lookassist::LookAssistStats stats;
        ReceiptApplier::lookAssistDisplayMeter( video, 0, scale, 1, &stats );
    } );
    leavesNothingWhereverItThrows( "the picture at an exposure", [&]()
    {
        ReceiptApplier::processedThumbnailAtExposure( video, 0, scale, 1, 1.0, thumb.data() );
    } );
    for( const bool isolated : { false, true } )
    {
        leavesNothingWhereverItThrows( "the picture at a balance", [&]()
        {
            ReceiptApplier::processedThumbnailAtBalance( video, 0, scale, 1, 1.0, 5600, 0, isolated, thumb.data() );
        } );
        leavesNothingWhereverItThrows( "the renderer of the balance", [&]()
        {
            const auto render = ReceiptApplier::lookAssistBalanceRenderer( video, 0, scale, width, height, 1, isolated );
            lookassist::LookAssistRenderedPicture picture;
            render( 1.0, 5600, 0, &picture );
        } );
    }
    leavesNothingWhereverItThrows( "the dynamic curve", [&]()
    {
        lookassist::LookAssistDynamicConfig config;
        config.sampleIntervalSeconds = 0.01;
        lookassist::LookAssistKeyframeCurve curve;
        ReceiptApplier::sampleDynamicLookAssistCurve( video, fixture.processing(), 0, 1, lookassist::LookAssistKeyframe{ 0, 140, 5600, 0 },
            lookassist::LookAssistWhiteBalanceBounds{}, scale, 1, config, &curve );
    } );
}

TEST(LookAssistThrowOwnership, AMeasurementInsideAReadOnlyOneLeavesTheMarkOn)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    ASSERT_TRUE( fixture.applyReceipt( &error ) );
    mlvObject_t *const video = fixture.video();
    const int scale = 4, width = fixture.width() / scale, height = fixture.height() / scale;
    ASSERT_TRUE( width > 0 && height > 0 );
    std::vector<unsigned char> thumb( static_cast<size_t>( width ) * height * 3 );
    leavesNothingWhereverItThrows( "the picture at a balance", [&]()
    {
        ReceiptApplier::processedThumbnailAtBalance( video, 0, scale, 1, 1.0, 5600, 0, true, thumb.data() );
    }, 1 );
    leavesNothingWhereverItThrows( "the renderer of the balance", [&]()
    {
        const auto render = ReceiptApplier::lookAssistBalanceRenderer( video, 0, scale, width, height, 1, true );
        lookassist::LookAssistRenderedPicture picture;
        render( 1.0, 5600, 0, &picture );
    }, 1 );
}

TEST(LookAssistThrowOwnership, ABatchAnalysisThatThrowsFreesItsCopiesOfTheSettings)
{
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE( fixture.openTinyDualIso( &error ) );
    ASSERT_TRUE( fixture.applyReceipt( &error ) );
    leavesNothingWhereverItThrows( "the batch analysis", [&]()
    {
        ReceiptSettings receipt = fixture.receipt();
        receipt.setLookAssistEnabled( true );
        ReceiptApplier::applyHeadlessLookAssist( &receipt, fixture.video(), fixture.processing(), 0 );
    } );
}

#else

TEST(McrawDecoderThrow, TheTwoSeamsOfOperatorNewDoNotCountForEachOther) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AFrameWithoutMemoryIsAskedForAgainAndIsNotBad) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, TheAnswerAfterAThrowIsAFailureInEveryWidth) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, ControlAFrameThatTheDecoderRefusesIsBad) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AFailedReadKeepsNoPackedFrame) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AFailedReadOfPlaybackLeavesNoClaimToWaitFor) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AReaderThatWaitsForTheFrameDecodesItItself) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AMeterThatLosesASampleToTheDecoderFails) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, ABatchClipWhoseMeterLostASampleGetsNoGrade) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, ABatchClipInWhoseAnalysisTheDecoderThrewOnceGetsNoGrade) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, ABatchAnalysisStartsNoRenderAfterAThrow) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, ABatchAnalysisThatThrewWritesNoAppliedLineFromMastersPass) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AThumbnailJobStartsNoRenderAfterAThrow) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AThumbnailWhoseMeterLostASampleIsNotDelivered) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, ACallOfTheWindowFailsWhenItsPictureIsBlackAfterAThrow) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, TheMovingLookStopsAtAFrameThatTheDecoderThrewOn) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, TheMovingLookSolvesNoBalanceAfterAThrow) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, TheCopyOfTheReceiptIsMadeForAnAnalysisOnlyAndLeavesNoOlderAnswer) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AnotherThreadOfTheMovingLookStartsNoDecodeAfterAThrow) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(McrawDecoderThrow, AJpeg2000ExportStopsAtAFrameThatWasNotRead) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(LookAssistThrowOwnership, AMeasurementInsideAReadOnlyOneLeavesTheMarkOn) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(LookAssistThrowOwnership, AMeasurementThatThrowsFreesItsCopyOfTheSettings) { SKIP_TEST("the seams are in the Windows build only"); }
TEST(LookAssistThrowOwnership, ABatchAnalysisThatThrowsFreesItsCopiesOfTheSettings) { SKIP_TEST("the seams are in the Windows build only"); }

#endif
