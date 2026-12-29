/*!
 * \file AudioPlayback.cpp
 * \author masc4ii
 * \copyright 2017
 * \brief Handles the mlv audio playback
 */

#include "AudioPlayback.h"
#include <QtGlobal>
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QAudioDevice>
#include <QAudioFormat>
#include <QMediaDevices>
#endif
#include <QDebug>
#include <QMetaObject>
#include <QMutexLocker>
#include <QThread>
#include <QTimer>
#include <cmath>
#include <cstring>
#include <utility>
#ifdef Q_OS_WIN
#include <objbase.h>
#endif
#include "../../src/debug/StageTiming.h"
#include "PlaybackAudioGate.h"
#include "PlaybackWorkerJoin.h"

namespace
{
double audioNowMs()
{
    return mlv_stage_timing_now() * 1000.0;   // the clock the presents are stamped with
}

#ifdef Q_OS_LINUX
constexpr qsizetype kSinkBufferBytes = 131072;
#elif defined(Q_OS_WIN)
constexpr qsizetype kSinkBufferBytes = 32768;
#else //Q_OS_OSX
constexpr qsizetype kSinkBufferBytes = 524288;
#endif
}

//PLAYBACK-STARTUP-WAIT-PREWARM-1 r2: the QAudioSink and the gate it pulls from, as the start engine's SinkPort (audio
//thread only). A fresh gate per open: Qt 6.10 never disconnects a stream's readyRead connection to its device, so a
//gate reused after a reset would call into the destroyed stream.
class AudioPlayback::HeldSink : public playback_audio_start::SinkPort
{
public:
    HeldSink( AudioPlayback &owner, const QByteArray &content, const QAudioFormat &format )
        : m_owner( owner ), m_content( content ), m_format( format )
    {
    }
    ~HeldSink() override
    {
        resetSink();
        delete m_owner.m_pAudioOutput;
        m_owner.m_pAudioOutput = nullptr;
    }

    double nowMs() override { return audioNowMs(); }

    bool open( double primeMs ) override
    {
        if( !m_format.isValid() || m_format.channelCount() <= 0 || m_format.sampleRate() <= 0 || m_content.isEmpty() )
        {
            m_owner.m_sinkFailed.store( true );
            return false;
        }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        // QAudioSink binds its device when it is made: after a default-device change, make it again on the new one
        const QAudioDevice device = QMediaDevices::defaultAudioOutput();
        if( device.isNull() )
        {
            m_owner.m_sinkFailed.store( true );
            return false;
        }
        if( m_owner.m_pAudioOutput && device.id() != m_deviceId )
        {
            resetSink();
            delete m_owner.m_pAudioOutput;
            m_owner.m_pAudioOutput = nullptr;
        }
        if( !m_owner.m_pAudioOutput )
        {
            m_owner.m_pAudioOutput = new QAudioSink( device, m_format, &m_owner );
            m_deviceId = device.id();
            watchSinkErrors();
        }
#else
        if( !m_owner.m_pAudioOutput )
        {
            m_owner.m_pAudioOutput = new QAudioOutput( m_format, &m_owner );
            watchSinkErrors();
        }
#endif
        resetSink();
        m_owner.m_pAudioOutput->setBufferSize( kSinkBufferBytes );
        m_owner.m_pAudioOutput->setVolume( 1.0 );
        m_gate.reset( new PlaybackAudioGate( m_content, m_format.channelCount() * 2, m_format.sampleRate() ) );
        m_gate->closeGate( m_gate->bytesForMs( primeMs ) );
        m_gate->setFence( m_owner.m_session.generationSource() );   // r13 (pass r13 A1): no fresh PCM from an open a stop outdated
        m_owner.m_pAudioOutput->start( m_gate.get() );
        // the first fill runs on Qt's stream thread, started inside start(): give it a moment to land
        for( int i = 0; i < 20 && m_owner.m_pAudioOutput->processedUSecs() == 0
                        && m_owner.m_pAudioOutput->error() == QAudio::NoError; ++i )
            QThread::msleep( 1 );
        const bool opened = m_owner.m_pAudioOutput->error() == QAudio::NoError
                         && m_owner.m_pAudioOutput->state() != QAudio::StoppedState;
        m_owner.m_sinkFailed.store( !opened );
        return opened;
    }

    void close() override { resetSink(); }
    void suspend() override { if( m_owner.m_pAudioOutput ) m_owner.m_pAudioOutput->suspend(); }
    void resume() override { if( m_owner.m_pAudioOutput ) m_owner.m_pAudioOutput->resume(); }
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 r11: the base's stop. The stop mute and its timed volume restore (r3-r10, machine (a)) moved
    // to PLAYBACK-HELD-SINK-STOP-MUTE-1: what Qt already pulled into its ring still plays out after a stop, as on the base.
    void silence() override { if( m_gate ) m_gate->closeGate( 0 ); }

    // inside the commit (the session lock): only the gate open, and the stall flag of the previous landing cleared
    void handOver( double contentMs ) override
    {
        m_owner.m_sinkStalled.store( false );   // r3 fix iteration 2 (pass 8 A4): a new landing is a new clock
        // r17: on a ticket's first handover, arm openAt() to atomically zero servedSinceTicketOpenBytes() under m_mutex
        if( m_gate && m_newTicketPending ) { m_gate->markNextOpenAsNewTicket(); m_newTicketPending = false; }
        // r13 (adversary pass r13 A1 on 662f165c): opened under the session the commit checked, never the live one (a stop can
        // publish a newer generation between that check and this open; the fenced gate then serves nothing)
        if( m_gate ) m_gate->openAt( m_gate->bytesForMs( contentMs ), m_openGeneration );
    }
    /*! r13: the session stamp of the sync whose commit is about to hand over (set inside runIfCurrent, before handOver). */
    void armOpenGeneration( std::uint64_t generation ) { m_openGeneration = generation; }
    /*! r17: marks the next handOver() as a new sync ticket's first opening (cleared after first openAt; survives retries). */
    void beginTicketCommit() { m_newTicketPending = true; }

    // r3 fix iteration 2 (pass 8 A4 on 2235d773): the gate is open with content left to serve (an underrun then is a stall)
    bool contentPending() const { return m_gate && m_gate->gateOpen() && m_gate->bytesAvailable() > 0; }
    bool isOpenBeforeEof() const { return m_owner.m_pAudioOutput && contentPending(); }
    bool isRunningOrIdleBeforeEof() const
    {
        if( !isOpenBeforeEof() ) return false;
        const QAudio::State st = m_owner.m_pAudioOutput->state();
        return st == QAudio::ActiveState || st == QAudio::IdleState;
    }
    bool isResetting() const { return m_resetting; }

    // r3 (adversary pass 7 A3 on 86546806): the content served since the newest handover (what the engine times the lag by)
    double contentServedSinceOpenMs() override
    {
        return m_gate ? m_gate->msForBytes( m_gate->servedSinceOpenBytes() ) : 0.0;
    }
    qint64 ticketServedContentBytes() const { return m_gate ? m_gate->servedSinceTicketOpenBytes() : 0; }

    double processedMs() override
    {
        return m_owner.m_pAudioOutput ? m_owner.m_pAudioOutput->processedUSecs() / 1000.0 : 0.0;
    }
    double servedMs() override { return m_gate ? m_gate->msForBytes( m_gate->servedBytes() ) : 0.0; }
    // AUDIO-SYNC-ANTI-DOUBLING-1 r2: on Qt 6, QAudioSink::bufferSize() - bytesFree() measures Qt 6's separate internal
    // ring buffer (in series with m_hostBufferMs) when ActiveState or IdleState with the gate open. On Qt 5,
    // QAudioOutput::bytesFree() already reflects WASAPI native render padding (already counted in m_hostBufferMs),
    // so Qt 5 returns 0.0 to avoid double-counting host buffer latency.
    double queuedRingMs() override
    {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        if( !m_owner.m_pAudioOutput || !m_gate || !m_gate->gateOpen() ) return 0.0;
        const QAudio::State st = m_owner.m_pAudioOutput->state();
        if( st != QAudio::ActiveState && st != QAudio::IdleState ) return 0.0;
        const qint64 bufSize = static_cast<qint64>( m_owner.m_pAudioOutput->bufferSize() );
        if( bufSize <= 0 ) return 0.0;
        const qint64 freeBytes = static_cast<qint64>( m_owner.m_pAudioOutput->bytesFree() );
        qint64 queuedBytes = bufSize - freeBytes;
        if( queuedBytes < 0 ) queuedBytes = 0;
        if( queuedBytes > bufSize ) queuedBytes = bufSize;
        const double ringCapMs = m_gate->msForBytes( bufSize );
        if( servedMs() - processedMs() > ringCapMs + 250.0 )
            m_owner.m_sinkStalled.store( true );
        return m_gate->msForBytes( queuedBytes );
#else
        return 0.0;
#endif
    }
    double maxRingMs() override
    {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        if( !m_owner.m_pAudioOutput || !m_gate ) return std::numeric_limits<double>::infinity();
        const qint64 bufSize = static_cast<qint64>( m_owner.m_pAudioOutput->bufferSize() );
        return bufSize > 0 ? m_gate->msForBytes( bufSize ) : std::numeric_limits<double>::infinity();
#else
        return std::numeric_limits<double>::infinity();
#endif
    }

    // PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (adversary A6 on 2a06342c): the clip's audio ends here on the video timeline. r3 fix
    // iteration 2 (pass 8 A2 on 2235d773): after its last nonzero sample frame (src/mlv/audio_mlv.c pads the synced PCM with
    // zero frames; a fixed 1024-frame cut ended a clip with one padding frame 21 ms early). Scanned once per held sink.
    double contentEndMs() override
    {
        const int bytesPerFrame = m_format.channelCount() * 2;
        const int sampleRate = m_format.sampleRate();
        if( bytesPerFrame <= 0 || sampleRate <= 0 ) return 0.0;
        if( m_audibleFrames < 0 ) m_audibleFrames = PlaybackAudioGate::audibleFrames( m_content, bytesPerFrame );
        return static_cast<double>( m_audibleFrames ) * 1000.0 / sampleRate;
    }

    const char *unhealthyReason() override
    {
        if( !m_owner.m_pAudioOutput || !m_gate ) return "closed";
        if( m_owner.m_pAudioOutput->error() != QAudio::NoError ) return "error";
        if( m_owner.m_pAudioOutput->state() == QAudio::StoppedState ) return "stopped";
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        if( QMediaDevices::defaultAudioOutput().id() != m_deviceId ) return "device_changed";
#endif
        return nullptr;
    }

private:
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (adversary pass 4 A6 on 50f4cb3f): a device that fails while the content plays (a
    // stream or open error; an underrun is no failure: a closed gate idles the sink) is published at once, so the drift
    // check stops reading the landed sync as a clock. The next successful open clears it.
    void watchSinkErrors() { watchSinkErrorsOf( m_owner.m_pAudioOutput ); }

    template <typename Sink>
    void watchSinkErrorsOf( Sink *sink )
    {
        AudioPlayback *owner = &m_owner;
        QObject::connect( sink, &Sink::stateChanged, owner, [owner, sink]( QAudio::State state )
        {
            const QAudio::Error error = sink->error();
            if( error == QAudio::OpenError || error == QAudio::IOError || error == QAudio::FatalError )
                owner->m_sinkFailed.store( true );
            // r3 fix iteration 2 (adversary pass 8 A4 on 2235d773): an underrun while the gate is open with content left
            // means no PCM reached the device for a while: the landed sync is no clock until the next handover clears it.
            // (Read through the owner, which outlives any queued call; the held sink and its gate live on this thread.)
            if( state == QAudio::IdleState && error == QAudio::UnderrunError
             && owner->m_pHeldSink && owner->m_pHeldSink->contentPending() )
                owner->m_sinkStalled.store( true );
            // AUDIO-SYNC-ANTI-DOUBLING-1: an unexpected stop while active audio is pending disables the audio clock cleanly
            if( state == QAudio::StoppedState
             && owner->m_pHeldSink && !owner->m_pHeldSink->isResetting() && owner->m_pHeldSink->contentPending() )
                owner->m_sinkFailed.store( true );
        } );
    }

    void resetSink()
    {
        // discard, not drain: the stream stops now and nothing it queued plays
        m_resetting = true;
        if( m_owner.m_pAudioOutput && m_gate ) m_owner.m_pAudioOutput->reset();
        m_gate.reset();
        m_resetting = false;
    }

    AudioPlayback &m_owner;
    QByteArray m_content;
    QAudioFormat m_format;
    QByteArray m_deviceId;
    std::unique_ptr<PlaybackAudioGate> m_gate;
    std::uint64_t m_openGeneration = 0;   // r13 (pass r13 A1): armed inside the commit, before handOver
    bool m_newTicketPending = false;      // r17: true until the current ticket's first handOver arms openAt()
    bool m_resetting = false;             // suppresses spurious sinkFailed during intentional resetSink()
    qint64 m_audibleFrames = -1;      // r3 fix iteration 2 (pass 8 A2): scanned at the first contentEndMs()
};

//Constructor
AudioPlayback::AudioPlayback( QObject *parent )
    : QObject( parent )
{
    m_audioEngineInitialized = false;
    m_audioEngineRunning = false;
    m_pByteArrayAudio = nullptr;
    m_pAudioStream = nullptr;
    m_pAudioOutput = nullptr;
}

//Destructor
AudioPlayback::~AudioPlayback()
{
    if( m_audioEngineInitialized ) resetAudioEngine();
}

//PLAYBACK-STARTUP-WAIT-PREWARM-1 Row A: queue work on the audio thread (in order), or run it here without one
template <typename F>
void AudioPlayback::post( F &&work )
{
    if( m_pWorkerThread ) QMetaObject::invokeMethod( this, std::forward<F>( work ), Qt::QueuedConnection );
    else work();
}

//Move this (parentless) object to its own thread
void AudioPlayback::startWorkerThread()
{
    if( m_pWorkerThread || parent() ) return;
    m_pWorkerThread = new QThread();
    m_pWorkerThread->setObjectName( QStringLiteral( "MLVApp audio" ) );
#ifdef Q_OS_WIN
    // started and finished are emitted on the new thread itself: COM lives exactly as long as the thread
    static thread_local bool comInitialized = false;
    connect( m_pWorkerThread, &QThread::started, []()
    {
        const HRESULT hr = CoInitializeEx( nullptr, COINIT_APARTMENTTHREADED );
        comInitialized = SUCCEEDED( hr );
    } );
    connect( m_pWorkerThread, &QThread::finished, []()
    {
        if( comInitialized ) CoUninitialize();
        comInitialized = false;
    } );
#endif
    moveToThread( m_pWorkerThread );
    m_pWorkerThread->start();
}

//Reset the engine on the audio thread, bring this object back to the caller's thread, then join. Both waits are
//bounded (r2: a WASAPI call hung on the audio thread used to hang ~MainWindow); false means the caller must not
//delete this object
bool AudioPlayback::shutdownWorkerThread()
{
    if( !m_pWorkerThread ) return true;
    QThread *callerThread = QThread::currentThread();
    const bool handedBack = playback_worker_join::runBounded( this, [this, callerThread]()
    {
        if( m_audioEngineInitialized ) resetEngineNow();
        delete m_pHoldTimer;
        m_pHoldTimer = nullptr;
        delete m_pStallWatchTimer;
        m_pStallWatchTimer = nullptr;
        moveToThread( callerThread );
    }, playback_worker_join::kHandBackTimeoutMs );
    if( !handedBack )
    {
        qWarning() << "AudioPlayback: the audio thread did not hand back within"
                   << playback_worker_join::kHandBackTimeoutMs << "ms; leaving it running";
        return false;
    }
    if( !playback_worker_join::joinBounded( m_pWorkerThread, playback_worker_join::kJoinTimeoutMs ) )
    {
        qWarning() << "AudioPlayback: the audio thread did not finish within"
                   << playback_worker_join::kJoinTimeoutMs << "ms; leaving it running";
        m_pWorkerThread = nullptr;
        return false;
    }
    delete m_pWorkerThread;
    m_pWorkerThread = nullptr;
    return true;
}

//Initialize audio engine
void AudioPlayback::initAudioEngine( mlvObject_t *pMlvObject )
{
    playback_audio_start::AudioFormatSpec spec;
    if( pMlvObject )
    {
        spec.hasAudioFlag = doesMlvHaveAudio( pMlvObject ) != 0;
        spec.data = getMlvAudioData( pMlvObject );
        spec.sizeBytes = getMlvAudioSize( pMlvObject );
        spec.sampleRate = getMlvSampleRate( pMlvObject );
        spec.channels = getMlvAudioChannels( pMlvObject );
        spec.bitsPerSample = getMlvAudioBitsPerSample( pMlvObject );
        spec.audioFormat = pMlvObject->WAVI.format;
        spec.frameRate = getMlvFramerate( pMlvObject );
    }
    const playback_audio_start::AudioFormatValidation valid = playback_audio_start::validateAudioFormat( spec );
    if( !valid.valid )
    {
        if( spec.hasAudioFlag )
            qWarning() << "AudioPlayback: disabling malformed clip audio (" << valid.reason << ")";
        m_hasValidAudio.store( false );
        resetAudioEngine();
        return;
    }

    if( m_pWorkerThread )
    {
        // the mlvObject owns the samples: copy whole aligned frames here, on the caller's thread, and open the sink on the audio thread
        const QByteArray audio( reinterpret_cast<const char *>( spec.data ),
                                static_cast<qsizetype>( valid.alignedSizeBytes ) );
        const uint32_t sampleRate = spec.sampleRate;
        const uint16_t channels = spec.channels;
        const double frameRate = spec.frameRate;
        m_hasValidAudio.store( true );
        post( [this, audio, sampleRate, channels, frameRate]()
        {
            initEngineFromBytes( audio, sampleRate, channels, frameRate );
        } );
        return;
    }

    if( m_audioEngineInitialized ) resetAudioEngine();

    m_audioSampleRate = spec.sampleRate;
    m_audioChannels = spec.channels;
    m_pMlvAudioData = getMlvAudioData( pMlvObject );
    m_mlvAudioSize = valid.alignedSizeBytes;
    m_mlvFrameRate = getMlvFramerate( pMlvObject );

    //Set up the format, eg.
    QAudioFormat format;
    format.setSampleRate( m_audioSampleRate );
    format.setChannelCount( m_audioChannels );
 #if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    format.setSampleSize( 16 );
    format.setCodec( "audio/pcm" );
    format.setByteOrder( QAudioFormat::LittleEndian );
    format.setSampleType( QAudioFormat::SignedInt );
    if( !format.isValid() )
    {
        qWarning() << "AudioPlayback: invalid legacy audio format; disabling audio";
        m_hasValidAudio.store( false );
        return;
    }
    m_pAudioOutput = new QAudioOutput( format, this );
#else
    format.setSampleFormat( QAudioFormat::Int16 );
    if( !format.isValid() || QMediaDevices::defaultAudioOutput().isNull() )
    {
        qWarning() << "AudioPlayback: invalid legacy audio format or no audio output device; disabling audio";
        m_hasValidAudio.store( false );
        return;
    }
    m_pAudioOutput = new QAudioSink(format, (QObject*)this );
#endif

    m_pByteArrayAudio = new QByteArray( reinterpret_cast<const char *>( m_pMlvAudioData ),
                                        static_cast<qsizetype>( m_mlvAudioSize ) );
    m_pAudioStream = new QDataStream(m_pByteArrayAudio, QIODevice::ReadWrite);
    m_pAudioStream->device()->seek( 0 );
#ifdef Q_OS_LINUX
    m_pAudioOutput->setBufferSize( 131072 );
#elif defined(Q_OS_WIN)
    m_pAudioOutput->setBufferSize( 32768 );
#else //Q_OS_OSX
    m_pAudioOutput->setBufferSize( 524288 );
#endif
    m_pAudioOutput->setVolume( 1.0 );

    m_audioEngineInitialized = true;
    m_audioEngineRunning = false;
    m_hasValidAudio.store( true );
}

//Row A: the engine for the audio thread, from samples already copied: the sink pulls from a gate (r2)
void AudioPlayback::initEngineFromBytes( const QByteArray &audio, uint32_t sampleRate, uint16_t channels, double frameRate )
{
    m_audioSampleRate = sampleRate;
    m_audioChannels = channels;
    m_pMlvAudioData = nullptr;
    m_mlvAudioSize = static_cast<uint64_t>( audio.size() );
    m_mlvFrameRate = frameRate;

    if( m_audioEngineInitialized ) resetEngineNow();

    QAudioFormat format;
    format.setSampleRate( m_audioSampleRate );
    format.setChannelCount( m_audioChannels );
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    format.setSampleSize( 16 );
    format.setCodec( "audio/pcm" );
    format.setByteOrder( QAudioFormat::LittleEndian );
    format.setSampleType( QAudioFormat::SignedInt );
#else
    format.setSampleFormat( QAudioFormat::Int16 );
#endif

    m_pHeldSink.reset( new HeldSink( *this, audio, format ) );
    m_pEngine.reset( new playback_audio_start::StartEngine( *m_pHeldSink ) );
    m_pEngine->setFps( m_mlvFrameRate );
    stopStallWatchTimer();
    m_sinkStalled.store( false );

    m_audioEngineInitialized = true;
    m_audioEngineRunning = false;
}

//Unload the audio of a mlv
void AudioPlayback::resetAudioEngine()
{
    m_hasValidAudio.store( false );
    post( [this]() { resetEngineNow(); } );
}

void AudioPlayback::resetEngineNow()
{
    if( !m_audioEngineInitialized ) return;

    if( m_pEngine )
    {
        // worker mode: close the held sink, then the sink itself (HeldSink owns it)
        if( m_pHoldTimer ) m_pHoldTimer->stop();
        stopStallWatchTimer();
        m_pEngine->reset();
        m_pEngine.reset();
        m_pHeldSink.reset();
    }
    else
    {
        stopNow();
        delete m_pAudioStream;
        delete m_pByteArrayAudio;
        delete m_pAudioOutput;
    }
    m_pAudioStream = nullptr;
    m_pByteArrayAudio = nullptr;
    m_pAudioOutput = nullptr;

    m_audioEngineInitialized = false;
    m_audioEngineRunning = false;
}

//Jump to frame
void AudioPlayback::jumpToPos( int frame )
{
    post( [this, frame]() { jumpToPosNow( frame ); } );
}

void AudioPlayback::jumpToPosNow( int frame )
{
    if( !m_audioEngineInitialized || !m_pAudioStream ) return;   // the legacy engine only

    const int bytesPerFrame = static_cast<int>( m_audioChannels ) * 2;
    const qint64 position = static_cast<qint64>( playback_audio_start::frameToByteOffset(
        frame, m_audioSampleRate, bytesPerFrame, m_mlvFrameRate, m_mlvAudioSize ) );
    m_pAudioStream->device()->seek( position );
}

//Play audio
void AudioPlayback::play()
{
    post( [this]() { playNow(); } );
}

void AudioPlayback::playNow()
{
    if( !m_audioEngineInitialized || !m_pAudioStream ) return;   // the legacy engine only

    if( m_audioEngineRunning )
    {
        m_pAudioOutput->resume();
        return;
    }

    m_pAudioOutput->start( m_pAudioStream->device() );
    m_pAudioOutput->resume();
    m_audioEngineRunning = true;
}

//Stop audio
void AudioPlayback::stop()
{
    // r2 row c: a sync posted before this stop (Play, first present, Pause before the audio thread ran it) is dropped
    m_session.invalidate();
    post( [this]()
    {
        // Row A: silence, but keep a held sink open and running. Closing it (MainWindow::resizeEvent stops the audio,
        // and the smoke places its window ~10 ms before Play: r1 leg d1426fe1) only made the next Play re-open it.
        if( m_pEngine )
        {
            stopHeldNow();
            return;
        }
        stopNow();
    } );
}

void AudioPlayback::stopHeldNow()
{
    if( !m_audioEngineInitialized || !m_pEngine ) return;
    stopStallWatchTimer();
    m_pEngine->stop();
    m_audioEngineRunning = false;
    armHoldTimer();
}

void AudioPlayback::stopNow()
{
    if( !m_audioEngineInitialized || !m_pAudioOutput ) return;

    if( !m_audioEngineRunning ) return;
    m_pAudioOutput->stop();
    m_pAudioOutput->reset();
    m_audioEngineRunning = false;
}

//Row A: hold the sink open, running and silent -- at every settled paused frame and at Play, so the first present
//only hands the content over. Prepares are coalesced: only the newest one queued runs (a scrub queues many). An open
//sink is kept at any frame; a suspended one is resumed (Play's prepare does that before the first present).
void AudioPlayback::prepare( int startFrame )
{
    Q_UNUSED( startFrame );   // the handover positions the content (PlaybackAudioStartPolicy.h)
    if( !m_pWorkerThread ) return;   // legacy: the start stays synchronous at the first present
    const quint64 ticket = ++m_prepareTicket;
    post( [this, ticket]()
    {
        if( ticket != m_prepareTicket.load() ) return;
        prepareNow();
    } );
}

void AudioPlayback::prepareNow()
{
    if( !m_audioEngineInitialized || !m_pEngine ) return;
    m_pEngine->prepare();
    if( !m_pEngine->isPlaying() ) armHoldTimer();
}

//An active stream can keep the machine from sleeping: a held sink that sees no Play for kAudioHeldRunningMs is
//suspended, and the next prepare or sync resumes it
void AudioPlayback::armHoldTimer()
{
    if( !m_pHoldTimer )
    {
        m_pHoldTimer = new QTimer( this );
        m_pHoldTimer->setSingleShot( true );
        m_pHoldTimer->setInterval( static_cast<int>( playback_audio_start::kAudioHeldRunningMs ) );
        connect( m_pHoldTimer, &QTimer::timeout, this, [this]()
        {
            if( m_pEngine ) m_pEngine->holdExpired();
        } );
    }
    m_pHoldTimer->start();
}

// AUDIO-SYNC-ANTI-DOUBLING-1 r2: periodically poll processedUSecs() on the audio thread during active playback before
// EOF so a frozen device with a full ring latches m_sinkStalled within ~750 ms and disengages AV-sync cleanly.
void AudioPlayback::startStallWatchTimer()
{
    m_stallWatchdog.reset();
    if( !m_pStallWatchTimer )
    {
        m_pStallWatchTimer = new QTimer( this );
        m_pStallWatchTimer->setSingleShot( false );
        m_pStallWatchTimer->setInterval( 200 );
        connect( m_pStallWatchTimer, &QTimer::timeout, this, [this]() { pollStallWatchdogNow(); } );
    }
    if( m_pHeldSink && m_pHeldSink->isRunningOrIdleBeforeEof() )
        m_stallWatchdog.observe( true, m_pHeldSink->processedMs(), audioNowMs() );
    m_pStallWatchTimer->start();
}

void AudioPlayback::stopStallWatchTimer()
{
    if( m_pStallWatchTimer ) m_pStallWatchTimer->stop();
    m_stallWatchdog.reset();
}

void AudioPlayback::pollStallWatchdogNow()
{
    if( !m_audioEngineInitialized || !m_pHeldSink || !m_pHeldSink->isOpenBeforeEof() )
    {
        // Gate closed (pause/stop/reset) or audio reached EOF: stop polling until next handover
        stopStallWatchTimer();
        return;
    }
    // AUDIO-SYNC-ANTI-DOUBLING-1 r3: keep polling while gate is open before EOF (including IdleState, which Qt 5
    // WASAPI can remain in after priming while still pulling PCM); only disarm observation on Suspended/Stopped.
    const bool watchable = m_pHeldSink->isRunningOrIdleBeforeEof();
    if( m_stallWatchdog.observe( watchable, m_pHeldSink->processedMs(), audioNowMs() ) )
    {
        m_sinkStalled.store( true );
        if( m_pStallWatchTimer ) m_pStallWatchTimer->stop();
    }
}

//Row A, at a present: hand the content over so it is audible on the video timeline (resume or re-open first if needed)
void AudioPlayback::syncAndPlay( int frame, double presentWallMs, bool watch )
{
    const quint64 session = m_session.current();
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 (adversary A2/A3 on 2e678116): every posted sync gets a ticket; the worker publishes
    // it once the content was handed over (never for a failed, stale or dropped sync)
    const quint64 ticket = m_syncPostedTicket.fetch_add( 1 ) + 1;
    // r9 (sol adversary pass 20 A1 on 66f8f2e6): the Play this sync belongs to, read here on the GUI thread after its Play's
    // clearStartReport(): the worker's store of its report is dropped once a later Play has cleared the slot
    const std::uint64_t reportEpoch = m_report.epoch();
    post( [this, frame, presentWallMs, session, ticket, watch, reportEpoch]()
    {
        // r2 (adversary A1 on 2a06342c): the ticket lands only when THIS sync handed its content over (its report), never
        // on the engine's playing state (a failed re-open used to keep it from the sync before)
        StartReport report;
        syncAndPlayNow( frame, presentWallMs, session, ticket, watch, reportEpoch, &report );
        noteSyncOutcome( ticket, watch, session, report );
        m_syncFinish.leave();   // r11 (sol pass 24 A5): the outcome is final; the smoke barrier may pass (entered in the commit)
    } );
}

//r2 (adversary pass 4 A1 on 50f4cb3f): inside the commit that opened the gate (the session lock is held): the ticket's outcome
//is Landed before a stop's invalidate() or any later read can see it pending. r7 (adversary pass 16 A2 on 80f4a523): an awaited
//resync's ticket is watched HERE, with its note (the worker's lock; the GUI never blocks on it to watch)
void AudioPlayback::noteSyncHandedOver( quint64 ticket, bool watch )
{
    QMutexLocker lock( &m_reportMutex );
    if( watch ) m_syncOutcomes.watch( ticket );
    m_syncOutcomes.noteCommit( ticket );   // r10 (b-I1): a late-open retry may still commit; finished in noteSyncOutcome
}

void AudioPlayback::noteSyncOutcome( quint64 ticket, bool watch, quint64 session, StartReport report )
{
    QMutexLocker lock( &m_reportMutex );
    // r15/r17: one atomic decision under m_reportMutex for both the first-start report and the resync outcome.
    // Read m_session.isCurrent(session) FIRST, then ticketServedContentBytes() (which acquires m_gate->m_mutex):
    // servedSinceTicketOpenBytes() was atomically zeroed inside this ticket's first openAt() under m_mutex (so prior-ticket
    // pulls never bleed in) and is preserved across retries of the same ticket.
    const bool sessionCurrent = m_session.isCurrent( session );
    const bool deliveredPcm = m_pHeldSink && ( m_pHeldSink->ticketServedContentBytes() > 0 );
    const bool fencedNoAudio = report.handedOver && !report.stale && !sessionCurrent && !deliveredPcm;
    if( fencedNoAudio )
    {
        report.stale = true;
        report.sink = "stale";
    }
    const bool landed = report.handedOver && !report.stale;
    if( report.valid ) m_report.store( report );
    if( !report.handedOver )   // a handover's outcome (and its watch) was noted in its commit
    {
        if( watch ) m_syncOutcomes.watch( ticket );
        m_syncOutcomes.note( ticket, false );
    }
    // r13 fix iteration 2 / r15: a handover a stop outdated with zero PCM served is no landing (refunded, never charged)
    else if( !landed ) m_syncOutcomes.note( ticket, false );
    else m_syncOutcomes.finish( ticket );   // r10 (b-I1): every retry is done: the retained open is the landing
    if( landed )
    {
        m_landedSync.ticket = ticket;
        m_landedSync.audibleFromMs = report.audibleFromMs;
        m_landedSync.contentEndMs = report.contentEndMs;
        m_landedSync.contentLagMs = report.contentLagMs;   // r3 (pass 6 A1): the kept open's lag
        m_syncLandedTicket.store( ticket );
    }
}

//r3 (adversary pass 7 A5 on 86546806): the smoke end's barrier, so every handover whose gate had already opened is booked. Not a
//stop. r5 (adversary pass 12 A1 on 0608c720): false when the bounded wait timed out: the caller leaves its tickets unsettled.
//r11 (sol pass 24 A5): a committed sync is waited for until its outcome is final (SyncFinishGate). Fix iteration 1 (sol pass 25
//A1/A2 on c85eced8): ONE deadline covers the gate hold and the report-lock wait, and the outcomes are read while the gate is held
//(a commit blocks in enter() before its gate opens), so a snapshot that passed never reads an opened ticket Pending.
bool AudioPlayback::finalSyncOutcomes( const std::vector<quint64> &tickets,
                                       std::vector<playback_audio_start::SyncOutcomeLog::Outcome> *outcomes )
{
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds( playback_audio_start::SessionStamp::kBarrierWaitMs );
    return playback_audio_start::finalOutcomeSnapshot( m_syncFinish, deadline,
        [this]( std::chrono::steady_clock::time_point d )
        {   // r12 (sol pass 27 A1/A2): a steady poll of non-timed tries against the one deadline, never a relative wait that starts late
            return playback_audio_start::tryLockBy( d, [this]() { return m_reportMutex.tryLock(); }, [this]() { m_reportMutex.unlock(); },
                                                    playback_audio_start::steadyNow, playback_audio_start::yieldPause );
        },
        [this]() { m_reportMutex.unlock(); },
        [this, &tickets, outcomes]()
        {
            outcomes->clear();
            for( const quint64 ticket : tickets ) outcomes->push_back( m_syncOutcomes.outcome( ticket ) );
        },
        []() { return std::chrono::steady_clock::now(); } );   // r11 fix iteration 2 (pass 26 A1): a lock past the deadline reads nothing
}

//r13 (sol r12 key B1 on 087255fa): the GUI's report-lock waits are steady polls of non-timed tries against ONE kReportWaitMs
//deadline (playback_audio_start::tryLockBy / readBy), never QMutex::tryLock( ms ), whose fast path returns a lock freed after
//its bound to a thread resumed late. A read is kept only when it ended inside the deadline.
std::chrono::steady_clock::time_point AudioPlayback::reportDeadline()
{
    return playback_audio_start::steadyNow() + std::chrono::milliseconds( kReportWaitMs );
}

bool AudioPlayback::lockReportBy( std::chrono::steady_clock::time_point deadline ) const
{
    return playback_audio_start::tryLockBy( deadline, [this]() { return m_reportMutex.tryLock(); }, [this]() { m_reportMutex.unlock(); },
                                            playback_audio_start::steadyNow, playback_audio_start::yieldPause );
}

template <typename Read>
bool AudioPlayback::readReportBy( std::chrono::steady_clock::time_point deadline, Read &&read ) const
{
    return playback_audio_start::readBy( deadline, [this]() { return m_reportMutex.tryLock(); }, [this]() { m_reportMutex.unlock(); },
                                         read, playback_audio_start::steadyNow, playback_audio_start::yieldPause );
}

//r5 (adversary pass 12 A1 on 0608c720): the GUI never waits longer than kReportWaitMs on a report mutex a descheduled audio
//worker may hold (inside a commit): an outcome it could not read is Pending (the ticket stays awaited, reported unsettled).
//r13 (B1): an outcome read past the deadline is Pending too (never settled late)
playback_audio_start::SyncOutcomeLog::Outcome AudioPlayback::syncOutcome( quint64 ticket ) const
{
    playback_audio_start::SyncOutcomeLog::Outcome outcome = playback_audio_start::SyncOutcomeLog::Outcome::Pending;
    if( !readReportBy( reportDeadline(), [&]() { outcome = m_syncOutcomes.outcome( ticket ); } ) )
        return playback_audio_start::SyncOutcomeLog::Outcome::Pending;
    return outcome;
}

//r7 (adversary pass 16 A2 on 80f4a523): GUI thread. Never waits longer than kReportWaitMs; a release it could not apply is kept
//and applied by the next one that can (a late release only keeps an outcome longer). r13 (B1): a steady poll; a lock past the
//deadline is let go and the release kept
void AudioPlayback::releaseSyncOutcome( quint64 ticket )
{
    const std::chrono::steady_clock::time_point deadline = reportDeadline();
    m_deferredReleases.release( m_syncOutcomes, ticket, [this, deadline]() { return lockReportBy( deadline ); },
                                [this]() { m_reportMutex.unlock(); } );
}

//r5 (pass 12 A1 sibling): read at every tick and present: bounded like syncOutcome; unread is no landed sync (no clock this check).
//r13 (B1): a read past the deadline is unread
AudioPlayback::LandedSync AudioPlayback::landedSync() const
{
    LandedSync landed;
    if( !readReportBy( reportDeadline(), [&]() { landed = m_landedSync; } ) ) return LandedSync();
    return landed;
}

void AudioPlayback::syncAndPlayNow( int frame, double presentWallMs, quint64 session, quint64 ticket, bool watch,
                                    std::uint64_t reportEpoch, StartReport *out )
{
    if( !m_audioEngineInitialized || !m_pEngine ) return;
    if( !m_session.isCurrent( session ) ) return;   // stopped since it was posted: no blip

    if( m_pHoldTimer ) m_pHoldTimer->stop();
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 (adversary A6 on 5a8f73b3, A3 on 2a06342c): a stop() posted while this sync's open or
    // resume blocked (Drop Frame toggled off, Play off) wins the handover: the session check and the gate open are one
    // step, and the stop's invalidate() waits for a handover already in progress.
    if( m_pHeldSink ) m_pHeldSink->beginTicketCommit();   // r17: first handOver zeroes ticket PCM counter atomically under gate mutex
    StartReport report = m_pEngine->syncCommit( frame, presentWallMs, [this, session, ticket, watch]( auto &&handOver )
    {
        return m_session.runIfCurrent( session, [&]()
        {
            m_syncFinish.enter();   // r11 (sol pass 24 A5): held from the first commit until the outcome is final
            if( m_pHeldSink ) m_pHeldSink->armOpenGeneration( session );   // r13 (pass r13 A1): the gate's fence generation
            handOver();
            noteSyncHandedOver( ticket, watch );
        } );
    } );
    m_audioEngineRunning = m_pEngine->isPlaying();
    if( report.handedOver && !report.stale ) startStallWatchTimer();
    else stopStallWatchTimer();
    if( report.resumeMs > playback_audio_start::kAudioResumeSlackMs )
        qInfo().noquote() << QStringLiteral( "AudioPlayback: slow resume %1 ms; the handover re-anchored the audio" )
                                 .arg( report.resumeMs, 0, 'f', 3 );
    if( std::strcmp( report.mode, "reopen" ) == 0 && std::strcmp( report.health, "closed" ) != 0 )
        qInfo().noquote() << QStringLiteral( "AudioPlayback: held sink unhealthy (%1); re-opened in %2 ms" )
                                 .arg( QString::fromLatin1( report.health ) )
                                 .arg( report.reopenMs, 0, 'f', 3 );
    report.epoch = reportEpoch;   // r9 (pass 20 A1): the slot drops it once a later Play has cleared
    // r15: stale/landed adjudication and FirstReportSlot store run together under m_reportMutex in noteSyncOutcome
    if( out ) *out = report;
}

//The legacy synchronous start (stop, jumpToPos, play on the GUI thread) just ran
void AudioPlayback::noteLegacyStart( int syncFrame, int displayFrame )
{
    StartReport report;
    report.valid = true;
    report.mode = playback_audio_start::modeName( playback_audio_start::Mode::Legacy );
    report.syncFrame = displayFrame;
    report.seekFrame = syncFrame;
    // the GUI thread was blocked through the open and the pace clock starts after it: the audio leads the video by
    // the frames the sync position is ahead of the presented one
    if( m_mlvFrameRate > 0.0 )
        report.avOffsetEstMs = ( syncFrame - displayFrame ) * 1000.0 / m_mlvFrameRate;
    report.epoch = m_report.epoch();   // r9 (pass 20 A1): this Play's (the GUI thread cleared it at the Play)
    // r7 (adversary pass 16 A2 on 80f4a523): the GUI thread waits at most kReportWaitMs (the report is a diagnostic).
    // r13 (B1): a steady poll; a lock past the deadline stores nothing
    if( !lockReportBy( reportDeadline() ) ) return;
    m_report.store( report );
    m_reportMutex.unlock();
}

//audio thread
void AudioPlayback::storeReport( const StartReport &report )
{
    QMutexLocker lock( &m_reportMutex );
    m_report.store( report );   // the Play's first start; later re-syncs (seek, loop) keep it
}

//r7 (adversary pass 16 A2 on 80f4a523): GUI thread, no lock: the next store or read applies the clear first
void AudioPlayback::clearStartReport()
{
    m_report.requestClear();
}

//r7 (adversary pass 16 A2 on 80f4a523): GUI thread (the smoke summary): waits at most kReportWaitMs; unread is an invalid report.
//r13 (B1): a read past the deadline is unread
AudioPlayback::StartReport AudioPlayback::startReport() const
{
    StartReport report;
    if( !readReportBy( reportDeadline(), [&]() { report = m_report.read(); } ) ) return StartReport();
    return report;
}
