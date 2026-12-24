/*!
 * \file PlaybackDecodeRenderOverlap.h
 * \brief Pure arithmetic for PLAYBACK-DECODE-RENDER-OVERLAP-1, kept GUI-free so it
 *        can be unit-tested with an injected clock.
 *
 * On the CUDA texture route (Phase 3 DecodeReconProcess) one frame costs decode +
 * CPU dual-ISO in the decode/recon workers (~30 ms on Bachelor), then render work
 * on the render thread (~11 ms with Look Assist), then the GUI hop (~6 ms). The GUI
 * only requested frame N+1 after N was rendered, so the stages ran in series with
 * one frame in flight (~47 ms, ~21 fps). The playback lookahead (queue
 * N+1..N+depth as speculative requests) already existed behind an env knob, but
 * after each present the GUI asked RenderFrameThread::isIdle(), which counts that
 * speculative work as busy, so the timer could not advance while it ran.
 *
 * This header holds the three pieces that fix and prove it:
 *  - effectiveLookaheadFrames(): the lookahead is on by default (depth 2) on the
 *    CUDA texture route only; MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES=0 is the kill
 *    switch, any explicit value wins, and every other route keeps depth 0.
 *  - WorkItem / blocksPlaybackAdvance(): speculative lookahead work for a frame
 *    other than the current playback target never holds the timer back; the
 *    target's own work (lookahead or not) and every non-lookahead request still do.
 *  - OverlapMeter: the engagement counter. It splits wall time into upstream busy
 *    (decode or recon worker), render busy, and both at once, and counts how many
 *    upstream starts began while a downstream frame was still rendering or awaiting
 *    its present. Frames counted are not proof of overlap; this is.
 *    CPU-AMAZE-FULL-RES-OVERLAP-1 adds a window from Play to Stop (openPlayWindow(),
 *    playWindow()) and, for that window, the playback prep thread's build time and how
 *    much of it was beside a decode or recon and beside a render. The window is worked
 *    out by stamp when its row is printed. The prep numbers come from
 *    recorded spans (SpanLog), not from the running totals: the prep thread never takes
 *    the meter's lock, and the order in which events arrive cannot change them. The
 *    decode, recon and render spans they use leave out the wait for RenderFrameThread's
 *    lock (StageWorkSpan) but not a wait inside the engine, so a shared time is the most
 *    the overlap can be.
 */

#ifndef PLAYBACKDECODERENDEROVERLAP_H
#define PLAYBACKDECODERENDEROVERLAP_H

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

namespace playback_overlap
{

/*! The default lookahead depth on the CUDA texture route. Two frames ahead keeps
 *  the recon worker (the slowest stage) fed through one late tick. */
inline constexpr int kDefaultTextureRouteLookaheadFrames = 2;
/*! RenderFrameThread's queuePlaybackLookaheadRequests() bound (qBound( 0, env, 3 )). */
inline constexpr int kMaxLookaheadFrames = 3;

/*! \a envFrames is the parsed MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES (or its
 *  legacy alias), or -1 when neither is set. */
inline int effectiveLookaheadFrames( int envFrames, bool textureRouteAdmitted )
{
    if( envFrames >= 0 )
    {
        return envFrames > kMaxLookaheadFrames ? kMaxLookaheadFrames : envFrames;
    }
    return textureRouteAdmitted ? kDefaultTextureRouteLookaheadFrames : 0;
}

/*! One unit of render-thread work as the playback advance sees it: a queued
 *  request, the frame being rendered, or a slot with Phase 3 work in flight. */
struct WorkItem
{
    bool playbackLookahead = false;
    uint64_t generation = 0;
    int64_t frameNumber = -1;
};

/*! True when \a item must hold the playback timer back. Only speculative
 *  lookahead work of the active generation for a frame that is not the current
 *  target is free to run behind the timer: the timer still waits for the frame it
 *  asked for, and for anything that is not speculative. */
inline bool blocksPlaybackAdvance( const WorkItem &item,
                                   int64_t activeTarget,
                                   uint64_t activeGeneration )
{
    if( !item.playbackLookahead ) return true;
    if( item.generation != activeGeneration ) return true;
    if( activeTarget < 0 ) return true;
    return item.frameNumber == activeTarget;
}

/*! RenderFrameThread's two upstream workers. */
enum class UpstreamStage
{
    Decode,
    Recon
};

/*! The exclusive recon start, opt-in (MLVAPP_PLAYBACK_OVERLAP_RECON_EXCLUSIVE=1): a recon may start
 *  only when the render thread has nothing to render, so the recon worker's CPU dual-ISO and the
 *  render thread's S/H never run as two OpenMP teams at once. Decode, the GUI hop and the present
 *  still overlap, and the period becomes recon + render. It is not the default: on Bachelor the
 *  contention first blamed on dual-ISO vs S/H was mostly a duplicate raw decode (fixed in
 *  video_mlv.c), and recon + render in series (30.2 + 12.9 ms) is longer than a 23.976 fps frame. */
inline bool reconMayStart( bool exclusive, bool renderInFlight, bool renderWorkPending )
{
    return !exclusive || ( !renderInFlight && !renderWorkPending );
}

struct OverlapSnapshot
{
    uint64_t upstreamStarts = 0;           //!< decode + recon worker starts
    uint64_t upstreamStartsOverlapped = 0; //!< ...that began while an earlier frame rendered or awaited present
    uint64_t renderStarts = 0;
    uint64_t renderStartsWithUpstreamInFlight = 0; //!< renders that began with another frame's decode/recon in flight
    double upstreamBusyMs = 0.0;           //!< wall time with at least one decode or recon worker busy
    double decodeBusyMs = 0.0;             //!< wall time with the decode worker busy
    double reconBusyMs = 0.0;              //!< wall time with the recon worker busy
    uint64_t reconStartsHeldForRender = 0; //!< recon starts the exclusive gate delayed behind a render
    double renderBusyMs = 0.0;             //!< wall time with the render thread busy
    double overlapMs = 0.0;                //!< wall time with both busy at once
    double windowMs = 0.0;                 //!< wall time since reset
    bool prepMeasured = false;             //!< false: none of the prep fields below is available (never read them as 0)
    double prepBusyMs = 0.0;               //!< wall time with the playback prep thread building a frame
    /* Inside a stage's calls the engine may wait for one of its locks or for another thread's decode, and nothing tells
     * the meter. So time shared with a stage is the most the overlap can be; it is the overlap only when it is none. */
    double prepUpstreamOverlapMaxMs = 0.0; //!< ...while a decode or recon worker was in a stage's calls
    double prepRenderOverlapMaxMs = 0.0;   //!< ...while the render thread was
    bool prepUpstreamOverlapExact = false; //!< the line above is the overlap itself
    bool prepRenderOverlapExact = false;

    /*! Share of render-busy time that some decode/recon ran under: 0 = strictly serial. */
    double overlapFractionOfRender() const
    {
        return renderBusyMs > 0.0 ? overlapMs / renderBusyMs : 0.0;
    }
    /*! Share of upstream starts that ran ahead of an unfinished downstream frame. */
    double upstreamEngagement() const
    {
        return upstreamStarts > 0
            ? static_cast<double>( upstreamStartsOverlapped ) / static_cast<double>( upstreamStarts )
            : 0.0;
    }
};

/*! HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 K1: the recon worker's activity at one instant. */
struct ReconActivity
{
    unsigned long long starts = 0;   //!< recon starts since construction (monotonic)
    int active = 0;                  //!< recons running now
};

/*! True when a recon ran at any point between two samples \a before and \a after: one was running at either
 *  end, or one started in between (and may have finished before \a after). */
inline bool reconRanBetween( const ReconActivity &before, const ReconActivity &after )
{
    return before.active > 0 || after.active > 0 || after.starts != before.starts;
}

/*! The packed recon activity word: active recons in the low 16 bits, starts above them (2^48 starts before wrap). One
 *  begin adds kReconActivityBeginDelta (a start AND an active recon at once); one end subtracts 1. */
inline constexpr int kReconActivityActiveBits = 16;
inline constexpr uint64_t kReconActivityActiveMask = ( uint64_t( 1 ) << kReconActivityActiveBits ) - 1;
inline constexpr uint64_t kReconActivityBeginDelta = ( uint64_t( 1 ) << kReconActivityActiveBits ) + 1;

inline uint64_t packReconActivity( unsigned long long starts, int active )
{
    return ( static_cast<uint64_t>( starts ) << kReconActivityActiveBits )
         | ( static_cast<uint64_t>( active < 0 ? 0 : active ) & kReconActivityActiveMask );
}

inline ReconActivity unpackReconActivity( uint64_t word )
{
    ReconActivity a;
    a.starts = static_cast<unsigned long long>( word >> kReconActivityActiveBits );
    a.active = static_cast<int>( word & kReconActivityActiveMask );
    return a;
}

/*! One stretch of wall time, milliseconds. */
struct BusySpan
{
    double beginMs = 0.0;
    double endMs = 0.0;
};

/*! Pure: the wall time shared by two lists of spans inside \a window. Each list is in time order and its own
 *  spans do not overlap one another. A list is anything with size() and operator[] giving a BusySpan. */
template <typename ListA, typename ListB>
double sharedBusyMs( const ListA &a, const ListB &b, const BusySpan &window )
{
    double sum = 0.0;
    size_t i = 0;
    size_t j = 0;
    while( i < a.size() && j < b.size() )
    {
        const BusySpan sa = a[i];
        const BusySpan sb = b[j];
        double from = window.beginMs;
        if( sa.beginMs > from ) from = sa.beginMs;
        if( sb.beginMs > from ) from = sb.beginMs;
        double to = window.endMs;
        if( sa.endMs < to ) to = sa.endMs;
        if( sb.endMs < to ) to = sb.endMs;
        if( to > from ) sum += to - from;
        if( sa.endMs < sb.endMs ) ++i; else ++j;
    }
    return sum;
}

/*! Pure: the same for three lists: the wall time when all three are busy. */
template <typename ListA, typename ListB, typename ListC>
double sharedBusyMs( const ListA &a, const ListB &b, const ListC &c, const BusySpan &window )
{
    double sum = 0.0;
    size_t i = 0;
    size_t j = 0;
    size_t k = 0;
    while( i < a.size() && j < b.size() && k < c.size() )
    {
        const BusySpan spans[] = { a[i], b[j], c[k] };
        BusySpan shared = window;
        for( const BusySpan &s : spans )
        {
            if( s.beginMs > shared.beginMs ) shared.beginMs = s.beginMs;
            if( s.endMs < shared.endMs ) shared.endMs = s.endMs;
        }
        if( shared.endMs > shared.beginMs ) sum += shared.endMs - shared.beginMs;
        if( spans[0].endMs <= spans[1].endMs && spans[0].endMs <= spans[2].endMs ) ++i;
        else if( spans[1].endMs <= spans[2].endMs ) ++j;
        else ++k;
    }
    return sum;
}

/*! CPU-AMAZE-FULL-RES-OVERLAP-1: the begin and end stamps of one activity, the newest of them kept in a ring made by
 *  the constructor. One writer at a time, and it never waits or allocates. Any thread may read without a lock; a
 *  reader that the writer has lapped is told so and must drop what it read.
 *  Every atomic here is sequentially consistent on purpose: the lap check below is argued in that one order. */
class SpanLog
{
public:
    explicit SpanLog( size_t capacity )
        : m_capacity( capacity < 2 ? 2 : capacity ), m_slots( new Slot[m_capacity] )
    {
    }

    /*! A begin while a span is open, or an end while none is, changes nothing. */
    void begin( double ms )
    {
        const uint64_t step = m_step.load();
        if( step & 1 ) return;
        const uint64_t index = step >> 1;
        Slot &slot = m_slots[index % m_capacity];
        if( index > 0 ) slot.previousEndMs.store( m_slots[( index - 1 ) % m_capacity].endMs.load() );
        slot.beginMs.store( ms );
        m_step.store( step + 1 );
    }

    void end( double ms )
    {
        const uint64_t step = m_step.load();
        if( !( step & 1 ) ) return;
        m_slots[( step >> 1 ) % m_capacity].endMs.store( ms );
        m_step.store( step + 1 );
    }

    /*! The recorded spans that reach into a window: a list for sharedBusyMs(). */
    class View
    {
    public:
        size_t size() const { return static_cast<size_t>( m_recorded - m_first ); }
        BusySpan operator[]( size_t i ) const { return m_log->spanAt( m_first + i, m_openIndex, m_openEndMs ); }

    private:
        friend class SpanLog;
        const SpanLog *m_log = nullptr;
        uint64_t m_first = 0;        // the first span that ends inside the window
        uint64_t m_oldestRead = 0;   // the oldest slot looked at to find it
        uint64_t m_recorded = 0;     // one past the newest span
        uint64_t m_openIndex = 0;    // the span still running, or m_recorded when none is
        double m_openEndMs = 0.0;
    };

    /*! Every span that ends after \a window.beginMs; one still running is taken to run to window.endMs. False when the
     *  ring no longer holds them all. */
    bool viewOf( const BusySpan &window, View *view ) const
    {
        const uint64_t step = m_step.load();
        View v;
        v.m_log = this;
        v.m_recorded = ( step + 1 ) >> 1;
        v.m_openIndex = step >> 1;
        v.m_openEndMs = window.endMs;
        v.m_first = v.m_recorded;
        v.m_oldestRead = v.m_recorded;
        if( v.m_recorded > 0 )
        {
            // From the newest span back. Each slot also tells when the span before it ended, so the search stops at the
            // window's edge without reading an older span: one that a full ring may have dropped, and nobody needs.
            v.m_oldestRead = v.m_recorded - 1;
            double endMs = spanAt( v.m_oldestRead, v.m_openIndex, v.m_openEndMs ).endMs;
            while( v.m_first > 0 && endMs > window.beginMs )
            {
                const uint64_t index = v.m_first - 1;
                if( lapped( index, v.m_recorded ) ) return false;
                v.m_first = index;
                v.m_oldestRead = index;
                endMs = m_slots[index % m_capacity].previousEndMs.load();
            }
        }
        *view = v;
        return true;
    }

    /*! Call after the last read of \a view: false when the writer may have overwritten part of it meanwhile. */
    bool stillHolds( const View &view ) const
    {
        return !lapped( view.m_oldestRead, ( m_step.load() + 1 ) >> 1 );
    }

private:
    struct Slot
    {
        std::atomic<double> previousEndMs{ 0.0 };   // of the span before this one; unused in the very first
        std::atomic<double> beginMs{ 0.0 };
        std::atomic<double> endMs{ 0.0 };
    };

    /* The writer may be storing span `next` now, over span next - capacity; the step count tells of it only afterwards.
     * So a ring of N slots answers for its newest N - 1 spans. */
    bool lapped( uint64_t index, uint64_t next ) const { return next - index >= m_capacity; }

    BusySpan spanAt( uint64_t index, uint64_t openIndex, double openEndMs ) const
    {
        const Slot &slot = m_slots[index % m_capacity];
        BusySpan span;
        span.beginMs = slot.beginMs.load();
        span.endMs = index == openIndex ? openEndMs : slot.endMs.load();
        return span;
    }

    const size_t m_capacity;
    const std::unique_ptr<Slot[]> m_slots;
    std::atomic<uint64_t> m_step{ 0 };   // spans closed * 2, plus 1 while one is open
};

/*! Spans kept per activity (768 KiB each). At one build a frame and 23.976 fps that is 22 minutes of play; a longer
 *  window reports its prep fields as not available. */
inline constexpr size_t kOverlapSpanCapacity = 32768;

/*! The pipeline stages whose own work is recorded for the prep overlaps. */
enum class WorkStage
{
    Decode,
    Recon,
    Render
};

/*! One stage call that feeds the totals, as it was made. */
struct StageCall
{
    double ms = 0.0;
    WorkStage stage = WorkStage::Decode;
    bool begin = false;
    bool flag = false;            //!< downstreamFrameInFlight or upstreamWorkInFlight of a begin
    bool heldForRender = false;   //!< a recon begin that noteReconHeldForRender() came before
};

/*! How many stage calls may land after a play window's own stamps are read and before the meter hears of them, the start
 *  stamp in openPlayWindow() and the end stamp in playWindow(). A frame makes at most six, and after either stamp the GUI
 *  asks for no more than the lookahead before it gets here. */
inline constexpr size_t kLateStageCalls = 256;

/*! Thread-safe: the decode worker, the recon worker and the render thread each
 *  report their own spans. Times are milliseconds on one monotonic clock.
 *  CPU-AMAZE-FULL-RES-OVERLAP-1: two sets of totals hear every call. One runs from reset() to snapshot(). The other covers
 *  the window from Play to Stop and goes by the calls' own stamps: a call that lands late, on either side of either stamp,
 *  is still counted where its stamp puts it. reset() does not touch it. The playback prep thread reports its builds too, and
 *  each stage the span of its own work beside the call that feeds the totals; neither takes this class's lock.
 *  A caller of those announces its clock read first (announceWorkStamp / announcePrepStamp). Then a play window that
 *  finds no announcement open knows every stamp up to its own time is recorded. */
class OverlapMeter
{
public:
    explicit OverlapMeter( size_t spanCapacity = kOverlapSpanCapacity )
        : m_prepWork( spanCapacity ), m_decodeWork( spanCapacity ), m_reconWork( spanCapacity ), m_renderWork( spanCapacity )
    {
        m_play.start( 0.0 );   // it keeps count of what is running from the first call on
    }

    void reset( double nowMs )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_totals = Totals();
        m_totals.start( nowMs );
    }

    void upstreamBegin( double nowMs, bool downstreamFrameInFlight,
                        UpstreamStage stage = UpstreamStage::Recon )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        if( stage == UpstreamStage::Recon ) noteReconActivityLocked( true );
        m_totals.upstreamBegin( nowMs, downstreamFrameInFlight, stage );
        StageCall c{ nowMs, WorkStage::Decode, true, downstreamFrameInFlight, false };
        if( stage == UpstreamStage::Recon )
        {
            c.stage = WorkStage::Recon;
            c.heldForRender = m_reconHeldForRender;
            m_reconHeldForRender = false;
        }
        keepForPlayLocked( c );
    }

    void upstreamEnd( double nowMs, UpstreamStage stage = UpstreamStage::Recon )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        if( stage == UpstreamStage::Recon ) noteReconActivityLocked( false );
        m_totals.upstreamEnd( nowMs, stage );
        const WorkStage ended = stage == UpstreamStage::Recon ? WorkStage::Recon : WorkStage::Decode;
        keepForPlayLocked( StageCall{ nowMs, ended, false, false, false } );
    }

    void noteReconHeldForRender()
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        if( m_totals.armed ) ++m_totals.sums.reconStartsHeldForRender;
        m_reconHeldForRender = true;   // this call has no stamp: in the play window it goes with the start it announces
    }

    void renderBegin( double nowMs, bool upstreamWorkInFlight )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_totals.renderBegin( nowMs, upstreamWorkInFlight );
        keepForPlayLocked( StageCall{ nowMs, WorkStage::Render, true, upstreamWorkInFlight, false } );
    }

    void renderEnd( double nowMs )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_totals.renderEnd( nowMs );
        keepForPlayLocked( StageCall{ nowMs, WorkStage::Render, false, false, false } );
    }

    /*! CPU-AMAZE-FULL-RES-OVERLAP-1: the playback prep thread's build of one frame. That one thread only, and no lock:
     *  whatever stops it in here holds up nobody. announcePrepStamp() comes before its clock read. */
    void announcePrepStamp() { m_prepWork.announce(); }
    void prepBegin( double nowMs ) { m_prepWork.begin( nowMs ); }
    void prepEnd( double nowMs ) { m_prepWork.end( nowMs ); }

    /*! The stage's own work, without the waits for a lock around it. Each stage's one thread only, and no lock, as for
     *  prep. Used through StageWorkSpan. Only the prep overlaps read these; the totals never do. */
    void announceWorkStamp( WorkStage stage ) { workOf( stage ).announce(); }
    void workBegin( WorkStage stage, double nowMs ) { workOf( stage ).begin( nowMs ); }
    void workEnd( WorkStage stage, double nowMs ) { workOf( stage ).end( nowMs ); }

    /*! Everything since reset(). The prep fields belong to the play window and are never given here. */
    OverlapSnapshot snapshot( double nowMs )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        return m_totals.upTo( nowMs );
    }

    /*! Play began at startMs. The window's counts start from zero; a stage that is running then runs on in it. */
    void openPlayWindow( double startMs )
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_play.sums = OverlapSnapshot();
        m_play.start( startMs );
        m_playOpen = true;
    }

    /*! The window from Play to stopMs, read when its row is printed. Whatever was stamped after stopMs is left out, and the
     *  other totals do not notice. The caller sees to it that every stage call stamped up to stopMs has been made. */
    OverlapSnapshot playWindow( double stopMs )
    {
        Totals play;
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            if( !m_playOpen ) return OverlapSnapshot();
            play = m_play;
            for( size_t i = 0; i < m_keptCalls; ++i )
            {
                const StageCall &c = m_lateCalls[( m_oldestKept + i ) % kLateStageCalls];
                if( c.ms <= stopMs ) play.takeInWindow( c );
            }
        }
        OverlapSnapshot s = play.upTo( stopMs );
        measurePrep( BusySpan{ play.resetMs, stopMs }, &s );
        return s;
    }

    /*! HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 K1: the recon worker's activity, read lock-free and with no
     *  clock read, so the GUI thread can sample it around one texture present. Counted whether or not the meter is
     *  armed and never reset (a reset while a recon runs would otherwise lose its end). */
    ReconActivity reconActivity() const
    {
        return unpackReconActivity( m_reconActivityWord.load( std::memory_order_acquire ) );
    }

private:
    /* Adversary A1-r1 (A2): starts and active live in ONE word, changed by one atomic RMW per begin and per end, so a
     * reader never sees a begin half done (a start counted with its recon not yet active). */
    void noteReconActivityLocked( bool begin )
    {
        if( begin )
        {
            m_reconActivityWord.fetch_add( kReconActivityBeginDelta, std::memory_order_acq_rel );
        }
        else if( unpackReconActivity( m_reconActivityWord.load( std::memory_order_acquire ) ).active > 0 )
        {
            m_reconActivityWord.fetch_sub( 1, std::memory_order_acq_rel );   // writers hold m_mutex: no lost update
        }
    }

    /* What one thread was doing and when. Recorded armed or not and never cleared, so work running across a reset keeps
     * its true begin and end; reset() drops a stage running across it from the totals, as it always did. */
    struct WorkLog
    {
        explicit WorkLog( size_t capacity ) : spans( capacity ) {}
        void announce() { stampPending.store( true ); }
        void begin( double ms )
        {
            spans.begin( ms );
            stampPending.store( false );
        }
        void end( double ms )
        {
            spans.end( ms );
            stampPending.store( false );
        }
        SpanLog spans;
        std::atomic<bool> stampPending{ false };
    };

    WorkLog &workOf( WorkStage stage )
    {
        return stage == WorkStage::Decode ? m_decodeWork : stage == WorkStage::Recon ? m_reconWork : m_renderWork;
    }

    /* The newest calls wait here, so that the window's edges can still be put between them. */
    void keepForPlayLocked( const StageCall &c )
    {
        if( m_keptCalls == kLateStageCalls )
        {
            m_play.takeInWindow( m_lateCalls[m_oldestKept] );
            m_oldestKept = ( m_oldestKept + 1 ) % kLateStageCalls;
            --m_keptCalls;
        }
        m_lateCalls[( m_oldestKept + m_keptCalls ) % kLateStageCalls] = c;
        ++m_keptCalls;
    }

    /* Without the lock, so a long window's arithmetic holds up no stage; and without an allocation, so it cannot fail. */
    void measurePrep( const BusySpan &window, OverlapSnapshot *s ) const
    {
        const WorkLog *const logs[] = { &m_prepWork, &m_decodeWork, &m_reconWork, &m_renderWork };
        SpanLog::View views[4];
        // First: a stamp being taken now may be older than the window's end and is not in a log yet.
        for( const WorkLog *log : logs ) if( log->stampPending.load() ) return;
        for( int i = 0; i < 4; ++i ) if( !logs[i]->spans.viewOf( window, &views[i] ) ) return;
        const SpanLog::View &prep = views[0];
        const std::array<BusySpan, 1> whole = { { window } };
        const double busyMs = sharedBusyMs( prep, whole, window );
        const double upstreamMaxMs = sharedBusyMs( prep, views[1], window ) + sharedBusyMs( prep, views[2], window )
                                   - sharedBusyMs( prep, views[1], views[2], window );   // decode or recon, not twice
        const double renderMaxMs = sharedBusyMs( prep, views[3], window );
        for( int i = 0; i < 4; ++i ) if( !logs[i]->spans.stillHolds( views[i] ) ) return;
        s->prepBusyMs = busyMs;
        s->prepUpstreamOverlapMaxMs = upstreamMaxMs;
        s->prepRenderOverlapMaxMs = renderMaxMs;
        s->prepUpstreamOverlapExact = !( upstreamMaxMs > 0.0 );
        s->prepRenderOverlapExact = !( renderMaxMs > 0.0 );
        s->prepMeasured = true;
    }

    /* One set of running totals. Guarded by m_mutex. */
    struct Totals
    {
        void start( double nowMs )
        {
            resetMs = nowMs;
            lastMs = nowMs;
            armed = true;
        }

        void upstreamBegin( double nowMs, bool downstreamFrameInFlight, UpstreamStage stage )
        {
            if( !armed ) return;
            advance( nowMs );
            ++upstreamActive;
            ++( stage == UpstreamStage::Decode ? decodeActive : reconActive );
            ++sums.upstreamStarts;
            if( downstreamFrameInFlight ) ++sums.upstreamStartsOverlapped;
        }

        void upstreamEnd( double nowMs, UpstreamStage stage )
        {
            if( !armed ) return;
            advance( nowMs );
            if( upstreamActive > 0 ) --upstreamActive;
            int &active = stage == UpstreamStage::Decode ? decodeActive : reconActive;
            if( active > 0 ) --active;
        }

        void renderBegin( double nowMs, bool upstreamWorkInFlight )
        {
            if( !armed ) return;
            advance( nowMs );
            ++renderActive;
            ++sums.renderStarts;
            if( upstreamWorkInFlight ) ++sums.renderStartsWithUpstreamInFlight;
        }

        void renderEnd( double nowMs )
        {
            if( !armed ) return;
            advance( nowMs );
            if( renderActive > 0 ) --renderActive;
        }

        /* The play window's rule: a call stamped before the start only tells what is running at the start. */
        void takeInWindow( const StageCall &c )
        {
            const OverlapSnapshot before = sums;
            const UpstreamStage upstream = c.stage == WorkStage::Decode ? UpstreamStage::Decode : UpstreamStage::Recon;
            if( c.stage == WorkStage::Render && c.begin ) renderBegin( c.ms, c.flag );
            else if( c.stage == WorkStage::Render ) renderEnd( c.ms );
            else if( c.begin ) upstreamBegin( c.ms, c.flag, upstream );
            else upstreamEnd( c.ms, upstream );
            if( c.heldForRender ) ++sums.reconStartsHeldForRender;
            if( c.ms < resetMs ) sums = before;
        }

        OverlapSnapshot upTo( double nowMs )
        {
            if( armed ) advance( nowMs );
            return sums;
        }

        void advance( double nowMs )
        {
            if( nowMs <= lastMs ) return;
            const double dt = nowMs - lastMs;
            if( upstreamActive > 0 ) sums.upstreamBusyMs += dt;
            if( decodeActive > 0 ) sums.decodeBusyMs += dt;
            if( reconActive > 0 ) sums.reconBusyMs += dt;
            if( renderActive > 0 ) sums.renderBusyMs += dt;
            if( upstreamActive > 0 && renderActive > 0 ) sums.overlapMs += dt;
            lastMs = nowMs;
            sums.windowMs = nowMs - resetMs;
        }

        OverlapSnapshot sums;
        int upstreamActive = 0;
        int decodeActive = 0;
        int reconActive = 0;
        int renderActive = 0;
        double resetMs = 0.0;
        double lastMs = 0.0;
        bool armed = false;
    };

    std::mutex m_mutex;
    Totals m_totals;                   // reset() to snapshot()
    Totals m_play;                     // the play window up to the oldest call in m_lateCalls
    bool m_playOpen = false;
    bool m_reconHeldForRender = false;
    std::array<StageCall, kLateStageCalls> m_lateCalls;   // a ring: m_keptCalls of them from m_oldestKept on
    size_t m_oldestKept = 0;
    size_t m_keptCalls = 0;
    std::atomic<uint64_t> m_reconActivityWord{ 0 };   // packReconActivity( starts, active )
    WorkLog m_prepWork;                // each written by its one thread, without m_mutex
    WorkLog m_decodeWork;
    WorkLog m_reconWork;
    WorkLog m_renderWork;
};

/*! CPU-AMAZE-FULL-RES-OVERLAP-1: times one stage's own work from here to end() or the end of the scope. Keep every wait
 *  the caller can see outside it: end() before the wait, and begin() after one in the middle. A wait inside the engine's
 *  calls stays in it (see prepUpstreamOverlapMaxMs). \a clock gives milliseconds. */
template <typename Clock>
class StageWorkSpan
{
public:
    StageWorkSpan( OverlapMeter &meter, WorkStage stage, Clock clock )
        : m_meter( meter ), m_stage( stage ), m_clock( clock )
    {
        begin();
    }
    ~StageWorkSpan() { if( m_open ) end(); }
    StageWorkSpan( const StageWorkSpan & ) = delete;
    StageWorkSpan &operator=( const StageWorkSpan & ) = delete;

    void begin()
    {
        m_meter.announceWorkStamp( m_stage );
        m_meter.workBegin( m_stage, m_clock() );
        m_open = true;
    }
    void end()
    {
        m_meter.announceWorkStamp( m_stage );
        m_meter.workEnd( m_stage, m_clock() );
        m_open = false;
    }

private:
    OverlapMeter &m_meter;
    const WorkStage m_stage;
    Clock m_clock;
    bool m_open = false;
};

} // namespace playback_overlap

#endif // PLAYBACKDECODERENDEROVERLAP_H
