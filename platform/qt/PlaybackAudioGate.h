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

class PlaybackAudioGate : public QIODevice
{
public:
    PlaybackAudioGate( const QByteArray &content, int bytesPerFrame, int sampleRate, QObject *parent = nullptr )
        : QIODevice( parent )
        , m_content( content )
        , m_bytesPerFrame( bytesPerFrame > 0 ? bytesPerFrame : 1 )
        , m_sampleRate( sampleRate > 0 ? sampleRate : 1 )
    {
        QIODevice::open( QIODevice::ReadOnly | QIODevice::Unbuffered );
    }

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

    /*! Whole frames for \a ms of audio (never negative). */
    qint64 bytesForMs( double ms ) const
    {
        if( !( ms > 0.0 ) ) return 0;
        return static_cast<qint64>( std::floor( ms * m_sampleRate / 1000.0 + 1e-9 ) ) * m_bytesPerFrame;
    }
    double msForBytes( qint64 bytes ) const
    {
        return static_cast<double>( bytes / m_bytesPerFrame ) * 1000.0 / m_sampleRate;
    }

    /*! Silence: serve \a primeZeroBytes of zeros (whole frames), then nothing. */
    void closeGate( qint64 primeZeroBytes = 0 )
    {
        QMutexLocker lock( &m_mutex );
        m_open = false;
        m_primeLeft = primeZeroBytes > 0 ? primeZeroBytes - primeZeroBytes % m_bytesPerFrame : 0;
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
     *  generation is the session the opening sync was checked against (the fence above). */
    void openAt( qint64 byteOffset, std::uint64_t generation = 0 )
    {
        {
            QMutexLocker lock( &m_mutex );
            if( m_resetTicketOnNextOpen )
            {
                m_servedSinceTicketOpen = 0;
                m_resetTicketOnNextOpen = false;
            }
            m_primeLeft = 0;
            m_pos = clampToContent( byteOffset );
            m_openedAt = m_pos;
            m_openGeneration = generation;
            m_open = true;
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
        qint64 own = 0;
        {
            QMutexLocker lock( &m_mutex );
            own = m_open ? ( fencedLocked() ? 0 : m_content.size() - m_pos ) : m_primeLeft;   // r13: a fenced gate offers nothing
        }
        return ( own > 0 ? own : 0 ) + QIODevice::bytesAvailable();
    }

protected:
    qint64 readData( char *data, qint64 maxSize ) override
    {
        if( maxSize <= 0 ) return 0;
        QMutexLocker lock( &m_mutex );
        if( !m_open )
        {
            const qint64 zeros = std::min( maxSize - maxSize % m_bytesPerFrame, m_primeLeft );
            if( zeros <= 0 ) return 0;
            std::memset( data, 0, static_cast<size_t>( zeros ) );
            m_primeLeft -= zeros;
            m_served += zeros;
            return zeros;
        }
        if( fencedLocked() ) return 0;   // r13 (pass r13 A1): opened under a session a stop has since ended: no fresh PCM
        const qint64 n = std::min( maxSize, static_cast<qint64>( m_content.size() ) - m_pos );
        if( n <= 0 ) return 0;
        std::memcpy( data, m_content.constData() + m_pos, static_cast<size_t>( n ) );
        m_pos += n;
        m_served += n;
        m_servedSinceTicketOpen += n;
        return n;
    }

    qint64 writeData( const char *, qint64 ) override { return -1; }

private:
    bool fencedLocked() const { return m_open && m_fence && m_fence->load() != m_openGeneration; }

    qint64 clampToContent( qint64 byteOffset ) const
    {
        qint64 pos = byteOffset > 0 ? byteOffset - byteOffset % m_bytesPerFrame : 0;
        const qint64 size = m_content.size() - m_content.size() % m_bytesPerFrame;
        return pos < size ? pos : size;
    }

    mutable QMutex m_mutex;
    QByteArray m_content;
    int m_bytesPerFrame;
    int m_sampleRate;
    bool m_open = false;
    qint64 m_pos = 0;
    qint64 m_openedAt = 0;
    qint64 m_primeLeft = 0;
    qint64 m_served = 0;
    qint64 m_servedSinceTicketOpen = 0;
    bool m_resetTicketOnNextOpen = false;
    const std::atomic<std::uint64_t> *m_fence = nullptr;   // r13: the session generation (none: never fenced)
    std::uint64_t m_openGeneration = 0;
};

#endif // PLAYBACKAUDIOGATE_H
