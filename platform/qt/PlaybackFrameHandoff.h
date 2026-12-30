#ifndef PLAYBACKFRAMEHANDOFF_H
#define PLAYBACKFRAMEHANDOFF_H

// Smoke diagnostics only. Enable frame telemetry and
// MLVAPP_PLAYBACK_FRAME_HANDOFFS=1, for paced and unpaced runs alike. The
// present trace alone does not turn this on, and its format is unchanged.
// Keep the two sizes distinct. The image size is the one the renderer declared
// for the frame. On a GPU texture route no CPU image of that size need exist.
// The recon texture is the candidate supplied to the GPU path (for
// AmazeTexture, that presenter's own candidate). Zero means unavailable.
// Pipeline is GpuPlaybackPipelineStatus. Engine mode is a per-frame setting,
// not proof of the executed algorithm. Never infer a missing input (-1) or
// texture size from the request. Check serial order and exact counts.
// The runner owns the existing smoke log and its retention. Up to 4096
// numeric rows per session, under 1 MiB of additional log text. No sidecar.
// Reset on the next session. Release storage with the window.
#include "PlaybackEnvFlags.h"
#include <QString>
#include <QtGlobal>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace playback_frame_handoff
{
// What the environment says now. The app asks requested().
inline bool switchedOn()
{
    return playback_env_flag::resolve(
        playback_env_flag::parse( qgetenv( "MLVAPP_PLAYBACK_FRAME_HANDOFFS" ).constData() ), false );
}

// The switch, read once for the process. The frame rows (MainWindow), the swap ring
// (GpuDisplayWindow) and the CPU observation (mlvSetCpuDebayerObservation) all take
// it from here, so no value can turn on only one of them.
inline bool requested()
{
    static const bool on = switchedOn();
    return on;
}

// A texture without readback can be produced by several presenters. Use
// the completed handoff and the success flags from this submission only.
// AmazeTexture is the separate GPU AMaZE texture route. It runs on CUDA or on
// OpenGL compute, and this code does not say which.
enum class Presenter { None = 0, CudaDirect, CudaRetained, CudaBridge, GlCompute, Bilinear, Unknown, AmazeTexture };

inline Presenter presenter( bool amazeTexture, bool active, bool noReadback, bool amaze, bool bilinear, const QString &mode )
{
    if( amazeTexture ) return active || noReadback || bilinear ? Presenter::Unknown : Presenter::AmazeTexture;
    if( !noReadback ) return Presenter::None;
    if( !active || amaze == bilinear ) return Presenter::Unknown;
    if( bilinear )
        return mode == QStringLiteral("gl_r16_bilinear_shader") ? Presenter::Bilinear : Presenter::Unknown;
    if( mode == QStringLiteral("direct_device_bayer16") ) return Presenter::CudaDirect;
    if( mode == QStringLiteral("retained_device_bayer16") ) return Presenter::CudaRetained;
    if( mode == QStringLiteral("gl_r16_bridge") ) return Presenter::CudaBridge;
    if( mode == QStringLiteral("gl_compute_r16_zero_readback") ) return Presenter::GlCompute;
    return Presenter::Unknown;
}

// One GUI submission. Render input is the final index selected by drawFrame,
// including any held-frame redraw. Neither that index nor the pipeline status
// certifies pixel identity, the kernel executed on a cache miss, or a swap.
struct Row
{
    std::uint64_t serial;
    std::uint64_t display;
    std::uint32_t request;
    std::int64_t renderInput;
    int imageWidth, imageHeight;
    int reconTextureWidth, reconTextureHeight;
    int scale;
    int pipeline;
    int engineMode;
    Presenter texturePresenter;
    int cpuObservation = 0; // MLV_CPU_* for this render attempt only
    // On the clock of the Play start and stop: when the swap returned if the app painted at the submission, else when the
    // presenter returned. handoffAtSwap says which. The two are different moments, so no rate may mix them.
    std::int64_t handoffUs = 0;
    bool handoffAtSwap = false;
    // The render of this frame made no picture (mlvLastFrameRenderFailed, read directly after that render on its own thread), or no
    // debayer wrote the one shown (pictureFailed). The row is then no successful delivery.
    bool renderFailed = false;
};

// Whether a hand-over time is the return of this frame's own swap. The app takes over that very value, and keeps 0 for no swap.
inline bool isSwapReturn( double handoffStageSeconds, double swapReturnStageSeconds )
{
    return swapReturnStageSeconds > 0.0 && handoffStageSeconds == swapReturnStageSeconds;
}

inline std::int64_t microseconds( double stageSeconds )
{
    return static_cast<std::int64_t>( std::llround( stageSeconds * 1e6 ) );
}

// Whether the picture the window is about to show is no picture. On the two routes that leave the debayer to the window, the
// renderer never writes the frame's RGB buffer. Unless a GPU route made a picture there, that unwritten buffer is what is shown.
inline bool pictureFailed( bool renderFailed, bool debayerLeftToWindow, bool shownByGpuRoute )
{
    return renderFailed || ( debayerLeftToWindow && !shownByGpuRoute );
}

// What the picture that the window handed off was made from. The raw floats are the GPU AMaZE texture route's and its offscreen
// fallback's. Every other GPU route draws the Bayer picture that the decode worker made. The rest is the frame's RGB buffer.
enum class Shown { RgbBuffer, RawFloats, WorkerBayer };

inline Shown shownInput( bool byRawFloats, bool byGpuRoute )
{
    return byRawFloats ? Shown::RawFloats : byGpuRoute ? Shown::WorkerBayer : Shown::RgbBuffer;
}

inline bool pictureFailed( Shown shown, bool renderFailed, bool, bool debayerLeftToWindow )
{
    return pictureFailed( renderFailed, debayerLeftToWindow, shown != Shown::RgbBuffer );   // RED: the status before r30
}

// The frame whose finish is still running. That finish ticks Play on before it writes the frame's row, and the tick can
// stop Play, which closes the session. The stop writes the row first, so the frame gets one row, in its own session.
// Only addresses are held: drop() must follow the tick.
template<class Frame, class Context> class Unrecorded
{
public:
    void hold( std::uint64_t display, const Frame &frame, const Context &context )
    {
        m_display = display;
        m_frame = &frame;
        m_context = &context;
    }
    void drop() { m_frame = nullptr; }
    template<class Write> void writeTo( Write write )
    {
        const Frame *frame = m_frame;
        drop();
        if( frame ) write( m_display, *frame, *m_context );
    }

private:
    std::uint64_t m_display = 0;
    const Frame *m_frame = nullptr;
    const Context *m_context = nullptr;
};

// Only record numeric fields. The smoke runner formats bounded batches after
// stopping the clock. Never drop a bad row or silently overwrite an older one.
class Recorder
{
public:
    static constexpr std::size_t limit = 4096;
    static constexpr std::size_t batchSize = 8;

    void begin( bool enabled )
    {
        m_rows.clear();
        m_seen = 0;
        m_enabled = enabled;
        m_stopped = false;
        m_cutInMoved = false;
        if( enabled ) m_rows.reserve( limit );
    }

    // When Play was stopped. The session closes only after the stop's own work.
    // A session that closes while Play goes on (window captures) has no stop.
    void noteStop( double qpcMs )
    {
        if( !m_enabled || m_stopped ) return;
        m_stopped = true;
        m_stopMs = qpcMs;
    }
    double stopMs( double closedMs ) const { return m_stopped ? m_stopMs : closedMs; }

    // The cut-in changed during the session. It stays set, also when the user puts the old value back.
    void noteCutInMoved() { if( m_enabled ) m_cutInMoved = true; }
    bool cutInMoved() const { return m_cutInMoved; }

    bool enabled() const { return m_enabled; }
    std::uint64_t seen() const { return m_seen; }
    std::size_t size() const { return m_rows.size(); }
    void note( const Row &row )
    {
        if( !m_enabled ) return;
        ++m_seen;
        if( m_rows.size() < limit ) m_rows.push_back( row );
    }

    // Consumers must require seen == rows == presented_frames, a contiguous
    // sequence of batch offsets and independently matched run/session binding.
    static const char *columns()
    {
        return "serial,display,request,render_input,image_w,image_h,recon_texture_w,recon_texture_h,scale,pipeline,engine_mode,texture_presenter,cpu_observation,handoff_us,handoff_at_swap,render_failed";
    }

    std::string batch( std::size_t first ) const
    {
        std::string data;
        for( std::size_t i = first; i < m_rows.size() && i - first < batchSize; ++i )
        {
            const auto &r = m_rows[i];
            if( i != first ) data += ';';
            data += std::to_string( r.serial ) + ',' + std::to_string( r.display )
                  + ',' + std::to_string( r.request ) + ',' + std::to_string( r.renderInput )
                  + ',' + std::to_string( r.imageWidth ) + ',' + std::to_string( r.imageHeight )
                  + ',' + std::to_string( r.reconTextureWidth ) + ',' + std::to_string( r.reconTextureHeight )
                  + ',' + std::to_string( r.scale ) + ',' + std::to_string( r.pipeline )
                  + ',' + std::to_string( r.engineMode )
                  + ',' + std::to_string( static_cast<int>( r.texturePresenter ) )
                  + ',' + std::to_string( r.cpuObservation ) + ',' + std::to_string( r.handoffUs )
                  + ( r.handoffAtSwap ? ",1" : ",0" ) + ( r.renderFailed ? ",1" : ",0" );
        }
        return data;
    }

private:
    bool m_enabled = false;
    std::uint64_t m_seen = 0;
    bool m_stopped = false;
    bool m_cutInMoved = false;
    double m_stopMs = 0.0;
    std::vector<Row> m_rows;
};
}
#endif
