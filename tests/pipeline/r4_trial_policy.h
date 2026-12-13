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
};

// Runs trial(0), trial(1), ... until one returns true or maxTrials have run; the index of that trial, or -1.
template <typename Trial>
int firstTrialWithinBounds( int maxTrials, Trial trial )
{
    for( int t = 0; t < maxTrials; ++t )
        if( trial( t ) ) return t;
    return -1;
}

// Held / OutOfBounds are timing verdicts (a later trial may hold); the rest are refusals that fail the row at once.
enum class Outcome
{
    Held,
    OutOfBounds,
    NoCache,               // the cache never held a frame, or no good frame was served by a cache worker
    BadFrameNotKnownBad,   // the second visit to the bad frame would not measure the known-bad path
    SpanNotKnownBad        // a frame of the damaged span is not known bad after the trial
};

inline const char *outcomeName( Outcome o )
{
    switch( o )
    {
    case Outcome::Held: return "within bounds";
    case Outcome::OutOfBounds: return "OUT OF BOUNDS";
    case Outcome::NoCache: return "REFUSED: cache path not exercised";
    case Outcome::BadFrameNotKnownBad: return "REFUSED: bad frame not known bad after the first visit";
    case Outcome::SpanNotKnownBad: return "REFUSED: a span frame is not known bad";
    }
    return "?";
}

struct EntrySample
{
    double cleanMs = 0.0, refMs = 0.0, badFirstMs = 0.0, badSecondMs = 0.0, worstGoodMs = 0.0;
    uint64_t cachedGood = 0;
};

struct SpanSample
{
    double cleanMs = 0.0, refMs = 0.0, worstSpanMs = 0.0, seekMs = 0.0;
    uint64_t cachedGood = 0;
};

// Ops (the live reader or a fake): double cleanRender(); bool startCache() (true when the cache holds frames);
// double visit(uint64_t frame); bool knownBad(uint64_t frame); uint64_t frames(); uint64_t cachedGoodFrames().
// The caller prints the sample and then disables the cache.
template <typename Ops>
Outcome runEntryTrial( Ops &ops, uint64_t k, Reference *ref, EntrySample *out )
{
    EntrySample s;
    s.cleanMs = ops.cleanRender();
    s.refMs = ref->admit( s.cleanMs );
    *out = s;
    if( !ops.startCache() ) return Outcome::NoCache;   // A2: the cache holds no frame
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
    s.cachedGood = ops.cachedGoodFrames();
    *out = s;
    if( s.cachedGood == 0 ) return Outcome::NoCache;   // A2: no good frame came from a cache worker
    return entryBoundsHold( s.refMs, s.badFirstMs, s.badSecondMs, s.worstGoodMs ) ? Outcome::Held
                                                                                  : Outcome::OutOfBounds;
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
    s.cachedGood = ops.cachedGoodFrames();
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
    uint64_t cached = 1;
    uint64_t frameCount = 16;
    std::vector<int> visitsToBad;   // per frame: visits seen so far
    int badAfterVisits = 1;         // a damaged frame is known bad after this many visits (A3: 2 = visit 1 left UNKNOWN)
    std::vector<uint64_t> damaged;
    double cleanRender() { return clean; }
    bool startCache() { return cacheHolds; }
    double visit( uint64_t frame )
    {
        if( visitsToBad.size() < frameCount ) visitsToBad.assign( frameCount, 0 );
        ++visitsToBad[frame];
        const double ms = visits.empty() ? 0.0 : visits[next < visits.size() ? next : visits.size() - 1];
        ++next;
        return ms;
    }
    bool knownBad( uint64_t frame )
    {
        bool isDamaged = false;
        for( uint64_t d : damaged ) isDamaged = isDamaged || d == frame;
        return isDamaged && visitsToBad.size() > frame && visitsToBad[frame] >= badAfterVisits;
    }
    uint64_t frames() { return frameCount; }
    uint64_t cachedGoodFrames() { return cached; }
};

} // namespace r4policy

#endif
