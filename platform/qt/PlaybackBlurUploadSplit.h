#ifndef PLAYBACKBLURUPLOADSPLIT_H
#define PLAYBACKBLURUPLOADSPLIT_H

/* PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: which call of the shadows/highlights blur upload took the time. One line per smoke
 * session, LIGHT runs included, for the slowest steady upload:
 *   playback_smoke.blur_upload_split session= frame= total_ms= gen_ms= bufferdata_ms= map_ms= pack_ms= unmap_ms= texsub_ms=
 *                                    sampling_active=
 * "Steady" is slip_summary's word (PlaybackSlipHistogram.h): not the session's first setup, nor one of the startup ones, nor
 * an upload into a texture allocated in the same call. total_ms is that present's blur_upload_ms. The parts are wall-clock
 * laps in upload order (GpuShBlurUploadLaps), so they add up to nearly the total; all zero with a non-zero total means the
 * upload did not go through the pixel buffer. sampling_active: a Keyframed Look Assist sampler was running. frame=-1 with
 * zeros: the session had no steady upload. */

#include <QString>
#include <QtGlobal>

namespace playback_blur_split {

struct Sample
{
    bool known = false;   // the present made a steady upload
    int frame = -1;
    double totalMs = 0.0;
    double genMs = 0.0;
    double bufferDataMs = 0.0;
    double mapMs = 0.0;
    double packMs = 0.0;
    double unmapMs = 0.0;
    double texSubMs = 0.0;
    bool samplingActive = false;
};

/* A presenter's setup timing (GpuPresentSetupTiming; a template, so this header needs no OpenGL). */
template <class SetupTiming>
inline Sample fromTiming( const SetupTiming &st )
{
    Sample s;
    s.known = st.blur_steady_upload;
    s.totalMs = st.blur_upload_ms;
    s.genMs = st.blur_laps.gen_ms;
    s.bufferDataMs = st.blur_laps.bufferdata_ms;
    s.mapMs = st.blur_laps.map_ms;
    s.packMs = st.blur_laps.pack_ms;
    s.unmapMs = st.blur_laps.unmap_ms;
    s.texSubMs = st.blur_laps.texsub_ms;
    return s;
}

class Slowest
{
public:
    void reset() { m_max = Sample(); }

    // The first of equal uploads is kept.
    void note( const Sample &s )
    {
        if( s.known && ( !m_max.known || s.totalMs > m_max.totalMs ) ) m_max = s;
    }

    QString line( quint64 session ) const
    {
        const auto ms = []( double v ) { return QString::number( v, 'f', 3 ); };
        return QStringLiteral( "playback_smoke.blur_upload_split session=%1 frame=%2 total_ms=%3 gen_ms=%4 bufferdata_ms=%5 "
                               "map_ms=%6 pack_ms=%7 unmap_ms=%8 texsub_ms=%9 " )
                   .arg( session ).arg( m_max.frame )
                   .arg( ms( m_max.totalMs ), ms( m_max.genMs ), ms( m_max.bufferDataMs ), ms( m_max.mapMs ),
                         ms( m_max.packMs ), ms( m_max.unmapMs ), ms( m_max.texSubMs ) )
            + QStringLiteral( "sampling_active=%1" ).arg( m_max.samplingActive ? 1 : 0 );
    }

private:
    Sample m_max;
};

} // namespace playback_blur_split

#endif // PLAYBACKBLURUPLOADSPLIT_H
