// CI-FLAKE-CORRUPT-FRAME-R4-WORSTGOOD-TIMING-1: the R4 rows' bounds and trial protocol (test_corrupt_frame_playback.cpp),
// header-only and free of MLV types, so the live rows run it on the real reader and the pure rows run it on recorded
// hosted samples and on the adversary's inputs.
#ifndef MLVAPP_TESTS_PIPELINE_R4_TRIAL_POLICY_H
#define MLVAPP_TESTS_PIPELINE_R4_TRIAL_POLICY_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace r4policy
{

const double kSlackMs = 41.7;

// R4 on one bad frame: the first visit costs at most one clean render (the failed decode), the second visit is no
// decode and no cache wait, and a good frame behind it is a cache hit or one wait on a worker that may be mid-frame.
inline bool entryBoundsHold( double refMs, double badFirstMs, double badSecondMs, double worstGoodMs )
{
    return badFirstMs <= refMs + kSlackMs && badSecondMs <= kSlackMs && worstGoodMs <= 2.0 * refMs + kSlackMs;
}

// R4 on a damaged span: every call into the span and the seek past it cost at most two clean renders.
inline bool spanBoundsHold( double refMs, double worstSpanMs, double seekMs )
{
    return worstSpanMs <= 2.0 * refMs + kSlackMs && seekMs <= 2.0 * refMs + kSlackMs;
}

// The clean reference a trial is held to: the lowest clean render of this trial and every earlier one. A retry can only
// tighten the bound; a slow (contended) clean render on a retry never loosens it (adversary A1 on 5c647142).
struct Reference
{
    double ms = 0.0;
    bool seen = false;
    double admit( double cleanMs )
    {
        if( !seen || cleanMs < ms ) ms = cleanMs;
        seen = true;
        return ms;
    }
    // Whether the first trial found the bad frame already known bad before its timed first visit (-1: no trial yet).
    // A later trial is comparable only in the same state (adversary pass-2 A4 on b21ab6aa: a stall in the first decode or
    // mark of the bad frame, timed in trial 1, must not pass a retry in which the open's prefetch absorbed it untimed).
    int badKnownAtStart = -1;
    bool comparable( bool knownAtStart )
    {
        if( badKnownAtStart < 0 ) badKnownAtStart = knownAtStart ? 1 : 0;
        return badKnownAtStart == ( knownAtStart ? 1 : 0 );
    }
};

// Runs trial(0), trial(1), ... until one returns true or maxTrials have run; the index of that trial, or -1.
template <typename Trial>
int firstTrialWithinBounds( int maxTrials, Trial trial )
{
    for( int t = 0; t < maxTrials; ++t )
        if( trial( t ) ) return t;
    return -1;
}

// Held / OutOfBounds / NotComparable are trial verdicts (a later trial may hold); the rest are refusals that fail the
// row at once.
enum class Outcome
{
    Held,
    OutOfBounds,
    NotComparable,         // the bad frame's state before the timed first visit differs from the first trial's
    NoCache,               // the cache never held a frame, or no TIMED good frame was served by a cache worker
    BadFrameNotKnownBad,   // the second visit to the bad frame would not measure the known-bad path
    SpanNotKnownBad,       // a frame of the damaged span is not known bad after the trial
    BadFrameStalled,       // a visit to a bad frame went past its bound: a stall, never retried
    CleanRenderFailed,     // the clean render failed (not counted; never enters the reference)
    TimingNotFinite,       // a recorded visit time is NaN or infinite
    InvalidFrames          // the frames asked for are outside the clip, or the row has no good frame to time
};

// The live rows' predicate: whether the row may run another trial after this verdict.
inline bool trialMayContinue( Outcome o )
{
    return o == Outcome::Held || o == Outcome::OutOfBounds;
}

// Runs trial(0), trial(1), ... (each returns an Outcome) until one is Held (its index), one is a refusal (-2), or
// maxTrials have run (-1).
template <typename Trial>
int runRow( int maxTrials, Trial trial )
{
    for( int t = 0; t < maxTrials; ++t )
    {
        const Outcome o = trial( t );
        if( o == Outcome::Held ) return t;
        if( !trialMayContinue( o ) ) return -2;
    }
    return -1;
}

inline const char *outcomeName( Outcome o )
{
    switch( o )
    {
    case Outcome::Held: return "within bounds";
    case Outcome::OutOfBounds: return "OUT OF BOUNDS";
    case Outcome::NotComparable: return "NOT COUNTED: bad frame state before the first visit differs from trial 1";
    case Outcome::NoCache: return "REFUSED: cache path not exercised";
    case Outcome::BadFrameNotKnownBad: return "REFUSED: bad frame not known bad after the first visit";
    case Outcome::SpanNotKnownBad: return "REFUSED: a span frame is not known bad";
    case Outcome::BadFrameStalled: return "REFUSED: a bad-frame visit went past its bound (stall)";
    case Outcome::CleanRenderFailed: return "NOT COUNTED: the clean render failed";
    case Outcome::TimingNotFinite: return "REFUSED: a visit time is not finite";
    case Outcome::InvalidFrames: return "REFUSED: frames outside the clip";
    }
    return "?";
}

struct EntrySample
{
    double cleanMs = 0.0, refMs = 0.0, badFirstMs = 0.0, badSecondMs = 0.0, worstGoodMs = 0.0;
    uint64_t cachedGood = 0;   // timed good frames (k + 1 ..) published by a cache worker
    bool badKnownAtStart = false;
};

struct SpanSample
{
    double cleanMs = 0.0, refMs = 0.0, worstSpanMs = 0.0, seekMs = 0.0;
    uint64_t cachedGood = 0;   // timed good frames (spanFirst - 1 and the seek target) published by a cache worker
};

// Ops (the live reader or a fake): double cleanRender(); bool startCache() (true when the cache holds frames);
// double visit(uint64_t frame); bool knownBad(uint64_t frame); uint64_t frames(); bool isCached(uint64_t frame)
// (a cache worker published it; read under the cache's lock). The caller prints the sample and then disables the cache.
template <typename Ops>
Outcome runEntryTrial( Ops &ops, uint64_t k, Reference *ref, EntrySample *out )
{
    EntrySample s;
    s.cleanMs = ops.cleanRender();
    s.refMs = ref->admit( s.cleanMs );
    *out = s;
    if( !ops.startCache() ) return Outcome::NoCache;   // A2: the cache holds no frame
    s.badKnownAtStart = ops.knownBad( k );
    const bool comparable = ref->comparable( s.badKnownAtStart );   // recorded by the first trial whatever its verdict
    s.badFirstMs = ops.visit( k );
    *out = s;
    // A3: the second visit measures the known-bad path (no decode, no cache wait) only if the first visit marked it.
    if( !ops.knownBad( k ) ) return Outcome::BadFrameNotKnownBad;
    s.badSecondMs = ops.visit( k );
    for( uint64_t i = k + 1; i < ops.frames(); ++i )
    {
        const double ms = ops.visit( i );
        if( ms > s.worstGoodMs ) s.worstGoodMs = ms;
    }
    for( uint64_t i = k + 1; i < ops.frames(); ++i )
        if( ops.isCached( i ) ) ++s.cachedGood;
    *out = s;
    // A2 (pass 1) / A1 (pass 2): at least one TIMED good frame came from a cache worker; a frame the trial never timed
    // (frame 0, say) does not count.
    if( s.cachedGood == 0 ) return Outcome::NoCache;
    if( !entryBoundsHold( s.refMs, s.badFirstMs, s.badSecondMs, s.worstGoodMs ) ) return Outcome::OutOfBounds;
    return comparable ? Outcome::Held : Outcome::NotComparable;
}

// The span row: C1 on spanFirst..spanLast, a visit to every frame from spanFirst - 1 to spanLast, then a seek.
template <typename Ops>
Outcome runSpanTrial( Ops &ops, uint64_t spanFirst, uint64_t spanLast, uint64_t seekTo, Reference *ref,
                      SpanSample *out )
{
    SpanSample s;
    s.cleanMs = ops.cleanRender();
    s.refMs = ref->admit( s.cleanMs );
    *out = s;
    if( !ops.startCache() ) return Outcome::NoCache;   // A2 sibling
    for( uint64_t i = spanFirst - 1; i <= spanLast; ++i )
    {
        const double ms = ops.visit( i );
        if( ms > s.worstSpanMs ) s.worstSpanMs = ms;
    }
    s.seekMs = ops.visit( seekTo );
    s.cachedGood = ( ops.isCached( spanFirst - 1 ) ? 1u : 0u ) + ( ops.isCached( seekTo ) ? 1u : 0u );
    *out = s;
    for( uint64_t i = spanFirst; i <= spanLast; ++i )
        if( !ops.knownBad( i ) ) return Outcome::SpanNotKnownBad;
    if( s.cachedGood == 0 ) return Outcome::NoCache;   // A2 sibling: no good frame came from a cache worker
    return spanBoundsHold( s.refMs, s.worstSpanMs, s.seekMs ) ? Outcome::Held : Outcome::OutOfBounds;
}

// A recorded or adversarial trial for the pure rows: fixed timings, and a known-bad registry the test controls.
struct FakeOps
{
    double clean = 0.0;
    std::vector<double> visits;   // returned in call order; the last value repeats
    size_t next = 0;
    bool cacheHolds = true;
    bool cacheEverything = true;        // false: only the frames in cachedOnly were published by a cache worker
    std::vector<uint64_t> cachedOnly;
    uint64_t frameCount = 16;
    std::vector<int> visitsToBad;   // per frame: visits seen so far
    int badAfterVisits = 1;         // a damaged frame is known bad after this many visits (A3: 2 = visit 1 left UNKNOWN)
    bool badBeforeVisits = false;   // the open's prefetch already marked every damaged frame (pass-2 A4)
    std::vector<uint64_t> damaged;
    bool cleanOk = true;            // false: the clean render failed (a scratch allocation, say) and took `clean` ms
    // Which timed visits a cache worker served: by default the frames isCached() names; with servedFollowsCache false,
    // only the frames in servedOnly (a worker may publish a frame AFTER the foreground rendered it itself).
    bool servedFollowsCache = true;
    std::vector<uint64_t> servedOnly;
    bool lastServed = false;
    uint64_t outOfRangeVisits = 0;  // visits to a frame past frameCount (never written into visitsToBad)
    double cleanRender() { return clean; }
    bool cleanRender( double *ms )
    {
        *ms = clean;
        return cleanOk;
    }
    bool startCache() { return cacheHolds; }
    double visit( uint64_t frame )
    {
        if( visitsToBad.size() < frameCount ) visitsToBad.assign( frameCount, 0 );
        if( frame < frameCount )
            ++visitsToBad[frame];
        else
            ++outOfRangeVisits;
        lastServed = false;
        if( servedFollowsCache ) lastServed = isCached( frame );
        else
            for( uint64_t f : servedOnly ) lastServed = lastServed || f == frame;
        const double ms = visits.empty() ? 0.0 : visits[next < visits.size() ? next : visits.size() - 1];
        ++next;
        return ms;
    }
    bool lastVisitServedByCache() { return lastServed; }
    bool knownBad( uint64_t frame )
    {
        bool isDamaged = false;
        for( uint64_t d : damaged ) isDamaged = isDamaged || d == frame;
        if( !isDamaged ) return false;
        return badBeforeVisits || ( visitsToBad.size() > frame && visitsToBad[frame] >= badAfterVisits );
    }
    uint64_t frames() { return frameCount; }
    bool isCached( uint64_t frame )
    {
        if( cacheEverything ) return true;
        for( uint64_t c : cachedOnly )
            if( c == frame ) return true;
        return false;
    }
};

} // namespace r4policy

#endif
