#ifndef PLAYBACKBLURUPLOADSPLIT_H
#define PLAYBACKBLURUPLOADSPLIT_H

/* PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: which call of the shadows/highlights blur upload took the time. One line per smoke
 * session, LIGHT runs included, for the slowest steady upload:
 *   playback_smoke.blur_upload_split session= frame= total_ms= route= gen_ms= bind_ms= bufferdata_ms= map_ms= pack_ms=
 *                                    unmap_ms= texsub_ms= client_ms= other_ms= sampling_active=
 * "Steady" is slip_summary's word (PlaybackSlipHistogram.h): not the session's first setup, nor one of the startup ones, nor
 * an upload into a texture allocated in the same call. An upload whose attempt showed nothing, or whose frame another
 * presenter then drew, counts too. slip_summary sees no setup of the GPU window's AMaZE and RGB16 routes; their uploads count
 * from a startup of their own (noteUncounted). Not in this line: the uploads of the viewport's own
 * RGB16 (made as it paints) and post-WB AMaZE routes, which are used only with no GPU window. total_ms is that setup's blur_upload_ms. route: pbo (through the pixel buffer), client
 * (from client memory) or pbo_then_client (the buffer failed, so client memory did it). Each part is the wall time of its own
 * call only (timeCall), 0 when that call was not made; other_ms is the rest of the total, which no part names.
 * sampling_active: a Keyframed Look Assist sampler ran during that whole present (1), at no time in it (0), or started or
 * ended in it (unknown). frame=-1 route=none with zeros: the session had no steady upload. */

#include <QString>
#include <QtGlobal>

#include <chrono>
#include <cstdint>

namespace playback_blur_split {

/* Makes one call of the upload and adds its own wall time to part, in ms: the clock is read just before it and just after it,
 * so a pause between two calls belongs to neither. No part (nullptr): the call alone, no clock read. */
template <class Clock, class Call>
inline void timeCall( double *part, Clock now, Call call )
{
    if( !part ) { call(); return; }
    const auto start = now();
    call();
    *part += std::chrono::duration<double, std::milli>( now() - start ).count();
}

enum class Sampling { No, Yes, Unknown };

/* From DynamicLookAssistSampler::activity() read just before and just after a present: odd while the sampler works. */
inline Sampling samplingDuring( uint64_t before, uint64_t after )
{
    if( before != after ) return Sampling::Unknown;
    return before % 2 ? Sampling::Yes : Sampling::No;
}

struct Sample
{
    bool known = false;   // the present made a steady upload
    int frame = -1;
    double totalMs = 0.0;
    const char *route = "none";   // a static string
    double genMs = 0.0;
    double bindMs = 0.0;
    double bufferDataMs = 0.0;
    double mapMs = 0.0;
    double packMs = 0.0;
    double unmapMs = 0.0;
    double texSubMs = 0.0;
    double clientMs = 0.0;
    Sampling sampling = Sampling::No;

    double otherMs() const
    {
        const double rest = totalMs - genMs - bindMs - bufferDataMs - mapMs - packMs - unmapMs - texSubMs - clientMs;
        return rest > 0.0 ? rest : 0.0;   // the total and the parts are read from two clocks
    }
};

/* A presenter's setup timing (GpuPresentSetupTiming; a template, so this header needs no OpenGL). */
template <class SetupTiming>
inline Sample fromTiming( const SetupTiming &st, Sampling sampling )
{
    Sample s;
    s.known = st.blur_steady_upload;
    s.totalMs = st.blur_upload_ms;
    s.route = st.blur_laps.route;
    s.genMs = st.blur_laps.gen_ms;
    s.bindMs = st.blur_laps.bind_ms;
    s.bufferDataMs = st.blur_laps.bufferdata_ms;
    s.mapMs = st.blur_laps.map_ms;
    s.packMs = st.blur_laps.pack_ms;
    s.unmapMs = st.blur_laps.unmap_ms;
    s.texSubMs = st.blur_laps.texsub_ms;
    s.clientMs = st.blur_laps.client_ms;
    s.sampling = sampling;
    return s;
}

class Slowest
{
public:
    void reset() { *this = Slowest(); }

    // The first of equal uploads is kept.
    void note( const Sample &s )
    {
        if( s.known && ( !m_max.known || s.totalMs > m_max.totalMs ) ) m_max = s;
    }

    // An upload by a route whose setups slip_summary does not see: the first one and startupUploads more are not steady.
    void noteUncounted( const Sample &s, int startupUploads )
    {
        if( !s.known && s.totalMs <= 0.0 ) return;   // the present made no upload
        if( m_uncounted <= startupUploads ) ++m_uncounted;
        else note( s );
    }

    QString line( quint64 session ) const
    {
        QString out = QStringLiteral( "playback_smoke.blur_upload_split session=%1 frame=%2" ).arg( session ).arg( m_max.frame );
        const auto ms = [&out]( const char *name, double value )
        {
            out += QLatin1Char( ' ' ) + QLatin1String( name ) + QLatin1Char( '=' ) + QString::number( value, 'f', 3 );
        };
        ms( "total_ms", m_max.totalMs );
        out += QStringLiteral( " route=" ) + QLatin1String( m_max.route );
        ms( "gen_ms", m_max.genMs );
        ms( "bind_ms", m_max.bindMs );
        ms( "bufferdata_ms", m_max.bufferDataMs );
        ms( "map_ms", m_max.mapMs );
        ms( "pack_ms", m_max.packMs );
        ms( "unmap_ms", m_max.unmapMs );
        ms( "texsub_ms", m_max.texSubMs );
        ms( "client_ms", m_max.clientMs );
        ms( "other_ms", m_max.otherMs() );
        const char *const sampling = m_max.sampling == Sampling::Unknown ? "unknown"
            : m_max.sampling == Sampling::Yes ? "1" : "0";
        return out + QStringLiteral( " sampling_active=" ) + QLatin1String( sampling );
    }

private:
    Sample m_max;
    int m_uncounted = 0;   // the uploads given to noteUncounted() that were not steady
};

} // namespace playback_blur_split

#endif // PLAYBACKBLURUPLOADSPLIT_H
