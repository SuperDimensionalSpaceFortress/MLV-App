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
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        // QAudioSink binds its device when it is made: after a default-device change, make it again on the new one
        const QAudioDevice device = QMediaDevices::defaultAudioOutput();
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
        m_owner.m_pAudioOutput->start( m_gate.get() );
        // the first fill runs on Qt's stream thread, started inside start(): give it a moment to land
        for( int i = 0; i < 20 && m_owner.m_pAudioOutput->processedUSecs() == 0
                        && m_owner.m_pAudioOutput->error() == QAudio::NoError; ++i )
            QThread::msleep( 1 );
        setMuted( false );   // r3 (pass 7 A4): a fresh open plays at full volume (setVolume above)
        const bool opened = m_owner.m_pAudioOutput->error() == QAudio::NoError
                         && m_owner.m_pAudioOutput->state() != QAudio::StoppedState;
        if( opened ) m_owner.m_sinkFailed.store( false );
        return opened;
    }

    void close() override { resetSink(); }
    void suspend() override { if( m_owner.m_pAudioOutput ) m_owner.m_pAudioOutput->suspend(); }
    void resume() override { if( m_owner.m_pAudioOutput ) m_owner.m_pAudioOutput->resume(); }
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 r3 (adversary pass 6 A5 on b881e24b): a stop (Drop Frame off, Pause, conform, resize, the
    // clip end) closes the gate AND mutes the sink: what Qt already pulled into its ring (up to ~80 ms of PCM) plays at zero
    // volume instead of running on after the stop. Not a reset: that stops the stream, and the next Play would re-open it.
    void silence() override
    {
        ++m_unmuteGeneration;   // r3 (pass 7 A4): an unmute an earlier handover scheduled never runs after this stop
        setMuted( true );
        if( m_owner.m_pAudioOutput ) m_owner.m_pAudioOutput->setVolume( 0.0 );
        if( m_gate ) m_gate->closeGate( 0 );
    }

    // r3 (adversary pass 7 A4 on 86546806): \a queuedMs of old output (served before the stop, still in Qt's ring) plays ahead
    // of the new content. A muted sink stays muted until it has played out (plus kUnmuteGuardMs, pass 8 A3: Qt moves the ring
    // into the host buffer once a device period): a precise single-shot timer on this (the audio) thread unmutes it then, unless
    // a later stop or handover superseded it. The gate is the timer's context, so a sink reset (which destroys the gate) cancels
    // it. Fix iteration 2 (pass 8 A5 on 2235d773): called BEFORE the commit, so no volume call runs under the session lock.
    // r10 design machine (a) (sol pass 21 A2/A3 on 279b5dfc): the unmute belongs to this handover's unmute generation AND its play
    // session (AudioPlayback::m_handoverSession; a stop bumps the session on the GUI thread before stop() returns). The timed path
    // re-checks the drain at every fire (decideUnmute: the old PCM served before the handover, plus the guard, processed); both
    // paths unmute only through guardedUnmute, under the stop barrier.
    // r10 fix iteration 1 (sol pass 23 A2 on f0cd31f2): a muted sink is unmuted only through that drain check, also when the
    // engine's \a queuedMs is 0 (the estimate leaves out the host buffer, where old PCM can still sit); an unmuted sink (a fresh open
    // plays at full volume) is left alone. Decided once now, then at each timer fire.
    void beforeHandOver( double queuedMs ) override
    {
        Q_UNUSED( queuedMs );   // r10: the sink's own served/processed counters decide (decideUnmute)
        const quint64 generation = ++m_unmuteGeneration;
        const quint64 session = m_owner.m_handoverSession;
        if( !m_owner.m_pAudioOutput || !m_gate || !m_muted ) return;
        const double servedAtHandoverMs = servedMs();   // everything served before the gate opens is old PCM
        const playback_audio_start::UnmuteDecision d =
            playback_audio_start::decideUnmute( m_owner.m_session.isCurrent( session ), servedAtHandoverMs, processedMs() );
        if( d.step == playback_audio_start::UnmuteStep::Wait ) armUnmute( generation, session, servedAtHandoverMs, d.waitMs );
        else if( d.step == playback_audio_start::UnmuteStep::Unmute ) guardedUnmute( session );   // r3 (A5): drained already: unmuted before the gate opens
    }

    // inside the commit (the session lock): only the gate open, and the stall flag of the previous landing cleared
    void handOver( double contentMs ) override
    {
        m_owner.m_sinkStalled.store( false );   // r3 fix iteration 2 (pass 8 A4): a new landing is a new clock
        if( m_gate ) m_gate->openAt( m_gate->bytesForMs( contentMs ) );
    }

    // r3 fix iteration 2 (pass 8 A4 on 2235d773): the gate is open with content left to serve (an underrun then is a stall)
    bool contentPending() const { return m_gate && m_gate->gateOpen() && m_gate->bytesAvailable() > 0; }

    // r3 (adversary pass 7 A3 on 86546806): the content served since the newest handover (what the engine times the lag by)
    double contentServedSinceOpenMs() override
    {
        return m_gate ? m_gate->msForBytes( m_gate->servedSinceOpenBytes() ) : 0.0;
    }

    double processedMs() override
    {
        return m_owner.m_pAudioOutput ? m_owner.m_pAudioOutput->processedUSecs() / 1000.0 : 0.0;
    }
    double servedMs() override { return m_gate ? m_gate->msForBytes( m_gate->servedBytes() ) : 0.0; }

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
        } );
    }

    // r10 (a-I2): a precise single-shot on this (the audio) thread; the gate is its context, so a sink reset (which destroys the
    // gate) cancels it. A fire whose drain is not done re-arms for the remainder; a superseded one (a newer handover or silence()
    // bumped the generation, or a stop the session) does nothing.
    void armUnmute( quint64 generation, quint64 session, double servedAtHandoverMs, double delayMs )
    {
        if( !m_gate ) return;
        QTimer::singleShot( static_cast<int>( std::ceil( delayMs > 1.0 ? delayMs : 1.0 ) ), Qt::PreciseTimer, m_gate.get(),
                            [this, generation, session, servedAtHandoverMs]()
        {
            const bool current = generation == m_unmuteGeneration && m_owner.m_session.isCurrent( session );
            const playback_audio_start::UnmuteDecision d =
                playback_audio_start::decideUnmute( current, servedAtHandoverMs, processedMs() );
            if( d.step == playback_audio_start::UnmuteStep::Wait ) armUnmute( generation, session, servedAtHandoverMs, d.waitMs );
            else if( d.step == playback_audio_start::UnmuteStep::Unmute ) guardedUnmute( session );
        } );
    }

    // r10 (a-I1): the one unmute. It runs only while \a session is current, inside the stop barrier (SessionStamp's lock, which a
    // stop's invalidate() waits for after publishing the stop), and re-checks the session after the volume call: a stop that
    // returned is never followed by an unmute. r7 (pass 16 A5): sinkMuted is published once the sink is really unmuted.
    void guardedUnmute( quint64 session )
    {
        m_owner.m_session.runIfCurrent( session, [this, session]()
        {
            if( !m_owner.m_pAudioOutput ) return;
            m_owner.m_pAudioOutput->setVolume( 1.0 );
            setMuted( false );
            if( !m_owner.m_session.isCurrent( session ) )
            {
                m_owner.m_pAudioOutput->setVolume( 0.0 );
                setMuted( true );
            }
        } );
    }
    // end guardedUnmute

    // r7 (adversary pass 16 A5 on 80f4a523): every mute change is published to the GUI (AudioPlayback::sinkMuted), so the drift
    // check never reads a landed sync as a clock while its content plays unheard
    void setMuted( bool muted )
    {
        m_muted = muted;
        m_owner.m_sinkMuted.store( muted );
    }

    void resetSink()
    {
        // discard, not drain: the stream stops now and nothing it queued plays
        if( m_owner.m_pAudioOutput && m_gate ) m_owner.m_pAudioOutput->reset();
        m_gate.reset();
    }

    AudioPlayback &m_owner;
    QByteArray m_content;
    QAudioFormat m_format;
    QByteArray m_deviceId;
    std::unique_ptr<PlaybackAudioGate> m_gate;
    quint64 m_unmuteGeneration = 0;   // r3 (pass 7 A4): audio thread only
    bool m_muted = false;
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
    if( !doesMlvHaveAudio( pMlvObject ) ) return;

    if( m_pWorkerThread )
    {
        // the mlvObject owns the samples: copy them here, on the caller's thread, and open the sink on the audio thread
        const QByteArray audio( reinterpret_cast<const char *>( getMlvAudioData( pMlvObject ) ),
                                static_cast<qsizetype>( getMlvAudioSize( pMlvObject ) ) );
        const uint32_t sampleRate = getMlvSampleRate( pMlvObject );
        const uint16_t channels = getMlvAudioChannels( pMlvObject );
        const double frameRate = getMlvFramerate( pMlvObject );
        post( [this, audio, sampleRate, channels, frameRate]()
        {
            initEngineFromBytes( audio, sampleRate, channels, frameRate );
        } );
        return;
    }

    m_audioSampleRate = getMlvSampleRate( pMlvObject );
    m_audioChannels = getMlvAudioChannels( pMlvObject );
    m_pMlvAudioData = getMlvAudioData( pMlvObject );
    m_mlvAudioSize = getMlvAudioSize( pMlvObject );
    m_mlvFrameRate = getMlvFramerate( pMlvObject );

    if( m_audioEngineInitialized ) resetAudioEngine();

    //Set up the format, eg.
    QAudioFormat format;
    format.setSampleRate( m_audioSampleRate );
    format.setChannelCount( m_audioChannels );
 #if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    format.setSampleSize( 16 );
    format.setCodec( "audio/pcm" );
    format.setByteOrder( QAudioFormat::LittleEndian );
    format.setSampleType( QAudioFormat::SignedInt );
    m_pAudioOutput = new QAudioOutput( format, this );
#else
    format.setSampleFormat( QAudioFormat::Int16 );
    m_pAudioOutput = new QAudioSink(format, (QObject*)this );
#endif

    m_pByteArrayAudio = new QByteArray();
    m_pAudioStream = new QDataStream(m_pByteArrayAudio, QIODevice::ReadWrite);

    for( uint64_t x = 0; x < m_mlvAudioSize; x++ )
    {
        (*m_pAudioStream) << m_pMlvAudioData[x];
    }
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

    m_audioEngineInitialized = true;
    m_audioEngineRunning = false;
}

//Unload the audio of a mlv
void AudioPlayback::resetAudioEngine()
{
    post( [this]() { resetEngineNow(); } );
}

void AudioPlayback::resetEngineNow()
{
    if( !m_audioEngineInitialized ) return;

    if( m_pEngine )
    {
        // worker mode: close the held sink, then the sink itself (HeldSink owns it)
        if( m_pHoldTimer ) m_pHoldTimer->stop();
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

    qint64 position = 4 * (qint64)( frame * m_audioSampleRate / m_mlvFrameRate );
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
        noteSyncOutcome( ticket, watch, report.handedOver && m_session.isCurrent( session ), report );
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

void AudioPlayback::noteSyncOutcome( quint64 ticket, bool watch, bool landed, const StartReport &report )
{
    {
        QMutexLocker lock( &m_reportMutex );
        if( !report.handedOver )   // a handover's outcome (and its watch) was noted in its commit
        {
            if( watch ) m_syncOutcomes.watch( ticket );
            m_syncOutcomes.note( ticket, false );
        }
        else m_syncOutcomes.finish( ticket );   // r10 (b-I1): every retry is done: the retained open is the landing
        if( landed )
        {
            m_landedSync.ticket = ticket;
            m_landedSync.audibleFromMs = report.audibleFromMs;
            m_landedSync.contentEndMs = report.contentEndMs;
            m_landedSync.contentLagMs = report.contentLagMs;   // r3 (pass 6 A1): the kept open's lag
        }
    }
    if( landed ) m_syncLandedTicket.store( ticket );
}

//r3 (adversary pass 7 A5 on 86546806): any thread. Waits for a commit in progress (the gate open and its ticket note), so an
//outcome read after it sees every handover whose gate had already opened. Not a stop. r5 (adversary pass 12 A1 on 0608c720):
//false when the bounded wait timed out with a commit still in progress: the caller leaves its awaited tickets unsettled.
bool AudioPlayback::syncBarrier()
{
    return m_session.barrier();
}

//r5 (adversary pass 12 A1 on 0608c720): the GUI never waits longer than kReportWaitMs on a report mutex a descheduled audio
//worker may hold (inside a commit): an outcome it could not read is Pending (the ticket stays awaited, reported unsettled)
playback_audio_start::SyncOutcomeLog::Outcome AudioPlayback::syncOutcome( quint64 ticket ) const
{
    if( !m_reportMutex.tryLock( kReportWaitMs ) ) return playback_audio_start::SyncOutcomeLog::Outcome::Pending;
    const playback_audio_start::SyncOutcomeLog::Outcome outcome = m_syncOutcomes.outcome( ticket );
    m_reportMutex.unlock();
    return outcome;
}

//r7 (adversary pass 16 A2 on 80f4a523): GUI thread. Never waits longer than kReportWaitMs; a release it could not apply is kept
//and applied by the next one that can (a late release only keeps an outcome longer)
void AudioPlayback::releaseSyncOutcome( quint64 ticket )
{
    m_deferredReleases.release( m_syncOutcomes, ticket, [this]() { return m_reportMutex.tryLock( kReportWaitMs ); },
                                [this]() { m_reportMutex.unlock(); } );
}

//r5 (pass 12 A1 sibling): read at every tick and present: bounded like syncOutcome; unread is no landed sync (no clock this check)
AudioPlayback::LandedSync AudioPlayback::landedSync() const
{
    if( !m_reportMutex.tryLock( kReportWaitMs ) ) return LandedSync();
    const LandedSync landed = m_landedSync;
    m_reportMutex.unlock();
    return landed;
}

void AudioPlayback::syncAndPlayNow( int frame, double presentWallMs, quint64 session, quint64 ticket, bool watch,
                                    std::uint64_t reportEpoch, StartReport *out )
{
    if( !m_audioEngineInitialized || !m_pEngine ) return;
    if( !m_session.isCurrent( session ) ) return;   // stopped since it was posted: no blip

    if( m_pHoldTimer ) m_pHoldTimer->stop();
    m_handoverSession = session;   // r10 (a): the session the held sink's unmute of this handover belongs to
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 (adversary A6 on 5a8f73b3, A3 on 2a06342c): a stop() posted while this sync's open or
    // resume blocked (Drop Frame toggled off, Play off) wins the handover: the session check and the gate open are one
    // step, and the stop's invalidate() waits for a handover already in progress.
    StartReport report = m_pEngine->syncCommit( frame, presentWallMs, [this, session, ticket, watch]( auto &&handOver )
    {
        return m_session.runIfCurrent( session, [&]()
        {
            handOver();
            noteSyncHandedOver( ticket, watch );
        } );
    } );
    m_audioEngineRunning = m_pEngine->isPlaying();
    if( report.resumeMs > playback_audio_start::kAudioResumeSlackMs )
        qInfo().noquote() << QStringLiteral( "AudioPlayback: slow resume %1 ms; the handover re-anchored the audio" )
                                 .arg( report.resumeMs, 0, 'f', 3 );
    if( std::strcmp( report.mode, "reopen" ) == 0 && std::strcmp( report.health, "closed" ) != 0 )
        qInfo().noquote() << QStringLiteral( "AudioPlayback: held sink unhealthy (%1); re-opened in %2 ms" )
                                 .arg( QString::fromLatin1( report.health ) )
                                 .arg( report.reopenMs, 0, 'f', 3 );
    report.epoch = reportEpoch;   // r9 (pass 20 A1): the slot drops it once a later Play has cleared
    storeReport( report );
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
    // r7 (adversary pass 16 A2 on 80f4a523): the GUI thread waits at most kReportWaitMs (the report is a diagnostic)
    if( !m_reportMutex.tryLock( kReportWaitMs ) ) return;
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

//r7 (adversary pass 16 A2 on 80f4a523): GUI thread (the smoke summary): waits at most kReportWaitMs; unread is an invalid report
AudioPlayback::StartReport AudioPlayback::startReport() const
{
    if( !m_reportMutex.tryLock( kReportWaitMs ) ) return StartReport();
    const StartReport report = m_report.read();
    m_reportMutex.unlock();
    return report;
}
