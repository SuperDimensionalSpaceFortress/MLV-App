// CI-FLAKE-CORRUPT-FRAME-R4-WORSTGOOD-TIMING-1: the R4 rows' bounds and trial protocol (test_corrupt_frame_playback.cpp),
// header-only and free of MLV types, so the live rows run it on the real reader and the pure rows run it on recorded
// hosted samples and on the adversary's inputs.
#ifndef MLVAPP_TESTS_PIPELINE_R4_TRIAL_POLICY_H
#define MLVAPP_TESTS_PIPELINE_R4_TRIAL_POLICY_H

#include <cmath>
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
    // WHICH of the trial's timed bad-frame visits took the known-bad shortcut (no decode, no cache wait), read from each
    // visit itself: bit i is set when damaged position i did (the entry row's key is its first visit, 0 or 1; the span
    // row's is one bit per damaged frame, spanFirst at bit 0). A later trial is comparable only with the first measured
    // trial's key (adversary pass-2 A4 on b21ab6aa, pass-3 A3 on 93fb8829). Pass-5 A2 on 6f72c6e5: the key is the set of
    // positions, never their count, so a retry in which frames 4 and 5 swapped paths is not counted. No probe before the
    // visit is used: BAD can be published between a probe and the timer (pass-3 A2 on 93fb8829, pass-4 A2 on ed43b75e),
    // but which path the timed visit took is what it timed.
    bool keySeen = false;
    uint64_t badShortcutKey = 0;
    bool comparable( uint64_t shortcutPositions )
    {
        if( !keySeen ) badShortcutKey = shortcutPositions;
        keySeen = true;
        return badShortcutKey == shortcutPositions;
    }
};

inline bool finite( double ms )
{
    return std::isfinite( ms );
}

// A clean render the reference may admit: the render reported success and its time is finite (pass-3 A5, A7). Success
// is the reader's own flag (LiveR4Ops::cleanRender), never inferred from the elapsed time (pass-4 A1 on ed43b75e).
inline bool admissibleClean( bool ok, double ms )
{
    return ok && finite( ms );
}

// One timed visit, the order LiveR4Ops::visit uses: plant() plants the sentinel, call() is the reader, read() reads the
// reader's state back; now() is a clock in ms (steady_clock live, a fake one in the sweep). Adversary pass-5 A1 on
// 6f72c6e5: the clock starts BEFORE plant(), so whatever plant() costs is on the clock; with the clock after plant() a
// wait there was absorbed untimed and a worker could mark the frame BAD during it, leaving only the 3 ms known-bad
// shortcut on the clock. Pass-6 A1/A2 on 601fdca9: LiveR4Ops' plant() and read() take no lock (plain stores and loads
// on the foreground thread), so they neither add a wait the reader would not make nor absorb one between visits.
template <typename Now, typename Plant, typename Call, typename Read>
double timedVisit( Now now, Plant plant, Call call, Read read )
{
    const double start = now();
    plant();
    call();
    const double ms = now() - start;
    read();
    return ms;
}

// Whether a visit returned a picture, the probe LiveR4Ops::visit uses: plant() runs inside the timer before the reader's
// call, classify() after the timer stops. Adversary pass-7 A1 on ff5d5d47: what classify() reads runs untimed before the
// next visit, and a worker holding the cache lock can drain there, so wordsRead is work the bound never sees. A full scan
// of a zeroed 1920x1080 RGB output (about 1 ms) let a damaged visit the base timed at 755.10 ms read 754.10 ms against
// 754.90 ms. So the probe works on kWords canary words spread evenly over the output, whatever its size: plant() writes
// canary(i) at each position, and every path of the reader for a frame inside the clip overwrites the whole output
// (getMlvRawFrameDebayeredChecked in src/mlv/video_mlv.c: the known-bad shortcut and each failed decode or allocation
// memset it to 0, each picture is a memcpy of a full frame). After the call:
//   every canary word reads 0                          -> zeroed (a no-picture path);
//   some word reads neither 0 nor its canary           -> a picture;
//   anything else (the canaries survived: no write)    -> neither.
// The residual is a picture whose kWords sampled words are all 0 or equal to their canary: it reads as no picture,
// which refuses a row that expected a good frame (GoodFrameNoPicture) and never passes one; an all-zero picture is the
// same class (pass-7 advisory A4). The bookkeeping after the timer is then O(kWords), the same order as the base's own
// clock read and loop step.
struct PictureProbe
{
    static constexpr size_t kWords = 64;
    size_t wordsPlanted = 0;   // words plant() wrote (inside the timer)
    size_t wordsRead = 0;      // words classify() read (after the timer, before the next visit)
    bool picture = false;      // the call wrote a picture
    bool zeroed = false;       // the call zeroed the output (every no-picture path of the reader)
    static size_t words( size_t n ) { return n < kWords ? n : kWords; }
    // Canary i's word: evenly spread over [0, n), first and last word included; distinct and increasing for n > kWords.
    static size_t position( size_t i, size_t n )
    {
        return n <= kWords ? i : (size_t)( (unsigned long long)i * (unsigned long long)( n - 1 ) / ( kWords - 1 ) );
    }
    static uint16_t canary( size_t i ) { return (uint16_t)( 0xA500u + i ); }   // never 0, one value per position
    void plant( uint16_t *buf, size_t n )
    {
        wordsPlanted = words( n );
        for( size_t i = 0; i < wordsPlanted; ++i ) buf[position( i, n )] = canary( i );
    }
    void classify( const uint16_t *buf, size_t n )
    {
        wordsRead = words( n );
        picture = false;
        size_t zeros = 0;
        for( size_t i = 0; i < wordsRead; ++i )
        {
            const uint16_t v = buf[position( i, n )];
            if( v == 0 )
                ++zeros;
            else if( v != canary( i ) )
                picture = true;
        }
        zeroed = wordsRead > 0 && zeros == wordsRead;
    }
};

// Held / OutOfBounds are counted trial verdicts; NotComparable / CleanRenderFailed are not counted (a later trial may
// hold, and a failed clean render never enters the reference). OutOfBounds is only ever a GOOD frame past its bound
// (contention can do that once); a bad frame past its bound is BadFrameStalled. The rest are refusals that fail the row
// at once.
enum class Outcome
{
    Held,
    OutOfBounds,
    NotComparable,         // the set of timed bad-frame visits that took the shortcut differs from the first measured trial's
    NoCache,               // the cache never held a frame, or no TIMED good frame was served by a cache worker
    BadFrameNotKnownBad,   // the second visit to the bad frame would not measure the known-bad path
    SpanNotKnownBad,       // a frame of the damaged span is not known bad after the trial
    BadFrameStalled,       // a visit to a bad frame went past its bound: a stall, never retried
    CleanRenderFailed,     // the clean render failed (not counted; never enters the reference)
    TimingNotFinite,       // a recorded visit time is NaN or infinite
    GoodFrameNoPicture,    // a visit the row expects good returned no picture: a damaged frame, never retried (pass-7 A2)
    InvalidFrames          // the frames asked for are outside the clip, or the row has no good frame to time
};

// The live rows' predicate: whether the row may run another trial after this verdict. A verdict that is not counted
// does not stop the row (adversary pass-3 A1 on 93fb8829: the old in-lambda assert failed the row on NotComparable).
inline bool trialMayContinue( Outcome o )
{
    return o == Outcome::Held || o == Outcome::OutOfBounds || o == Outcome::NotComparable ||
           o == Outcome::CleanRenderFailed;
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
    case Outcome::NotComparable:
        return "NOT COUNTED: the bad-frame visits that took the known-bad shortcut differ from the first measured trial";
    case Outcome::NoCache: return "REFUSED: cache path not exercised";
    case Outcome::BadFrameNotKnownBad: return "REFUSED: bad frame not known bad after the first visit";
    case Outcome::SpanNotKnownBad: return "REFUSED: a span frame is not known bad";
    case Outcome::BadFrameStalled: return "REFUSED: a bad-frame visit went past its bound (stall)";
    case Outcome::CleanRenderFailed: return "NOT COUNTED: the clean render failed";
    case Outcome::TimingNotFinite: return "REFUSED: a visit time is not finite";
    case Outcome::GoodFrameNoPicture: return "REFUSED: a frame expected good returned no picture (damaged)";
    case Outcome::InvalidFrames: return "REFUSED: frames outside the clip";
    }
    return "?";
}

struct EntrySample
{
    double cleanMs = 0.0, refMs = 0.0, badFirstMs = 0.0, badSecondMs = 0.0, worstGoodMs = 0.0;
    uint64_t cachedGood = 0;   // timed good visits (k + 1 ..) that a cache worker served
    bool badFirstShortcut = false;   // the timed first visit to the bad frame took the known-bad shortcut
};

struct SpanSample
{
    double cleanMs = 0.0, refMs = 0.0, worstSpanMs = 0.0, worstDamagedMs = 0.0, seekMs = 0.0;
    uint64_t cachedGood = 0;   // timed good visits (spanFirst - 1 and the seek target) that a cache worker served
    int shortcutVisits = 0;    // timed damaged visits that took the known-bad shortcut
    uint64_t shortcutMask = 0; // which ones: bit (frame - spanFirst), the trial's comparability key (pass-5 A2)
    bool seekRan = false;      // the seek was timed (seekMs is a measurement, not the default)
};

// Ops (the live reader or a fake): bool cleanRender(double *ms) (false: the render failed); bool startCache() (true
// when the cache holds frames); double visit(uint64_t frame); bool lastVisitServedByCache() (the visit just made was
// served by a cache worker, read from that visit itself, never from residency afterwards: pass-3 A4); bool
// lastVisitTookShortcut() (the visit just made returned on the known-bad check, before any decode or cache wait); bool
// lastVisitHadPicture() (the visit just made returned a picture; a frame the row expects good that returns none is
// damaged and refuses the row at once: pass-7 A2 on ff5d5d47); bool knownBad(uint64_t frame); uint64_t frames(). The caller prints the sample and then disables the cache.
template <typename Ops>
Outcome runEntryTrial( Ops &ops, uint64_t k, Reference *ref, EntrySample *out )
{
    EntrySample s;
    *out = s;
    // A8: k is in the clip and at least one good frame follows it.
    const uint64_t frames = ops.frames();
    if( k >= frames || frames - k < 2 ) return Outcome::InvalidFrames;
    const bool cleanOk = ops.cleanRender( &s.cleanMs );
    *out = s;
    if( !admissibleClean( cleanOk, s.cleanMs ) ) return Outcome::CleanRenderFailed;   // A5: never admitted
    s.refMs = ref->admit( s.cleanMs );
    *out = s;
    if( !ops.startCache() ) return Outcome::NoCache;   // A2: the cache holds no frame
    s.badFirstMs = ops.visit( k );
    s.badFirstShortcut = ops.lastVisitTookShortcut();
    // Pass-4 A2: the key is the path the timed visit took, recorded by the first trial that gets here.
    const bool comparable = ref->comparable( s.badFirstShortcut ? 1 : 0 );
    *out = s;
    if( !finite( s.badFirstMs ) ) return Outcome::TimingNotFinite;
    // Pass-3 A2: a first visit past one clean render is the stall R4 exists to catch. It is refused, never retried: a
    // retry could find the frame marked before its timer started and take the known-bad shortcut.
    if( !( s.badFirstMs <= s.refMs + kSlackMs ) ) return Outcome::BadFrameStalled;
    // A3: the second visit measures the known-bad path (no decode, no cache wait) only if the first visit marked it.
    if( !ops.knownBad( k ) ) return Outcome::BadFrameNotKnownBad;
    s.badSecondMs = ops.visit( k );
    *out = s;
    if( !finite( s.badSecondMs ) ) return Outcome::TimingNotFinite;
    if( !( s.badSecondMs <= kSlackMs ) ) return Outcome::BadFrameStalled;
    for( uint64_t i = k + 1; i < frames; ++i )
    {
        const double ms = ops.visit( i );
        const bool picture = ops.lastVisitHadPicture();
        if( ops.lastVisitServedByCache() ) ++s.cachedGood;
        if( !finite( ms ) )   // A7: a NaN never drops out of the maximum
        {
            *out = s;
            return Outcome::TimingNotFinite;
        }
        // Pass-7 A2: classified by what the visit returned, not by its position: a damaged frame here is never a
        // retryable good-frame overrun.
        if( !picture )
        {
            *out = s;
            return Outcome::GoodFrameNoPicture;
        }
        if( ms > s.worstGoodMs ) s.worstGoodMs = ms;
    }
    *out = s;
    // A2 (pass 1) / A1 (pass 2) / A4 (pass 3): at least one TIMED good visit was served by a cache worker; a frame the
    // trial never timed, or one a worker published after the foreground rendered it itself, does not count.
    if( s.cachedGood == 0 ) return Outcome::NoCache;
    // Pass-4 A4: a trial on another path than the first is not counted, in or out of bounds.
    if( !comparable ) return Outcome::NotComparable;
    return entryBoundsHold( s.refMs, s.badFirstMs, s.badSecondMs, s.worstGoodMs ) ? Outcome::Held
                                                                                 : Outcome::OutOfBounds;
}

// The span row: C1 on spanFirst..spanLast, a visit to every frame from spanFirst - 1 to spanLast, then a seek past it.
template <typename Ops>
Outcome runSpanTrial( Ops &ops, uint64_t spanFirst, uint64_t spanLast, uint64_t seekTo, Reference *ref,
                      SpanSample *out )
{
    SpanSample s;
    *out = s;
    // A8: a good frame before the span, the span inside the clip, and the seek target after the span.
    const uint64_t frames = ops.frames();
    // Pass-5 A2: at most 64 damaged positions, one bit of the key each.
    if( spanFirst == 0 || spanFirst > spanLast || spanLast >= frames || seekTo <= spanLast || seekTo >= frames ||
        spanLast - spanFirst >= 64 )
        return Outcome::InvalidFrames;
    const bool cleanOk = ops.cleanRender( &s.cleanMs );
    *out = s;
    if( !admissibleClean( cleanOk, s.cleanMs ) ) return Outcome::CleanRenderFailed;   // A5 sibling
    s.refMs = ref->admit( s.cleanMs );
    *out = s;
    if( !ops.startCache() ) return Outcome::NoCache;   // A2 sibling
    for( uint64_t i = spanFirst - 1; i <= spanLast; ++i )
    {
        const double ms = ops.visit( i );
        const bool served = ops.lastVisitServedByCache();
        const bool shortcut = ops.lastVisitTookShortcut();
        const bool picture = ops.lastVisitHadPicture();
        if( !finite( ms ) )
        {
            *out = s;
            return Outcome::TimingNotFinite;
        }
        if( ms > s.worstSpanMs ) s.worstSpanMs = ms;
        if( i == spanFirst - 1 )
        {
            if( !picture )   // pass-7 A2 sibling: a damaged predecessor
            {
                *out = s;
                return Outcome::GoodFrameNoPicture;
            }
            if( served ) ++s.cachedGood;
            continue;
        }
        if( shortcut )
        {
            ++s.shortcutVisits;
            s.shortcutMask |= 1ull << ( i - spanFirst );
        }
        if( ms > s.worstDamagedMs ) s.worstDamagedMs = ms;
        // Pass-3 A3 / pass-4 A3: a damaged-frame visit past two clean renders is a stall, refused at once (no later
        // visit, no seek), never retried.
        if( !( ms <= 2.0 * s.refMs + kSlackMs ) )
        {
            *out = s;
            return Outcome::BadFrameStalled;
        }
    }
    // Pass-3 A3 / pass-4 A2 / pass-5 A2: the entry row's rule, keyed by which damaged visits took the shortcut.
    const bool comparable = ref->comparable( s.shortcutMask );
    s.seekMs = ops.visit( seekTo );
    s.seekRan = true;
    const bool seekPicture = ops.lastVisitHadPicture();
    if( ops.lastVisitServedByCache() ) ++s.cachedGood;
    *out = s;
    if( !finite( s.seekMs ) ) return Outcome::TimingNotFinite;
    if( !seekPicture ) return Outcome::GoodFrameNoPicture;   // pass-7 A2 sibling: a damaged seek target
    for( uint64_t i = spanFirst; i <= spanLast; ++i )
        if( !ops.knownBad( i ) ) return Outcome::SpanNotKnownBad;
    if( s.cachedGood == 0 ) return Outcome::NoCache;   // A2 sibling: no good visit was served by a cache worker
    if( !comparable ) return Outcome::NotComparable;   // pass-4 A4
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
    // Damaged frames a worker marks BAD after any probe but before the foreground's timed visit checks the registry
    // (pass-4 A2 on ed43b75e): knownBad() reads false until that visit, and the visit takes the known-bad shortcut.
    std::vector<uint64_t> markedBeforeTimer;
    bool lastShortcut = false;
    bool isDamaged( uint64_t frame ) const
    {
        for( uint64_t d : damaged )
            if( d == frame ) return true;
        return false;
    }
    bool markedLate( uint64_t frame ) const
    {
        for( uint64_t m : markedBeforeTimer )
            if( m == frame ) return true;
        return false;
    }
    bool lastVisitTookShortcut() { return lastShortcut; }
    bool lastPicture = true;   // a damaged frame never returns a picture (pass-7 A2)
    bool lastVisitHadPicture() { return lastPicture; }
    bool cleanRender( double *ms )
    {
        *ms = clean;
        return cleanOk;
    }
    bool startCache() { return cacheHolds; }
    double visit( uint64_t frame )
    {
        if( visitsToBad.size() < frameCount ) visitsToBad.assign( frameCount, 0 );
        lastShortcut = isDamaged( frame ) && ( knownBad( frame ) || markedLate( frame ) );
        lastPicture = !isDamaged( frame );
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
        const int seen = visitsToBad.size() > frame ? visitsToBad[frame] : 0;
        // Pass-5 A4: a worker's late mark persists once the visit that saw it has run.
        return badBeforeVisits || seen >= badAfterVisits || ( markedLate( frame ) && seen >= 1 );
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
