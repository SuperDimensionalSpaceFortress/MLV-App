/*!
 * \file PlaybackAudioStartPolicy.h
 * \brief How a Play's audio starts once the audio device lives on its own thread (pure, unit-tested).
 *
 * PLAYBACK-STARTUP-WAIT-PREWARM-1 Row A. On Bachelor the first Play-present blocked the GUI thread ~0.3-0.65 s in
 * the audio start (AudioPlayback::play(): QAudioSink::start opens the WASAPI device on every Play, since stop()
 * closes it), and the smoke stamp, the pace clock and the second frame all waited behind it.
 *
 * r1 opened the sink silently while paused and suspended it, and the first present resumed it. On Bachelor that
 * resume (IAudioClient::Start in Qt 6.10) took 0.3-0.63 s on 6 of 9 cuda legs, and the audio started at the prepared
 * frame when it returned, so it trailed the video by that long (r1b S5 MISS, 557 ms). r2:
 *  - The sink pulls from a gate (PlaybackAudioGate.h), never from the clip directly. While held the gate is closed:
 *    the sink runs and plays silence, and no content moves. A held sink is running, not suspended, so the first
 *    present has no device call on its path; after kAudioHeldRunningMs without a Play it is suspended (an active
 *    stream can keep the machine awake), and the Play that follows resumes it.
 *  - At the first present the audio thread hands the content over (opens the gate) only AFTER the sink can play:
 *    after a resume, or after a re-open when the held sink is gone or unhealthy. The content starts where the video
 *    timeline will be when it becomes audible: the presented frame, plus the time since the present, plus the output
 *    latency (what the sink already queued ahead of it). A slow resume or open then delays the sound, never the sync.
 *  - Each open serves kAudioPrimeMs of zeros first. The sink's first fill takes its host buffer from them, so the
 *    processed count right after the open measures that buffer (Qt 6.10 counts frames when they enter the host
 *    buffer, not when they play).
 *  - MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY=1: today's synchronous stop / jumpToPos / play on the GUI thread.
 */

#ifndef PLAYBACKAUDIOSTARTPOLICY_H
#define PLAYBACKAUDIOSTARTPOLICY_H

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

namespace playback_audio_start
{

/*! One frame period at 23.976 fps: a resume slower than this is logged slow (the handover re-anchors either way). */
inline constexpr double kAudioResumeSlackMs = 42.0;
/*! Zeros served at every open, so the sink's first fill (its host buffer) is measurable. */
inline constexpr double kAudioPrimeMs = 100.0;
/*! A held (silent, running) sink is suspended after this long without a Play. */
inline constexpr double kAudioHeldRunningMs = 60000.0;
/*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (adversary pass 5 A4 on 09877b30): a gate opened later than this after the clock read
 *  that positioned it is redone, at most kMaxHandoverAttempts opens in all. */
inline constexpr double kHandoverSlackMs = 2.0;
inline constexpr int kMaxHandoverAttempts = 3;

enum class Mode { Prepared, Reopen, Legacy };

inline const char *modeName( Mode mode )
{
    switch( mode )
    {
    case Mode::Prepared: return "prepared";
    case Mode::Reopen: return "reopen";
    case Mode::Legacy: return "legacy";
    }
    return "none";
}

/*! The held sink is used whenever it is open and healthy: the handover positions the content, so neither the frame
 *  it was prepared at nor the lag matters any more. A missing or unhealthy sink (a device change or a stream error
 *  since the prepare) is re-opened. */
inline Mode chooseMode( bool legacy, bool sinkOpen, bool sinkHealthy )
{
    if( legacy ) return Mode::Legacy;
    if( sinkOpen && sinkHealthy ) return Mode::Prepared;
    return Mode::Reopen;
}

inline double frameMs( int frame, double fps )
{
    if( !( fps > 0.0 ) ) return 0.0;
    return ( frame > 0 ? frame : 0 ) * 1000.0 / fps;
}

/*! AUDIO-SYNC-ANTI-DOUBLING-1: clip audio format and buffer bounds so malformed/corrupted MLV audio headers
 *  or empty/truncated buffers never divide by zero, overflow, or disrupt video playback. */
inline constexpr std::uint32_t kMinAudioSampleRate = 8000;
inline constexpr std::uint32_t kMaxAudioSampleRate = 384000;
inline constexpr std::uint16_t kMinAudioChannels = 1;
inline constexpr std::uint16_t kMaxAudioChannels = 8;
inline constexpr std::uint16_t kSupportedAudioBitsPerSample = 16;
inline constexpr std::uint16_t kSupportedAudioFormatPcm = 1;   // RIFF WAV WAVE_FORMAT_PCM (WAVI.format == 1)

struct AudioFormatSpec
{
    bool hasAudioFlag = false;
    const void *data = nullptr;
    std::uint64_t sizeBytes = 0;
    std::uint32_t sampleRate = 0;
    std::uint16_t channels = 0;
    std::uint16_t bitsPerSample = kSupportedAudioBitsPerSample;
    std::uint16_t audioFormat = kSupportedAudioFormatPcm;
    double frameRate = 0.0;
};

struct AudioFormatValidation
{
    bool valid = false;
    int bytesPerFrame = 0;
    std::uint64_t alignedSizeBytes = 0;
    const char *reason = "ok";
};

inline AudioFormatValidation validateAudioFormat( const AudioFormatSpec &spec )
{
    AudioFormatValidation out;
    if( !spec.hasAudioFlag )
    {
        out.reason = "no_audio";
        return out;
    }
    if( !spec.data || spec.sizeBytes == 0 )
    {
        out.reason = "empty_buffer";
        return out;
    }
    if( spec.sampleRate < kMinAudioSampleRate || spec.sampleRate > kMaxAudioSampleRate )
    {
        out.reason = "invalid_sample_rate";
        return out;
    }
    if( spec.channels < kMinAudioChannels || spec.channels > kMaxAudioChannels )
    {
        out.reason = "invalid_channels";
        return out;
    }
    if( spec.bitsPerSample == 0 || ( spec.bitsPerSample % 8 ) != 0 || spec.bitsPerSample != kSupportedAudioBitsPerSample )
    {
        out.reason = "invalid_bits_per_sample";
        return out;
    }
    if( spec.audioFormat != kSupportedAudioFormatPcm )
    {
        out.reason = "unsupported_audio_format";
        return out;
    }
    if( !std::isfinite( spec.frameRate ) || !( spec.frameRate > 0.0 ) )
    {
        out.reason = "invalid_frame_rate";
        return out;
    }
    const int bytesPerFrame = static_cast<int>( spec.channels ) * static_cast<int>( spec.bitsPerSample / 8 );
    const std::uint64_t maxBufferBytes = static_cast<std::uint64_t>( std::numeric_limits<std::ptrdiff_t>::max() );
    if( spec.sizeBytes > maxBufferBytes )
    {
        out.reason = "oversized_buffer";
        return out;
    }
    const std::uint64_t alignedSize = spec.sizeBytes - ( spec.sizeBytes % static_cast<std::uint64_t>( bytesPerFrame ) );
    if( alignedSize < static_cast<std::uint64_t>( bytesPerFrame ) )
    {
        out.reason = "truncated_buffer";
        return out;
    }
    out.valid = true;
    out.bytesPerFrame = bytesPerFrame;
    out.alignedSizeBytes = alignedSize;
    out.reason = "ok";
    return out;
}

/*! AUDIO-SYNC-ANTI-DOUBLING-1: overflow-safe frame -> byte offset conversion clamped to [0, alignedSizeBytes]. */
inline std::int64_t frameToByteOffset( int frame, std::uint32_t sampleRate, int bytesPerFrame,
                                       double frameRate, std::uint64_t alignedSizeBytes )
{
    if( frame <= 0 || sampleRate == 0 || bytesPerFrame <= 0
     || !std::isfinite( frameRate ) || !( frameRate > 0.0 ) || alignedSizeBytes == 0 )
        return 0;
    const std::uint64_t bpf = static_cast<std::uint64_t>( bytesPerFrame );
    const std::uint64_t maxFrames = alignedSizeBytes / bpf;
    if( maxFrames == 0 ) return 0;
    const double samples = std::floor( static_cast<double>( frame ) * static_cast<double>( sampleRate ) / frameRate + 1e-9 );
    if( !std::isfinite( samples ) || !( samples > 0.0 ) ) return 0;
    const std::uint64_t maxInt64Frames = static_cast<std::uint64_t>( std::numeric_limits<std::int64_t>::max() ) / bpf;
    const std::uint64_t limitFrames = maxFrames < maxInt64Frames ? maxFrames : maxInt64Frames;
    if( samples >= static_cast<double>( limitFrames ) )
        return static_cast<std::int64_t>( limitFrames * bpf );
    return static_cast<std::int64_t>( static_cast<std::uint64_t>( samples ) * bpf );
}

/*! AUDIO-SYNC-ANTI-DOUBLING-1 r2: wall-clock stall watchdog for processedUSecs(). Even if an audio device freezes with a
 *  full ring (where served - processed stays == ringCapMs forever), zero forward progress in processedMs for >= kStallTimeoutMs
 *  while active with the gate open and before audio EOF latches stalled() = true so AV-sync disengages cleanly. */
class SinkProgressWatchdog
{
public:
    static constexpr double kStallTimeoutMs = 750.0;

    void reset()
    {
        m_armed = false;
        m_stalled = false;
        m_lastProcessedMs = 0.0;
        m_lastProgressWallMs = 0.0;
    }

    bool observe( bool active, double processedMs, double wallNowMs )
    {
        if( !active || !std::isfinite( processedMs ) || !std::isfinite( wallNowMs ) )
        {
            m_armed = false;
            return m_stalled;
        }
        if( !m_armed )
        {
            m_armed = true;
            m_lastProcessedMs = processedMs;
            m_lastProgressWallMs = wallNowMs;
            return m_stalled;
        }
        if( processedMs > m_lastProcessedMs + 1e-6 )
        {
            m_lastProcessedMs = processedMs;
            m_lastProgressWallMs = wallNowMs;
            return m_stalled;
        }
        if( wallNowMs - m_lastProgressWallMs >= kStallTimeoutMs )
            m_stalled = true;
        return m_stalled;
    }

    bool stalled() const { return m_stalled; }

private:
    bool m_armed = false;
    bool m_stalled = false;
    double m_lastProcessedMs = 0.0;
    double m_lastProgressWallMs = 0.0;
};

/*! AUDIO-SYNC-ANTI-DOUBLING-1: unread audio queued in the sink's ring buffer ahead of a new open: the larger of
 *  served - processed and the sink's direct queued-buffer report (bufferSize() - bytesFree()), clamped to maxRingMs
 *  so an active sink never under-counts its ring buffer if processedUSecs() drifted ahead of servedBytes(), never
 *  blows up if processedUSecs() stalled, and never double-counts when both agree. */
inline double queuedBufferMs( double servedMs, double processedMs, double reportedQueuedMs = 0.0,
                              double maxRingMs = std::numeric_limits<double>::infinity() )
{
    const double cap = ( !std::isnan( maxRingMs ) && maxRingMs >= 0.0 ) ? maxRingMs : std::numeric_limits<double>::infinity();
    const double diff = servedMs - processedMs;
    double fromCounts = ( std::isfinite( diff ) && diff > 0.0 ) ? diff : 0.0;
    double fromSink = ( std::isfinite( reportedQueuedMs ) && reportedQueuedMs > 0.0 ) ? reportedQueuedMs : 0.0;
    if( fromCounts > cap ) fromCounts = cap;
    if( fromSink > cap ) fromSink = cap;
    return fromSink > fromCounts ? fromSink : fromCounts;
}

/*! What plays before content handed over now: zeros or content already in the sink's ring (served minus
 *  processed, or the sink's direct ring occupancy when larger), then its host buffer. */
inline double outputLatencyMs( double servedMs, double processedMs, double hostBufferMs, double reportedQueuedMs = 0.0,
                               double maxRingMs = std::numeric_limits<double>::infinity() )
{
    return queuedBufferMs( servedMs, processedMs, reportedQueuedMs, maxRingMs )
         + ( ( std::isfinite( hostBufferMs ) && hostBufferMs > 0.0 ) ? hostBufferMs : 0.0 );
}

/*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r4 (adversary pass 9 A1 on 75194f5d): a gate opened at \a openedContentMs that has served
 *  \a servedSinceOpenMs since has reached the track's end (\a contentEndMs, within a millisecond of sample rounding): nothing
 *  newer is served, so the time since the backend drained it says nothing about lag. An unknown end is never reached. */
inline constexpr double kContentEndToleranceMs = 1.0;
inline bool contentExhausted( double openedContentMs, double servedSinceOpenMs, double contentEndMs )
{
    if( !std::isfinite( contentEndMs ) || !std::isfinite( openedContentMs ) || !std::isfinite( servedSinceOpenMs ) ) return false;
    return openedContentMs + servedSinceOpenMs >= contentEndMs - kContentEndToleranceMs;
}

/*! Where the content starts so it is on the video timeline when audible: \a frame was presented \a sincePresentMs
 *  ago, and the content becomes audible \a latencyMs from now. */
inline double handoverContentMs( int frame, double sincePresentMs, double latencyMs, double fps )
{
    return frameMs( frame, fps ) + ( sincePresentMs > 0.0 ? sincePresentMs : 0.0 ) + ( latencyMs > 0.0 ? latencyMs : 0.0 );
}

/*! App-side A/V offset (the r1 pre-registered quantity): the audio content time (it starts at \a audioFrame, plus
 *  \a audioPlayedMs already consumed) minus the video timeline time (\a videoFrame was presented \a sincePresentMs
 *  earlier). Signed: audio late is negative. It takes the moment of the handover as the moment of sound; the
 *  audible reading subtracts the output latency. */
inline double avOffsetEstMs( int audioFrame, double audioPlayedMs, int videoFrame, double sincePresentMs, double fps )
{
    if( !( fps > 0.0 ) ) return 0.0;
    const double audioMs = audioFrame * 1000.0 / fps + audioPlayedMs;
    const double videoMs = videoFrame * 1000.0 / fps + sincePresentMs;
    return audioMs - videoMs;
}

struct StartReport
{
    bool valid = false;
    const char *mode = "none";      // prepared | reopen | legacy
    const char *sink = "none";      // running | resumed | opened | failed
    const char *health = "none";    // ok | closed | error | stopped | device_changed
    double prepareMs = 0.0;         // the newest open while paused (or at Play)
    double resumeMs = 0.0;          // the resume() call of a suspended held sink
    double resumeLagMs = 0.0;       // first present -> content handed over
    double reopenMs = 0.0;          // the open when the held sink could not be used
    double outLatencyMs = 0.0;      // queued ahead of the content at the handover
    int syncFrame = -1;             // the presented frame the audio is synced to
    int seekFrame = -1;             // the frame the content starts in
    double avOffsetEstMs = 0.0;     // r1 formula: content minus video timeline at the handover
    double avOffsetAudibleMs = 0.0; // the same when the content is audible (minus the output latency)
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (adversary A1/A6 on 2a06342c): what the drift check may use of this sync
    bool handedOver = false;        // THIS sync opened the gate (never a failed, stale or dropped one)
    double handoverMs = 0.0;        // when it opened the gate (the presents' clock)
    double audibleFromMs = 0.0;     // when its content becomes audible: the handover plus what was queued ahead of it
    double contentEndMs = std::numeric_limits<double>::infinity();   // the end of the clip's audio on the video timeline
    // r3 (adversary pass 6 A1 on b881e24b): how late the kept gate open was after the clock read that positioned its content
    // (a worker descheduled before every open up to the attempt cap): the content plays that much behind the anchor's clock
    double contentLagMs = 0.0;
    // r9 (sol adversary pass 20 A1 on 66f8f2e6): the FirstReportSlot epoch the sync was posted in (its Play)
    std::uint64_t epoch = 0;
    // r11 fix iteration 1 (sol adversary pass 25 A4 on c85eced8): a stop won this sync's commit; it is no audio start, and the
    // Play's first real one replaces it in the FirstReportSlot
    bool stale = false;
};

/*! What the engine drives: AudioPlayback adapts QAudioSink and the gate, the tests a simulated sink. Every call is
 *  on the audio thread; open, close and resume may block. */
class SinkPort
{
public:
    virtual ~SinkPort() = default;
    virtual double nowMs() = 0;                    // the clock the presents are stamped with
    virtual bool open( double primeMs ) = 0;       // start pulling from the closed gate, \a primeMs of zeros first
    virtual void close() = 0;                      // stop and reset the sink; the gate closes
    virtual void suspend() = 0;
    virtual void resume() = 0;
    virtual void silence() = 0;                    // close the gate: the sink keeps running on silence
    virtual void handOver( double contentMs ) = 0; // open the gate at \a contentMs
    virtual double processedMs() = 0;              // what the sink took into its host buffer since the open
    virtual double servedMs() = 0;                 // what the gate served (zeros and content) since the open
    virtual const char *unhealthyReason() = 0;     // nullptr when healthy
    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (adversary A6 on 2a06342c): the length of the clip's audio (ms); the gate clamps
     *  a handover past it to the end, so nothing plays there. */
    virtual double contentEndMs() { return std::numeric_limits<double>::infinity(); }
    /*! r3 (adversary pass 7 A3 on 86546806): the content the gate served since its newest open (ms; 0 while closed). With
     *  the served and processed counts it times the content that actually plays, whenever the open happened. NaN: unknown
     *  (the engine then takes the clock reads around the open as the lag, which can only over-state it). */
    virtual double contentServedSinceOpenMs() { return std::numeric_limits<double>::quiet_NaN(); }
    /*! AUDIO-SYNC-ANTI-DOUBLING-1: unread audio currently queued in the sink's ring buffer (ms) when active with the gate
     *  already open (e.g. clamp(bufferSize() - bytesFree(), 0, bufferSize())); 0 when closed, inactive, or unavailable. */
    virtual double queuedRingMs() { return 0.0; }
    /*! AUDIO-SYNC-ANTI-DOUBLING-1: upper bound (ms) of the sink's ring buffer (+inf when unknown), bounding served - processed
     *  if processedUSecs() stalls on a broken audio driver. */
    virtual double maxRingMs() { return std::numeric_limits<double>::infinity(); }
};

/*! The held-sink state machine. Audio thread only. */
class StartEngine
{
public:
    explicit StartEngine( SinkPort &sink ) : m_sink( sink ) {}

    void setFps( double fps ) { m_fps = fps; }
    bool isOpen() const { return m_open; }
    bool isSuspended() const { return m_suspended; }
    bool isPlaying() const { return m_playing; }
    double hostBufferMs() const { return m_hostBufferMs; }
    int openCount() const { return m_openCount; }

    /*! At a settled paused frame and at Play: hold the sink open, running and silent. An open sink is kept (any
     *  frame); a suspended one is resumed. Returns true when it opened the sink. */
    bool prepare()
    {
        if( !m_open )
        {
            const double startMs = m_sink.nowMs();
            const bool opened = openNow();
            m_prepareMs = m_sink.nowMs() - startMs;
            return opened;
        }
        if( !m_playing && m_suspended )
        {
            m_sink.resume();
            m_suspended = false;
        }
        return false;
    }

    /*! kAudioHeldRunningMs after the newest prepare or stop with no Play: suspend the silent sink. */
    void holdExpired()
    {
        if( m_open && !m_playing && !m_suspended )
        {
            m_sink.suspend();
            m_suspended = true;
        }
    }

    /*! A public stop (pause, seek, resize): silence, but keep the sink running and held.
     *  r4 (adversary pass 9 A4 on 75194f5d): an open sink is silenced whether or not it plays (a gate an earlier attempt
     *  opened is closed by the stop that won the later commit). */
    void stop()
    {
        if( m_open ) m_sink.silence();
        m_playing = false;
    }

    /*! Clip change or shutdown: close the sink. */
    void reset()
    {
        if( m_open ) m_sink.close();
        m_open = false;
        m_suspended = false;
        m_playing = false;
    }

    /*! At a present: hand the content over so it is audible on the video timeline. */
    StartReport sync( int frame, double presentMs )
    {
        return sync( frame, presentMs, []() { return true; } );
    }

    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 (adversary A6 on 5a8f73b3): as sync(), but \a stillCurrent is asked once more right
     *  before the handover: a stop posted while the open or resume blocked wins, and the gate never opens for it (the
     *  sink stays held and silent; report.sink "stale"). */
    template <typename StillCurrent>
    StartReport sync( int frame, double presentMs, StillCurrent stillCurrent )
    {
        return syncCommit( frame, presentMs, [&stillCurrent]( auto &&handOver ) -> bool
        {
            if( !stillCurrent() ) return false;
            handOver();
            return true;
        } );
    }

    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (adversary A3 on 2a06342c): as sync(), but the gate opens inside \a commit:
     *  commit( handOver ) runs handOver() only while the sync is current, in ONE step with that check
     *  (AudioPlayback: SessionStamp::runIfCurrent, which a stop's invalidate waits for), and returns false for a stale
     *  sync (report.sink "stale"). Only a sync that handed its content over has report.handedOver (adversary A1).
     *  r3 (adversary pass 6 A4 on b881e24b): commit is called once per gate open and holds ONLY that open: every sink read,
     *  the clock and the retry decision run outside it, so a stop's invalidate() never waits for a device read. */
    template <typename Commit>
    StartReport syncCommit( int frame, double presentMs, Commit commit )
    {
        StartReport report;
        report.valid = true;
        report.syncFrame = frame;
        report.prepareMs = m_prepareMs;
        const char *unhealthy = m_open ? m_sink.unhealthyReason() : nullptr;
        report.health = !m_open ? "closed" : ( unhealthy ? unhealthy : "ok" );
        Mode mode = chooseMode( false, m_open, unhealthy == nullptr );
        report.mode = modeName( mode );
        if( mode == Mode::Prepared )
        {
            report.sink = "running";
            if( m_suspended )
            {
                const double resumeStartMs = m_sink.nowMs();
                m_sink.resume();
                m_suspended = false;
                report.resumeMs = m_sink.nowMs() - resumeStartMs;
                report.sink = "resumed";
                // r2 (adversary pass 4 A6 on 50f4cb3f): a resume can leave the device failed: asked again, and re-opened
                // rather than handing the content to a failed sink
                if( const char *afterResume = m_sink.unhealthyReason() )
                {
                    report.health = afterResume;
                    mode = Mode::Reopen;
                    report.mode = modeName( mode );
                }
            }
        }
        if( mode != Mode::Prepared )
        {
            if( m_open ) m_sink.close();
            m_open = false;
            m_suspended = false;
            m_playing = false;   // r2 (adversary A1 on 2a06342c): the closed sink plays nothing, whether the re-open works or not
            const double openStartMs = m_sink.nowMs();
            const bool opened = openNow();
            report.reopenMs = m_sink.nowMs() - openStartMs;
            report.sink = opened ? "opened" : "failed";
            if( !opened ) return report;
        }

        // adversary A4 on 2e678116 / A3 on 2a06342c: the session check and the gate open are one step (commit). Pass 4 A7
        // on 50f4cb3f: every sink read first and the clock last, right before the gate opens, so a worker descheduled on
        // the way never times (or positions) the content early. r3 (pass 6 A4 on b881e24b): those reads run OUTSIDE the
        // commit, which holds only the open (a stop's invalidate() waits for the commit, never for a device read); a stop
        // that lands during the reads is seen by the commit and wins.
        double handoverMs = 0.0;
        double latencyMs = 0.0;
        double contentMs = 0.0;
        double openedMs = 0.0;
        bool handedOver = false;
        for( int attempt = 1; ; ++attempt )
        {
            // r4 (adversary pass 9 A3 on 75194f5d): the served/processed snapshot and the clock that positions the content are
            // one bracketed read: a worker descheduled between them (the ring drains meanwhile) is read again, so the content is
            // placed against the queue that applies at that clock (up to kMaxHandoverAttempts; the last read is kept)
            double servedMs = 0.0;
            double processedMs = 0.0;
            double ringQueuedMs = 0.0;
            double ringCapMs = std::numeric_limits<double>::infinity();
            double tryHandoverMs = 0.0;
            for( int read = 1; ; ++read )
            {
                const double beforeReadsMs = m_sink.nowMs();
                servedMs = m_sink.servedMs();
                processedMs = m_sink.processedMs();
                ringQueuedMs = m_sink.queuedRingMs();
                ringCapMs = m_sink.maxRingMs();
                tryHandoverMs = m_sink.nowMs();
                if( tryHandoverMs - beforeReadsMs <= kHandoverSlackMs ) break;
                // fix iteration 1 (pass 10 A4 on 652ebb4e): at the cap a wide snapshot is positioned for the clock read right
                // before it, never paired with the later one: the gate then opens late against that clock, and the post-open
                // check below redoes it (or the lag probe measures what the kept open plays)
                if( read >= kMaxHandoverAttempts )
                {
                    tryHandoverMs = beforeReadsMs;
                    break;
                }
            }
            const double tryLatencyMs = outputLatencyMs( servedMs, processedMs, m_hostBufferMs, ringQueuedMs, ringCapMs );
            const double tryContentMs = handoverContentMs( frame, tryHandoverMs - presentMs, tryLatencyMs, m_fps );
            // a stale commit opens nothing; a gate an earlier attempt opened stays this sync's (the stop's silence follows it)
            if( !commit( [&]() { m_sink.handOver( tryContentMs ); } ) ) break;
            handedOver = true;
            latencyMs = tryLatencyMs;
            handoverMs = tryHandoverMs;
            contentMs = tryContentMs;
            // pass 5 A4 (09877b30): the clock is read before the gate opens, and a worker descheduled in between opens it
            // late. Read again after the open: a late open is redone from that time (what the late open already queued
            // counts as latency, so the redone content still lands on the timeline), up to kMaxHandoverAttempts.
            openedMs = m_sink.nowMs();
            if( openedMs - handoverMs <= kHandoverSlackMs || attempt >= kMaxHandoverAttempts ) break;
        }
        if( !handedOver )
        {
            report.sink = "stale";
            report.stale = true;   // r11 (pass 25 A4)
            return report;
        }
        m_playing = true;
        report.handedOver = true;
        report.handoverMs = openedMs;                    // pass 5 A4: when the gate is known to be open
        report.audibleFromMs = openedMs + latencyMs;     // A6: what was queued ahead of the content plays first
        report.contentEndMs = m_sink.contentEndMs();     // A6: the gate clamps a handover past it to the end
        // r3 (pass 6 A1 on b881e24b): the attempt cap keeps a late open, and its content then plays behind the timeline: the
        // report says by how much (signed: positive = the audio is late).
        report.contentLagMs = measuredContentLagMs( handoverMs + latencyMs, openedMs - handoverMs, contentMs, report.contentEndMs );

        report.resumeLagMs = openedMs - presentMs;   // the first present -> the gate known to be open
        report.outLatencyMs = latencyMs;
        report.seekFrame = m_fps > 0.0 ? static_cast<int>( std::floor( contentMs * m_fps / 1000.0 + 1e-9 ) ) : frame;
        // pass 7 A3: the audible offset is the measured lag (audio late is negative); the r1 quantity takes the handover as the
        // moment of sound, so it is ahead of that by the output latency
        report.avOffsetAudibleMs = -report.contentLagMs;
        report.avOffsetEstMs = report.avOffsetAudibleMs + latencyMs;

        return report;
    }

private:
    /*! r3 (adversary pass 7 A3 on 86546806): how late the kept content plays. The content opened at the gate was positioned to
     *  be audible at \a plannedAudibleMs; the newest content served since then (contentServedSinceOpenMs) is audible after what
     *  is queued ahead of it (served minus processed, plus the host buffer), so lag = now + that latency - ( planned + served
     *  since the open ), whenever the open happened (a pause before it is lag, a pause after it is not). The clock is read on
     *  both sides of the sink reads; a bracket wider than kHandoverSlackMs is read again (up to kMaxHandoverAttempts). Fix
     *  iteration 2 (pass 8 A1 on 2235d773): only a probe inside the slack is used (a wide one cannot say when its reads were
     *  taken: its midpoint invented lag); none: NaN, unknown, and the drift check stands down (Eligibility::audioLagMs).
     *  A sink that cannot report its served content gives \a clockLagMs, the clock reads around the open.
     *  r4 (adversary pass 9 A1 on 75194f5d): the content opened at \a openedContentMs; once the gate has served it up to
     *  \a contentEndMs the newest content served is the track's end, and the time since the backend drained it is no lag: never
     *  an invented lag that pulls an ended clock back inside the end bound. r5 (adversary pass 12 A2 on 0608c720): a ring that
     *  drained may still have its tail in the host buffer (audible): the probe gives \a clockLagMs (as a sink that cannot report
     *  its served content does), and the end bound (Eligibility::audioEndMs) stands the check down once the content ends.
     *  r7 (adversary pass 16 A4 on 80f4a523): that fallback is the clock reads around the open, which cannot tell a pause after
     *  an on-time open from a late open; only a bracket inside kHandoverSlackMs is used (clockBracketLagMs), a wider one is
     *  unknown (NaN, the drift check stands down), never the pause read as lag. */
    double measuredContentLagMs( double plannedAudibleMs, double clockLagMs, double openedContentMs, double contentEndMs )
    {
        for( int attempt = 1; attempt <= kMaxHandoverAttempts; ++attempt )
        {
            const double beforeMs = m_sink.nowMs();
            const double sinceOpenMs = m_sink.contentServedSinceOpenMs();
            if( !std::isfinite( sinceOpenMs ) ) return clockBracketLagMs( clockLagMs );
            const double servedMs = m_sink.servedMs();
            const double processedMs = m_sink.processedMs();
            const double ringQueuedMs = m_sink.queuedRingMs();
            const double ringCapMs = m_sink.maxRingMs();
            const double afterMs = m_sink.nowMs();
            if( !( afterMs - beforeMs <= kHandoverSlackMs ) ) continue;
            // fix iteration 1 (pass 10 A3 on 652ebb4e): drained = served to the end AND nothing served is still queued (a tail in
            // the ring still plays, and the newest content served then times it like any other)
            const double queuedMs = queuedBufferMs( servedMs, processedMs, ringQueuedMs, ringCapMs );
            if( contentExhausted( openedContentMs, sinceOpenMs, contentEndMs ) && !( queuedMs > 0.0 ) )
                return clockBracketLagMs( clockLagMs );
            const double midMs = 0.5 * ( beforeMs + afterMs );
            return midMs + outputLatencyMs( servedMs, processedMs, m_hostBufferMs, ringQueuedMs, ringCapMs ) - ( plannedAudibleMs + sinceOpenMs );
        }
        return std::numeric_limits<double>::quiet_NaN();
    }

    /*! r7 (adversary pass 16 A4 on 80f4a523): the lag the clock reads around the open give, used only when they bracket the open
     *  within kHandoverSlackMs (then the open was on time to within the slack); a wider bracket is unknown (NaN). */
    static double clockBracketLagMs( double clockLagMs )
    {
        if( !( clockLagMs <= kHandoverSlackMs ) ) return std::numeric_limits<double>::quiet_NaN();
        return clockLagMs > 0.0 ? clockLagMs : 0.0;
    }

    bool openNow()
    {
        ++m_openCount;
        if( !m_sink.open( kAudioPrimeMs ) )
        {
            m_sink.close();
            return false;
        }
        // the first fill took the host buffer from the zeros; nothing else has been consumed yet
        const double processed = m_sink.processedMs();
        m_hostBufferMs = processed < kAudioPrimeMs ? processed : kAudioPrimeMs;
        m_open = true;
        m_suspended = false;
        m_playing = false;
        return true;
    }

    SinkPort &m_sink;
    double m_fps = 0.0;
    bool m_open = false;
    bool m_suspended = false;
    bool m_playing = false;
    double m_prepareMs = 0.0;
    double m_hostBufferMs = 0.0;
    int m_openCount = 0;
};

/*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r12 (sol adversary pass 27 A1/A2 on 2ff21bc1): every bounded wait on this card polls a NON-timed
 *  \a tryLock against ONE steady \a deadline, read on \a now. A2: MinGW's libstdc++ timed mutex (its relative and absolute timed
 *  locks) converts the steady remainder through system_clock and winpthreads re-reads the wall clock, so a wall-clock step stretched a 100 ms
 *  (or 5 ms) wait to about a minute. A1: a relative wait (QMutex::tryLock(ms)) computed before a deschedule started late and then ran
 *  its whole span past the deadline. Here every try is non-blocking and the first one is immediate; after a failed try the steady
 *  clock is read, and once it has reached \a deadline no further try is made, so the wait ends at most one \a pause and one try after
 *  the deadline whatever the wall clock does. \a pause runs between tries (a yield in production: no timed sleep).
 *  r13 (sol r12 key B3 on 087255fa): no admission after the deadline. The steady clock is read BEFORE every try (the first one
 *  included): once it is past \a deadline no try is made, so a GUI resumed past the deadline (before its first try, or after a
 *  pause) takes nothing. A try that succeeds is followed by another read: a lock taken past the deadline (the thread descheduled
 *  between that check and the try) is let go at once through \a unlock, before the caller does any work under it, and false is
 *  returned. True therefore means the lock was held at a clock read at or before \a deadline. A failed try is followed by one
 *  \a pause and the next check, so the poll ends at most one pause (and one failed try) past the deadline. */
template <typename TryLock, typename Unlock, typename Now, typename Pause>
inline bool tryLockBy( std::chrono::steady_clock::time_point deadline, TryLock &&tryLock, Unlock &&unlock, Now &&now, Pause &&pause )
{
    for( ;; )
    {
        if( now() > deadline ) return false;   // r13 B3: no try once the deadline has passed
        if( tryLock() )
        {
            if( !( now() > deadline ) ) return true;
            unlock();   // r13 B3: taken late: let go before any work under it
            return false;
        }
        pause();
    }
}

/*! r13 (sol r12 key B1 on 087255fa): a bounded read under a lock: \a read runs only under a lock tryLockBy took inside \a deadline,
 *  and the steady clock is read again after it, the lock still held. True exactly when the read itself ended at or before the
 *  deadline; otherwise the caller discards what was read (an outcome read late is Pending, a report read late is invalid). The lock
 *  is released either way. */
template <typename TryLock, typename Unlock, typename Read, typename Now, typename Pause>
inline bool readBy( std::chrono::steady_clock::time_point deadline, TryLock &&tryLock, Unlock &&unlock, Read &&read, Now &&now,
                    Pause &&pause )
{
    if( !tryLockBy( deadline, tryLock, unlock, now, pause ) ) return false;
    read();
    const bool timely = !( now() > deadline );
    unlock();
    return timely;
}

inline std::chrono::steady_clock::time_point steadyNow() { return std::chrono::steady_clock::now(); }
inline void yieldPause() { std::this_thread::yield(); }

/*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r11 (sol adversary pass 24 A5 on 246b9232): a sync from its first commit (the gate open, inside
 *  SessionStamp::runIfCurrent) until its outcome is final (SyncOutcomeLog::finish, after every late-open retry). The audio thread
 *  enters it inside the commit (once per sync, whatever the retries) and leaves it after the outcome; the smoke end's barrier waits
 *  for it (bounded), so a barrier that passes never reads a ticket whose gate already opened as Pending. enter() and leave() run on
 *  the audio thread only; wait() on any other thread. */
class SyncFinishGate
{
public:
    void enter()
    {
        if( m_held ) return;
        m_mutex.lock();
        m_held = true;
    }
    void leave()
    {
        if( !m_held ) return;
        m_held = false;
        m_mutex.unlock();
    }
    /*! Waits at most \a ms (steady, r12 tryLockBy); false when a committed sync was still unfinished then. */
    bool wait( int ms )
    {
        if( !tryLockBy( steadyNow() + std::chrono::milliseconds( ms ), [this]() { return m_mutex.try_lock(); },
                        [this]() { m_mutex.unlock(); }, steadyNow, yieldPause ) )
            return false;
        m_mutex.unlock();
        return true;
    }
    /*! r11 fix iteration 1 (sol pass 25 A2): any thread but the audio one. Holds the gate until \a deadline at most (false: a
     *  committed sync was still unfinished then); while held, a sync that commits blocks in enter() before its gate opens.
     *  r12 (sol pass 27 A2): polled against \a deadline on the steady \a now (tryLockBy), never a timed lock. r13 (sol r12 key B3):
     *  no hold is taken once \a deadline is reached, and a hold taken past it is let go at once, so an expired snapshot never
     *  delays a commit. */
    template <typename Now>
    bool holdBy( std::chrono::steady_clock::time_point deadline, Now &&now )
    {
        return tryLockBy( deadline, [this]() { return m_mutex.try_lock(); }, [this]() { m_mutex.unlock(); }, now, yieldPause );
    }
    void release() { m_mutex.unlock(); }

private:
    std::mutex m_mutex;    // r12 (sol pass 27 A2): no timed mutex; every wait on it is a tryLockBy poll
    bool m_held = false;   // audio thread only
};

/*! r11 fix iteration 1 (sol adversary pass 25 A1/A2 on c85eced8): the smoke end's view of the awaited resyncs. ONE \a deadline
 *  covers holding the finish gate (no committed sync unfinished, and none can open its gate meanwhile) and taking the report lock
 *  (\a tryLockReportUntil); \a read then reads the outcomes, all final for every ticket that opened its gate before. False (nothing
 *  read) when the deadline ran out first: the caller leaves the tickets unsettled. */
/*! r11 fix iteration 2 (sol adversary pass 26 A1 on 3bda267b): a relative report wait (QMutex::tryLock(ms)) can start late (the
 *  GUI descheduled after computing its remainder) and so end past the deadline: \a now is read after the lock, and a lock past the deadline reads
 *  nothing (released, false). */
/*! r12 (sol adversary pass 27 A1/A2 on 2ff21bc1): the gate is held by a steady poll on \a now (tryLockBy; \a tryLockReportUntil
 *  must poll the same way), and \a now is read again AFTER \a read while both locks are still held: a read the GUI was descheduled
 *  inside, past the deadline, is not timely (false: the caller leaves its tickets unsettled and ignores what was read). While both
 *  locks are held no commit opens a gate and no outcome is noted, so what \a read saw is the live state at that last sample. */
template <typename TryLockReportUntil, typename UnlockReport, typename Read, typename Now>
inline bool finalOutcomeSnapshot( SyncFinishGate &gate, std::chrono::steady_clock::time_point deadline,
                                  TryLockReportUntil &&tryLockReportUntil, UnlockReport &&unlockReport, Read &&read, Now &&now )
{
    if( !gate.holdBy( deadline, now ) ) return false;
    bool passed = tryLockReportUntil( deadline );
    if( passed )
    {
        passed = !( now() > deadline );
        if( passed )
        {
            read();
            passed = !( now() > deadline );   // r12 (pass 27 A1): the read itself ended inside the deadline
        }
        unlockReport();
    }
    gate.release();
    return passed;
}

/*! A play-session stamp: a sync posted before a stop (pause, seek, resize) is dropped when it reaches the audio
 *  thread, so a pause before the first present cannot blip the audio on. */
class SessionStamp
{
public:
    std::uint64_t current() const { return m_generation.load(); }
    /*! r13 (adversary pass r13 A1 on 662f165c): the generation itself, for the PCM gate's fence (PlaybackAudioGate::setFence): an
     *  open made under a generation a stop has since replaced serves nothing, whenever the open landed. */
    const std::atomic<std::uint64_t> *generationSource() const { return &m_generation; }
    /*! r4 fix iteration 1 (adversary pass 10 A5 on 652ebb4e): the stop is published first (every runIfCurrent that checks after
     *  this sees it), then a handover already past its check is waited for at most kInvalidateWaitMs: Pause on the GUI thread
     *  never blocks on a descheduled audio worker. A handover that outlasts the wait finishes on the audio thread, where the
     *  stop's queued silence follows it. */
    static constexpr int kInvalidateWaitMs = 5;
    /*! r12 (sol pass 27 A2 sibling): the 5 ms wait is a steady tryLockBy poll, never a timed lock (a wall-clock step stretched it). */
    void invalidate()
    {
        ++m_generation;
        if( tryLockBy( steadyNow() + std::chrono::milliseconds( kInvalidateWaitMs ), [this]() { return m_mutex.try_lock(); },
                       [this]() { m_mutex.unlock(); }, steadyNow, yieldPause ) )
            m_mutex.unlock();
    }
    bool isCurrent( std::uint64_t stamp ) const { return stamp == m_generation.load(); }
    /*! r3 (adversary pass 7 A5 on 86546806): returns once no runIfCurrent() is in progress (a commit holds only the gate open
     *  and its ticket note), so an outcome read after it sees every handover that had already opened its gate. Not a stop. */
    /*! r4 fix iteration 2 (adversary pass 11 A1 on 489c5da4): waits at most kBarrierWaitMs (the GUI never blocks on a descheduled
     *  audio worker); false when a commit was still in progress then (its ticket then reads pending: reported unsettled). */
    static constexpr int kBarrierWaitMs = 100;
    bool barrier()
    {
        if( !tryLockBy( steadyNow() + std::chrono::milliseconds( kBarrierWaitMs ), [this]() { return m_mutex.try_lock(); },
                        [this]() { m_mutex.unlock(); }, steadyNow, yieldPause ) )
            return false;   // r12 (sol pass 27 A2 sibling): a steady poll, never a timed lock
        m_mutex.unlock();
        return true;
    }
    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (adversary A3 on 2a06342c): runs \a work (the gate open) only while \a stamp is
     *  current, as ONE step with the check: a stop's invalidate() is published before it waits, so no sync checked after it
     *  can open the gate; it waits (boundedly, r4 fix iteration 1) for a \a work already past its check, and the stop's
     *  queued silence follows that handover on the audio thread. \a work must not call invalidate(). */
    template <typename Work>
    bool runIfCurrent( std::uint64_t stamp, Work &&work )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        if( stamp != m_generation.load() ) return false;
        work();
        return true;
    }

private:
    std::atomic<std::uint64_t> m_generation { 0 };
    std::mutex m_mutex;   // runIfCurrent() and barrier(); invalidate() waits on it boundedly (r4 fix iteration 1; r12: a steady poll)
};

/*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (adversary A2 on 2a06342c): the outcome of each posted sync ticket, so an A/V resync is
 *  booked by its OWN ticket (a later seek ticket landing never books a failed one). The audio thread notes every ticket it
 *  processes, in order; the newest kCapacity are kept. A ticket the log no longer holds reads NotLanded: never booked.
 *  Not thread-safe: AudioPlayback guards it. */
class SyncOutcomeLog
{
public:
    enum class Outcome { Pending, Landed, NotLanded };
    static constexpr std::uint64_t kCapacity = 16;
    void note( std::uint64_t ticket, bool landed ) { noteAs( ticket, landed, true ); }
    /*! r10 design machine (b) (sol pass 22 A2 on 5ae42410): a commit opened the gate for \a ticket, and a late-open retry of the
     *  same sync may still open it again: a watched ticket reads Pending until finish() (the end of its sync), so the GUI books
     *  its landing after the retained open, never the first one. */
    void noteCommit( std::uint64_t ticket ) { noteAs( ticket, true, false ); }
    /*! r10: the worker's end of a sync that handed its content over: every retry is done. */
    void finish( std::uint64_t ticket )
    {
        for( Watched &w : m_watched )
            if( w.ticket == ticket ) w.final = true;
    }

private:
    void noteAs( std::uint64_t ticket, bool landed, bool final )
    {
        if( ticket == 0 ) return;
        Slot &slot = m_slots[ticket % kCapacity];
        slot.ticket = ticket;
        slot.landed = landed;
        if( ticket > m_newest ) m_newest = ticket;
        for( Watched &w : m_watched )
            if( w.ticket == ticket )
            {
                w.outcome = landed ? Outcome::Landed : Outcome::NotLanded;
                w.final = final;
            }
        // r7 (pass 16 A2): a release that came before this ticket's watch has nothing left to cancel once the ticket is noted
        for( std::size_t i = m_releasedUnnoted.size(); i > 0; --i )
            if( m_releasedUnnoted[i - 1] <= ticket )
                m_releasedUnnoted.erase( m_releasedUnnoted.begin() + static_cast<std::ptrdiff_t>( i - 1 ) );
    }

public:
    Outcome outcome( std::uint64_t ticket ) const
    {
        if( ticket == 0 ) return Outcome::NotLanded;
        for( const Watched &w : m_watched )
            if( w.ticket == ticket )   // r10 (b-I1): a landed ticket whose sync may still retry is in flight
                return w.outcome == Outcome::Landed && !w.final ? Outcome::Pending : w.outcome;
        if( ticket > m_newest ) return Outcome::Pending;
        const Slot &slot = m_slots[ticket % kCapacity];
        return slot.ticket == ticket && slot.landed ? Outcome::Landed : Outcome::NotLanded;
    }
    /*! r2 (adversary pass 5 A3 on 09877b30): an awaited ticket keeps its outcome until release(), however many later tickets
     *  pass through the ring (a re-open blocking while many seeks queue behind it). Watch it right after posting it: the
     *  ring still holds it then, since only the poster's later tickets can push it out. */
    /*! r7 (adversary pass 16 A2 on 80f4a523): the AUDIO WORKER watches a resync's ticket, under the lock it notes the ticket
     *  with (the GUI never takes the report lock to watch); a ticket the GUI released before the worker reached it is not
     *  watched (release() left a marker for it). */
    /*! r9 (sol adversary pass 20 A2 on 66f8f2e6): the worker watches a ticket before its FIRST note; a ticket already noted (a
     *  late-open retry commits again after the GUI may have released it) is never watched again, so no watch outlives its
     *  release and retries never grow the list. Tickets are noted in order, so every ticket up to m_newest is noted. */
    void watch( std::uint64_t ticket )
    {
        if( ticket == 0 || ticket <= m_newest ) return;
        for( std::size_t i = 0; i < m_releasedUnnoted.size(); ++i )
        {
            if( m_releasedUnnoted[i] != ticket ) continue;
            m_releasedUnnoted.erase( m_releasedUnnoted.begin() + static_cast<std::ptrdiff_t>( i ) );
            return;
        }
        for( const Watched &w : m_watched )
            if( w.ticket == ticket ) return;
        // r3 fix iteration 2 (advisory pass 6 A7 / 7 A8 / 8 A6): never evicted; the caller releases every ticket it watches
        Watched w;
        w.ticket = ticket;
        w.outcome = Outcome::Pending;   // not noted yet (r9 pass 20 A2: a noted ticket returned above)
        m_watched.push_back( w );
    }
    void release( std::uint64_t ticket )
    {
        for( std::size_t i = 0; i < m_watched.size(); ++i )
        {
            if( m_watched[i].ticket != ticket ) continue;
            m_watched.erase( m_watched.begin() + static_cast<std::ptrdiff_t>( i ) );
            return;
        }
        // r7 (pass 16 A2): not noted yet, so not watched yet: the worker's watch of it is cancelled (cleared at its note)
        if( ticket > m_newest ) m_releasedUnnoted.push_back( ticket );
    }

private:
    struct Slot
    {
        std::uint64_t ticket = 0;
        bool landed = false;
    };
    struct Watched
    {
        std::uint64_t ticket = 0;
        Outcome outcome = Outcome::Pending;
        bool final = false;   // r10 (b-I1): set by note() (a sync that never handed over) or finish()
    };
    Slot m_slots[kCapacity];
    std::uint64_t m_newest = 0;
    std::vector<Watched> m_watched;
    std::vector<std::uint64_t> m_releasedUnnoted;   // r7 (pass 16 A2): released before the worker watched and noted them
};

/*! r7 (adversary pass 16 A2 on 80f4a523): the GUI's releases of watched tickets never wait on the report lock the audio worker
 *  holds (a worker descheduled inside it stalled the GUI). A release whose bounded try fails is kept here (GUI thread only) and
 *  applied, in order, by the next release that takes the lock; a late release only keeps an outcome longer. */
class DeferredReleases
{
public:
    /*! \a tryLock takes the lock that guards \a log within its bound (true: taken); \a unlock releases it. True when every
     *  release kept so far, this one included, was applied. */
    template <typename TryLock, typename Unlock>
    bool release( SyncOutcomeLog &log, std::uint64_t ticket, TryLock &&tryLock, Unlock &&unlock )
    {
        m_pending.push_back( ticket );
        if( !tryLock() ) return false;
        for( const std::uint64_t t : m_pending ) log.release( t );
        unlock();
        m_pending.clear();
        return true;
    }
    std::size_t pending() const { return m_pending.size(); }

private:
    std::vector<std::uint64_t> m_pending;
};

/*! r7 (adversary pass 16 A2 siblings): the Play's start report (its FIRST audio start; later re-syncs keep it). store() and
 *  read() run under the report lock; requestClear() takes no lock at all (the GUI's Play), and the next store or read applies
 *  it first, so the new Play's first start is the one kept.
 *  r9 (sol adversary pass 20 A1 on 66f8f2e6): a clear starts a new epoch, and each report carries the epoch() its sync was
 *  posted in (Report::epoch). A store from an earlier epoch (a worker descheduled inside the lock across a Pause and the next
 *  Play) is dropped; a clear that lands after a store's check is applied by the next store or read, so an earlier Play's
 *  report never outlives the new Play's clear. */
template <typename Report>
class FirstReportSlot
{
public:
    std::uint64_t epoch() const { return m_epoch.load(); }
    void requestClear() { m_epoch.fetch_add( 1 ); }
    void store( const Report &report )
    {
        applyClear();
        if( report.epoch != m_appliedEpoch ) return;   // an earlier Play's late store
        // r11 fix iteration 1 (sol pass 25 A4): a stale report (a stop won its commit) is no audio start: the next one replaces it.
        // r15: a non-handed-over failure (e.g. failed frame-0 open) also yields to a later real landed start in the same Play.
        const bool existingReal = m_report.valid && !reportIsStale( m_report, 0 ) && reportHandedOver( m_report, 0 );
        const bool incomingReal = report.valid && !reportIsStale( report, 0 ) && reportHandedOver( report, 0 );
        if( !m_report.valid
            || ( !existingReal && ( incomingReal || ( reportIsStale( m_report, 0 ) && !reportIsStale( report, 0 ) ) ) ) )
            m_report = report;
    }
    Report read()
    {
        applyClear();
        return m_report;
    }

private:
    // r11 (pass 25 A4): a report type with a `stale` member says it; one without (the tests' plain reports) is never stale
    template <typename R>
    static auto reportIsStale( const R &r, int ) -> decltype( static_cast<bool>( r.stale ) ) { return r.stale; }
    template <typename R>
    static bool reportIsStale( const R &, long ) { return false; }
    // r15: a report type with a `handedOver` member says whether it actually opened the gate; plain test reports default true
    template <typename R>
    static auto reportHandedOver( const R &r, int ) -> decltype( static_cast<bool>( r.handedOver ) ) { return r.handedOver; }
    template <typename R>
    static bool reportHandedOver( const R &, long ) { return true; }

    void applyClear()
    {
        const std::uint64_t now = m_epoch.load();
        if( now == m_appliedEpoch ) return;
        m_report = Report();
        m_appliedEpoch = now;
    }
    std::atomic<std::uint64_t> m_epoch { 0 };
    std::uint64_t m_appliedEpoch = 0;   // under the report lock
    Report m_report;
};

/*! MERGE-MASTER r6 (AUDIO-A1 residual, Dot 6544364013): the first present's consumer drops a requested sync that repeats
 *  the last APPLIED one (the same frame within kDuplicateSyncWindowMs: two requests for one start). That memo
 *  (lastAppliedFrame, lastAppliedSec) stands only while the audio still runs from that sync, so a stop outside the
 *  consumer forgets it (frame -1, time 0) and the next request is applied. A conform change that leaves conform active
 *  stops the audio mid-play; un-conforming within the window re-arms the start at the same frame, and the consumer has
 *  already cleared the pending flag, so a swallowed re-arm left the audio silent to the end of a non-looping play. */
inline constexpr double kDuplicateSyncWindowMs = 100.0;

inline bool isDuplicateSync( int lastAppliedFrame, double lastAppliedSec, int syncFrame, double nowSec )
{
    return lastAppliedFrame == syncFrame
        && lastAppliedSec > 0.0
        && ( nowSec - lastAppliedSec ) * 1000.0 < kDuplicateSyncWindowMs;
}

} // namespace playback_audio_start

#endif // PLAYBACKAUDIOSTARTPOLICY_H
