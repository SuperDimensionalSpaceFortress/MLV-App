/*!
 * \file PlaybackAudioGate.h
 * \brief The device the audio sink pulls from: silence while held, the clip's audio from a chosen position once
 *        handed over (PLAYBACK-STARTUP-WAIT-PREWARM-1 r2, QtCore only, unit-tested).
 *
 * Qt 6.10 pulls a sink's QIODevice only for what bytesAvailable() reports (pullFromQIODeviceToRingbuffer), so a
 * closed gate (0 available) leaves the sink running on silence with nothing of the clip consumed. closeGate() can
 * prime a fixed run of zeros first (PlaybackAudioStartPolicy.h kAudioPrimeMs); openAt() serves the content from a
 * byte offset and emits readyRead so the sink pulls at once. Sequential and unbuffered: the position is the gate's.
 */

#ifndef PLAYBACKAUDIOGATE_H
#define PLAYBACKAUDIOGATE_H

#include <QByteArray>
#include <QIODevice>
#include <QMutex>
#include <QMutexLocker>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

class PlaybackAudioGate : public QIODevice
{
public:
    /*! AUDIO-SYNC-ANTI-DOUBLING-1: cosine micro-crossfade duration (ms) when openAt() jumps while already open. */
    static constexpr double kCrossfadeMs = 6.0;
    /*! AUDIO-SYNC-ANTI-DOUBLING-1: cosine fade-in duration (ms) from silence when openAt() opens from closed. */
    static constexpr double kFadeInMs = 4.0;

    PlaybackAudioGate( const QByteArray &content, int bytesPerFrame, int sampleRate, QObject *parent = nullptr )
        : QIODevice( parent )
        , m_content( content )
        , m_bytesPerFrame( bytesPerFrame > 0 ? bytesPerFrame : 1 )
        , m_sampleRate( sampleRate > 0 ? sampleRate : 1 )
        , m_validFormat( bytesPerFrame > 0 && sampleRate > 0 )
    {
        QIODevice::open( QIODevice::ReadOnly | QIODevice::Unbuffered );
    }

    bool validFormat() const { return m_validFormat; }

    bool isSequential() const override { return true; }

    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r3 fix iteration 2 (adversary pass 8 A2 on 2235d773): the whole frames of \a pcm up to and
     *  including its last frame holding any nonzero byte. The reader pads the synced PCM with zero frames (one, or up to two
     *  1024-sample blocks): a fixed 1024-frame cut ended a clip with one frame of padding 21 ms early. Trailing true digital
     *  silence reads as ended too, and nothing audible is lost. */
    static qint64 audibleFrames( const QByteArray &pcm, int bytesPerFrame )
    {
        if( bytesPerFrame <= 0 ) return 0;
        qint64 frames = pcm.size() / bytesPerFrame;
        const char *data = pcm.constData();
        while( frames > 0 )
        {
            const char *frame = data + ( frames - 1 ) * bytesPerFrame;
            bool silent = true;
            for( int b = 0; b < bytesPerFrame && silent; ++b ) silent = frame[b] == 0;
            if( !silent ) break;
            --frames;
        }
        return frames;
    }

    /*! Whole frames for \a ms of audio (never negative; overflow- and non-finite-safe). */
    qint64 bytesForMs( double ms ) const
    {
        if( !m_validFormat || std::isnan( ms ) || !( ms > 0.0 ) ) return 0;
        if( std::isinf( ms ) ) return alignedContentSize();
        const qint64 maxRepresentableFrames = std::numeric_limits<qint64>::max() / m_bytesPerFrame;
        const double framesDouble = std::floor( ms * static_cast<double>( m_sampleRate ) / 1000.0 + 1e-9 );
        if( !std::isfinite( framesDouble ) || framesDouble >= static_cast<double>( maxRepresentableFrames ) )
            return maxRepresentableFrames * m_bytesPerFrame;
        if( !( framesDouble > 0.0 ) ) return 0;
        return static_cast<qint64>( framesDouble ) * m_bytesPerFrame;
    }
    double msForBytes( qint64 bytes ) const
    {
        if( !m_validFormat || bytes <= 0 ) return 0.0;
        return static_cast<double>( bytes / m_bytesPerFrame ) * 1000.0 / static_cast<double>( m_sampleRate );
    }

    /*! Silence: serve \a primeZeroBytes of zeros (whole frames), then nothing. Preserves any partial-frame alignment
     *  tail across closeGate() so a held sink that already pulled an odd byte count finishes that PCM frame cleanly
     *  (with zero-padding, never fresh clip PCM) before any subsequent prime or openAt(). */
    void closeGate( qint64 primeZeroBytes = 0 )
    {
        QMutexLocker lock( &m_mutex );
        if( m_validFormat && m_emittedPhase != 0 && remainingAlignTailLocked() == 0 )
        {
            const int rem = m_bytesPerFrame - static_cast<int>( m_emittedPhase );
            m_alignTail.assign( static_cast<size_t>( rem ), '\0' );
            m_alignTailOff = 0;
        }
        m_open = false;
        m_primeLeft = primeZeroBytes > 0 ? primeZeroBytes - primeZeroBytes % m_bytesPerFrame : 0;
        clearFadeLocked();
    }

    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r13 (adversary pass r13 A1 on 662f165c): the play session's generation (SessionStamp), read on
     *  the sink's pull thread. An open gate serves its content only while that generation is still the one it was opened under:
     *  once a stop has published a newer one, the gate serves nothing (and reports nothing available), so a handover that passed
     *  its session check before the stop and opened after it (a worker descheduled between the two) plays no fresh PCM.
     *  r15: all mutable gate state is synchronized under m_mutex so mid-playback resyncs never race with Qt's pull thread. */
    void setFence( const std::atomic<std::uint64_t> *generation )
    {
        QMutexLocker lock( &m_mutex );
        m_fence = generation;
    }
    bool fenced() const
    {
        QMutexLocker lock( &m_mutex );
        return fencedLocked();
    }

    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r17: arm the next openAt() to atomically zero servedSinceTicketOpenBytes() under
     *  m_mutex when a new sync ticket first opens the gate, so PCM pulled by a previous ticket never bleeds into the new
     *  ticket while later retries of the same ticket preserve PCM already delivered on opening #1. */
    void markNextOpenAsNewTicket()
    {
        QMutexLocker lock( &m_mutex );
        m_resetTicketOnNextOpen = true;
    }

    /*! Serve the content from \a byteOffset (rounded down to a frame, clamped to the content) and let the sink pull. r13: \a
     *  generation is the session the opening sync was checked against (the fence above). AUDIO-SYNC-ANTI-DOUBLING-1: applies a
     *  6 ms cosine micro-crossfade from the previous read cursor when transitioning while already open, or a 4 ms cosine
     *  fade-in from silence when opening from closed. */
    void openAt( qint64 byteOffset, std::uint64_t generation = 0 )
    {
        {
            QMutexLocker lock( &m_mutex );
            if( m_resetTicketOnNextOpen )
            {
                m_servedSinceTicketOpen = 0;
                m_resetTicketOnNextOpen = false;
            }
            const bool wasOpen = m_open;
            const qint64 prevPos = m_pos;
            const qint64 newPos = clampToContent( byteOffset );
            qint64 oldFadeCursor = prevPos;
            if( m_validFormat && m_emittedPhase != 0 && remainingAlignTailLocked() == 0 )
            {
                // AUDIO-SYNC-ANTI-DOUBLING-1 r2/r3: an odd-sized readData left an unfinished PCM frame on the wire;
                // emit the remaining bytes of that frame first so channel byte order never shifts at openAt().
                const int rem = m_bytesPerFrame - static_cast<int>( m_emittedPhase );
                m_alignTail.resize( static_cast<size_t>( rem ) );
                if( wasOpen )
                {
                    const qint64 alignedSize = alignedContentSize();
                    const char *raw = m_content.constData();
                    for( int i = 0; i < rem; ++i )
                    {
                        const qint64 src = prevPos + i;
                        m_alignTail[static_cast<size_t>( i )] = ( src < alignedSize ) ? raw[src] : '\0';
                    }
                    if( m_fadeActive ) applyFadeLocked( m_alignTail.data(), prevPos - m_openedAt, rem );
                    oldFadeCursor = prevPos + rem;
                }
                else
                {
                    std::memset( m_alignTail.data(), 0, static_cast<size_t>( rem ) );
                }
                m_alignTailOff = 0;
            }
            m_primeLeft = 0;
            m_pos = newPos;
            m_openedAt = newPos;
            m_openGeneration = generation;
            m_open = true;

            if( !wasOpen || newPos != oldFadeCursor )
            {
                const qint64 alignedSize = alignedContentSize();
                const qint64 availNewFrames = alignedSize > newPos ? ( alignedSize - newPos ) / m_bytesPerFrame : 0;
                const qint64 targetFrames = fadeFramesForMs( wasOpen ? kCrossfadeMs : kFadeInMs );
                const qint64 fadeFrames = std::min( targetFrames, availNewFrames );
                if( fadeFrames > 0 )
                {
                    m_fadeActive = true;
                    m_fadeFromSilence = !wasOpen;
                    m_fadeFromPos = wasOpen ? clampToContent( oldFadeCursor ) : 0;
                    m_fadeTotalFrames = fadeFrames;
                }
                else
                {
                    clearFadeLocked();
                }
            }
            else
            {
                clearFadeLocked();
            }
        }
        emit readyRead();
    }

    bool gateOpen() const { QMutexLocker lock( &m_mutex ); return m_open; }
    qint64 position() const { QMutexLocker lock( &m_mutex ); return m_pos; }
    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r3 (adversary pass 7 A3): the content served since the newest openAt() (0 while closed). */
    qint64 servedSinceOpenBytes() const { QMutexLocker lock( &m_mutex ); return m_open ? m_pos - m_openedAt : 0; }
    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r17: non-prime PCM bytes delivered since the current ticket's first openAt(). */
    qint64 servedSinceTicketOpenBytes() const { QMutexLocker lock( &m_mutex ); return m_servedSinceTicketOpen; }
    qint64 servedBytes() const { QMutexLocker lock( &m_mutex ); return m_served; }
    void resetServed() { QMutexLocker lock( &m_mutex ); m_served = 0; }

    qint64 bytesAvailable() const override
    {
        if( !m_validFormat ) return QIODevice::bytesAvailable();
        qint64 own = 0;
        {
            QMutexLocker lock( &m_mutex );
            if( m_open )
                own = fencedLocked() ? 0 : ( alignedContentSize() - m_pos ) + remainingAlignTailLocked();   // r13: a fenced gate offers nothing
            else
                own = m_primeLeft > 0 ? m_primeLeft + remainingAlignTailLocked() : 0;
        }
        return ( own > 0 ? own : 0 ) + QIODevice::bytesAvailable();
    }

protected:
    qint64 readData( char *data, qint64 maxSize ) override
    {
        if( maxSize <= 0 || !m_validFormat ) return 0;
        QMutexLocker lock( &m_mutex );
        if( !m_open )
        {
            if( m_primeLeft <= 0 ) return 0;
            qint64 written = 0;
            const qint64 tailAvail = remainingAlignTailLocked();
            if( tailAvail > 0 )
            {
                const qint64 take = std::min( maxSize, tailAvail );
                std::memcpy( data, m_alignTail.data() + m_alignTailOff, static_cast<size_t>( take ) );
                m_alignTailOff += take;
                if( m_alignTailOff >= static_cast<qint64>( m_alignTail.size() ) ) clearAlignTailLocked();
                m_served += take;
                m_emittedPhase = ( m_emittedPhase + take ) % m_bytesPerFrame;
                written += take;
                if( written >= maxSize ) return written;
            }
            const qint64 remMax = maxSize - written;
            const qint64 zeros = std::min( remMax - remMax % m_bytesPerFrame, m_primeLeft );
            if( zeros > 0 )
            {
                std::memset( data + written, 0, static_cast<size_t>( zeros ) );
                m_primeLeft -= zeros;
                m_served += zeros;
                m_emittedPhase = ( m_emittedPhase + zeros ) % m_bytesPerFrame;
                written += zeros;
            }
            return written;
        }
        if( fencedLocked() ) return 0;   // r13 (pass r13 A1): opened under a session a stop has since ended: no fresh PCM
        qint64 written = 0;
        const qint64 tailAvail = remainingAlignTailLocked();
        if( tailAvail > 0 )
        {
            const qint64 take = std::min( maxSize, tailAvail );
            std::memcpy( data, m_alignTail.data() + m_alignTailOff, static_cast<size_t>( take ) );
            m_alignTailOff += take;
            if( m_alignTailOff >= static_cast<qint64>( m_alignTail.size() ) ) clearAlignTailLocked();
            m_served += take;
            m_servedSinceTicketOpen += take;
            m_emittedPhase = ( m_emittedPhase + take ) % m_bytesPerFrame;
            written += take;
            if( written >= maxSize ) return written;
        }
        const qint64 alignedSize = alignedContentSize();
        const qint64 n = std::min( maxSize - written, alignedSize - m_pos );
        if( n <= 0 ) return written;
        std::memcpy( data + written, m_content.constData() + m_pos, static_cast<size_t>( n ) );
        if( m_fadeActive ) applyFadeLocked( data + written, m_pos - m_openedAt, n );
        m_pos += n;
        m_served += n;
        m_servedSinceTicketOpen += n;
        m_emittedPhase = ( m_emittedPhase + n ) % m_bytesPerFrame;
        return written + n;
    }

    qint64 writeData( const char *, qint64 ) override { return -1; }

private:
    bool fencedLocked() const { return m_open && m_fence && m_fence->load() != m_openGeneration; }

    qint64 alignedContentSize() const
    {
        return m_content.size() - m_content.size() % m_bytesPerFrame;
    }

    bool supportsInt16Fade() const
    {
        return m_bytesPerFrame >= 2 && ( m_bytesPerFrame % 2 ) == 0;
    }

    qint64 fadeFramesForMs( double ms ) const
    {
        if( !( ms > 0.0 ) || !supportsInt16Fade() ) return 0;
        return static_cast<qint64>( std::floor( ms * m_sampleRate / 1000.0 + 1e-9 ) );
    }

    void clearFadeLocked()
    {
        m_fadeActive = false;
        m_fadeFromSilence = true;
        m_fadeFromPos = 0;
        m_fadeTotalFrames = 0;
    }

    qint64 remainingAlignTailLocked() const
    {
        const qint64 total = static_cast<qint64>( m_alignTail.size() );
        return total > m_alignTailOff ? total - m_alignTailOff : 0;
    }

    void clearAlignTailLocked()
    {
        m_alignTail.clear();
        m_alignTailOff = 0;
    }

    void applyFadeLocked( char *data, qint64 offsetFromOpen, qint64 n )
    {
        const qint64 fadeTotalBytes = m_fadeTotalFrames * m_bytesPerFrame;
        if( offsetFromOpen >= fadeTotalBytes || m_fadeTotalFrames <= 0 )
        {
            clearFadeLocked();
            return;
        }
        const qint64 endOffset = std::min( offsetFromOpen + n, fadeTotalBytes );
        const qint64 alignedSize = alignedContentSize();
        const int channels = m_bytesPerFrame / 2;
        static constexpr double kPi = 3.14159265358979323846;

        if( ( offsetFromOpen % m_bytesPerFrame ) == 0 && ( ( endOffset - offsetFromOpen ) % m_bytesPerFrame ) == 0 )
        {
            const qint64 firstFrame = offsetFromOpen / m_bytesPerFrame;
            const qint64 lastFrame = endOffset / m_bytesPerFrame;
            for( qint64 f = firstFrame; f < lastFrame; ++f )
            {
                const double wIn = 0.5 * ( 1.0 - std::cos( kPi * ( static_cast<double>( f ) + 0.5 )
                                                           / static_cast<double>( m_fadeTotalFrames ) ) );
                const double wOut = 1.0 - wIn;
                char *dstFrame = data + ( f - firstFrame ) * m_bytesPerFrame;
                const qint64 oldOffset = m_fadeFromPos + f * m_bytesPerFrame;
                const char *oldFrame = ( !m_fadeFromSilence && oldOffset + m_bytesPerFrame <= alignedSize )
                                           ? ( m_content.constData() + oldOffset )
                                           : nullptr;
                for( int ch = 0; ch < channels; ++ch )
                {
                    std::int16_t newSample = 0;
                    std::memcpy( &newSample, dstFrame + ch * 2, sizeof( newSample ) );
                    std::int16_t oldSample = 0;
                    if( oldFrame ) std::memcpy( &oldSample, oldFrame + ch * 2, sizeof( oldSample ) );
                    const double mixed = static_cast<double>( oldSample ) * wOut + static_cast<double>( newSample ) * wIn;
                    const long rounded = std::lround( mixed );
                    const std::int16_t clamped = static_cast<std::int16_t>( std::max<long>( -32768L, std::min<long>( 32767L, rounded ) ) );
                    std::memcpy( dstFrame + ch * 2, &clamped, sizeof( clamped ) );
                }
            }
        }
        else
        {
            const qint64 firstFrame = offsetFromOpen / m_bytesPerFrame;
            const qint64 lastFrame = ( endOffset + m_bytesPerFrame - 1 ) / m_bytesPerFrame;
            for( qint64 f = firstFrame; f < lastFrame; ++f )
            {
                const double wIn = 0.5 * ( 1.0 - std::cos( kPi * ( static_cast<double>( f ) + 0.5 )
                                                           / static_cast<double>( m_fadeTotalFrames ) ) );
                const double wOut = 1.0 - wIn;
                const qint64 newOffset = m_openedAt + f * m_bytesPerFrame;
                const qint64 oldOffset = m_fadeFromPos + f * m_bytesPerFrame;
                const char *newFrame = ( newOffset + m_bytesPerFrame <= alignedSize )
                                           ? ( m_content.constData() + newOffset )
                                           : nullptr;
                const char *oldFrame = ( !m_fadeFromSilence && oldOffset + m_bytesPerFrame <= alignedSize )
                                           ? ( m_content.constData() + oldOffset )
                                           : nullptr;
                const qint64 frameStart = f * m_bytesPerFrame;
                for( int ch = 0; ch < channels; ++ch )
                {
                    std::int16_t newSample = 0;
                    if( newFrame ) std::memcpy( &newSample, newFrame + ch * 2, sizeof( newSample ) );
                    std::int16_t oldSample = 0;
                    if( oldFrame ) std::memcpy( &oldSample, oldFrame + ch * 2, sizeof( oldSample ) );
                    const double mixed = static_cast<double>( oldSample ) * wOut + static_cast<double>( newSample ) * wIn;
                    const long rounded = std::lround( mixed );
                    const std::int16_t clamped = static_cast<std::int16_t>( std::max<long>( -32768L, std::min<long>( 32767L, rounded ) ) );
                    char sampleBytes[2];
                    std::memcpy( sampleBytes, &clamped, sizeof( clamped ) );
                    for( int b = 0; b < 2; ++b )
                    {
                        const qint64 byteOff = frameStart + ch * 2 + b;
                        if( byteOff >= offsetFromOpen && byteOff < endOffset )
                            data[byteOff - offsetFromOpen] = sampleBytes[b];
                    }
                }
            }
        }
        if( offsetFromOpen + n >= fadeTotalBytes ) clearFadeLocked();
    }

    qint64 clampToContent( qint64 byteOffset ) const
    {
        qint64 pos = byteOffset > 0 ? byteOffset - byteOffset % m_bytesPerFrame : 0;
        const qint64 size = alignedContentSize();
        return pos < size ? pos : size;
    }

    mutable QMutex m_mutex;
    QByteArray m_content;
    int m_bytesPerFrame;
    int m_sampleRate;
    bool m_validFormat = true;
    bool m_open = false;
    qint64 m_pos = 0;
    qint64 m_openedAt = 0;
    qint64 m_primeLeft = 0;
    qint64 m_served = 0;
    qint64 m_servedSinceTicketOpen = 0;
    bool m_resetTicketOnNextOpen = false;
    bool m_fadeActive = false;
    bool m_fadeFromSilence = true;
    qint64 m_fadeFromPos = 0;
    qint64 m_fadeTotalFrames = 0;
    std::vector<char> m_alignTail;
    qint64 m_alignTailOff = 0;
    qint64 m_emittedPhase = 0;   // cumulative emitted bytes % m_bytesPerFrame over this gate's lifetime (never reset on closeGate/openAt)
    const std::atomic<std::uint64_t> *m_fence = nullptr;   // r13: the session generation (none: never fenced)
    std::uint64_t m_openGeneration = 0;
};

#endif // PLAYBACKAUDIOGATE_H
