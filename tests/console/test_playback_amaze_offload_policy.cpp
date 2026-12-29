// CUDA-DUALISO-1457-60P-FULLRES-GAP-1 r2 (lever L1): the GPU-free core of taking the AMaZE demosaic out of the GUI
// present step (PlaybackAmazeOffloadPolicy.h). Properties, each pinned without a GPU:
//  (a) the present step does not invoke the AMaZE kernel when the produced slot for this frame is ready (counted
//      through the presentStep seam, never by timing);
//  (b) the double-buffered output ring never hands the presenter the slot being written, never lets the producer
//      claim the slot being presented, and hands a present only the slot that holds exactly its frame, across long
//      produce/present sequences;
//  (c) with the kill switch MLVAPP_PLAYBACK_AMAZE_OFFLOAD off, the synchronous inline call is used exactly as today;
//  (d) r3b (adversary ebac13c3): a verified warm reuse runs no kernel (A1), a Ready slot for the requested frame
//      serves that present even when a newer frame is also Ready (A2), and a completion of a claim reset() dropped
//      cannot complete a later claim of the same slot (A3);
//  (e) r3b fix 2 (adversary 5974ba05): a failed present keeps the frame shown before (A1), a claim of another ring
//      never completes this ring's write (A2), frame serials are unique (A4), and a claim names a real slot (A5);
//  (f) r3b fix 3 (adversary e8a553fe): an inline/warm present (including inline fallback) updates the frame shown and
//      frees obsolete slots (A1), present claims carry unique tickets (A2), reset during copy invalidates without
//      poisoning the new session (A3 + K6 #1), OutputRing is non-copyable/non-movable (A4), a throwing copy rolls
//      back acquisition (A5), and superseded endWrite releases to Free instead of publishing a dead Ready slot (K6 #2).
#include "../common/minitest.h"

#include "../../platform/qt/PlaybackAmazeOffloadPolicy.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using namespace playback_amaze_offload;

namespace
{

PresentFacts matchingFacts( uint64_t serial )
{
    PresentFacts facts;
    facts.offloadEnabled = true;
    facts.producedSlotReady = true;
    facts.producedSlotSerial = serial;
    facts.presentSerial = serial;
    facts.producedSlotSizeMatches = true;
    return facts;
}

struct Counts
{
    int inlineAmaze = 0;
    int producedSlot = 0;
};

StepResult step( OutputRing &ring, const PresentFacts &facts, Counts &counts, bool slotPresentOk = true,
                 bool inlineOk = true )
{
    return presentStep(
        ring,
        facts,
        [&]() { ++counts.inlineAmaze; return inlineOk; },
        [&]() { ++counts.producedSlot; return slotPresentOk; } );
}

StepResult step( const PresentFacts &facts, Counts &counts, bool slotPresentOk = true, bool inlineOk = true )
{
    OutputRing ring;
    return step( ring, facts, counts, slotPresentOk, inlineOk );
}

// a present whose copy succeeds: acquire this frame's slot, then commit it; -1 when nothing could be acquired
int present( OutputRing &ring, uint64_t serial )
{
    const PresentClaim claim = ring.acquireForPresent( serial );
    if( !claim.valid() ) return -1;
    if( !ring.endPresent( claim, true ) ) return -2;
    return claim.slot;
}

// a deterministic LCG so a failure replays exactly
struct Lcg
{
    uint32_t s;
    uint32_t next() { s = s * 1664525u + 1013904223u; return s >> 8; }
};

} // namespace

TEST(PlaybackAmazeOffload, PresentStepSkipsTheInlineAmazeWhenThisFramesProducedSlotIsReady)
{
    Counts counts;
    const StepResult result = step( matchingFacts( 41 ), counts );
    ASSERT_TRUE( result.route == Route::ProducedSlot );
    ASSERT_TRUE( result.ok );
    ASSERT_FALSE( result.fellBackInline );
    ASSERT_EQ( 0, counts.inlineAmaze );
    ASSERT_EQ( 1, counts.producedSlot );
}

TEST(PlaybackAmazeOffload, ASteadyPlaybackRunNeverCallsTheInlineAmaze)
{
    // producer writes frame N while the presenter still shows N-1; each present then finds its own frame ready
    OutputRing ring;
    Counts counts;
    for( uint64_t serial = 1; serial <= 600; ++serial )
    {
        const WriteClaim claim = ring.beginWrite( serial );
        ASSERT_TRUE( claim.valid() );
        ASSERT_TRUE( claim.slot != ring.presenting() );
        ASSERT_TRUE( ring.endWrite( claim, true ) );
        const int shown = present( ring, serial );
        ASSERT_EQ( claim.slot, shown );
        PresentFacts facts = matchingFacts( serial );
        facts.producedSlotSerial = ring.serial( shown );
        const StepResult result = step( facts, counts );
        ASSERT_TRUE( result.route == Route::ProducedSlot );
    }
    ASSERT_EQ( 0, counts.inlineAmaze );
    ASSERT_EQ( 600, counts.producedSlot );
}

TEST(PlaybackAmazeOffload, EveryNonMatchingPresentTakesTheInlineRouteOnce)
{
    struct Case { const char *name; PresentFacts facts; };
    std::vector<Case> cases;
    { PresentFacts f = matchingFacts( 7 ); f.validationProbe = true; cases.push_back( { "validation probe", f } ); }
    { PresentFacts f = matchingFacts( 7 ); f.producedSlotReady = false; cases.push_back( { "no slot ready", f } ); }
    { PresentFacts f = matchingFacts( 7 ); f.producedSlotSerial = 6; cases.push_back( { "older frame in slot", f } ); }
    { PresentFacts f = matchingFacts( 7 ); f.producedSlotSerial = 8; cases.push_back( { "newer frame in slot", f } ); }
    { PresentFacts f = matchingFacts( 7 ); f.producedSlotSizeMatches = false; cases.push_back( { "size changed", f } ); }
    { PresentFacts f = matchingFacts( 0 ); cases.push_back( { "serial zero is never a match", f } ); }
    for( const Case &c : cases )
    {
        Counts counts;
        const StepResult result = step( c.facts, counts );
        ASSERT_TRUE( result.route == Route::InlineAmaze );
        ASSERT_EQ( 1, counts.inlineAmaze );
        ASSERT_EQ( 0, counts.producedSlot );
    }
}

// r3b A1 (adversary ebac13c3): GpuDisplayWindow's present runs `warmOutputReused || gpuAmaze...`, so a verified warm
// reuse runs zero kernels. The seam must keep that bypass on every switch / probe / slot combination.
TEST(PlaybackAmazeOffload, AVerifiedWarmReuseRunsNoKernelAndNoSlotCopy)
{
    // the adversary's input: PresentFacts{true,false,true,true,7,7,true}
    PresentFacts facts;
    facts.offloadEnabled = true;
    facts.validationProbe = false;
    facts.warmOutputReused = true;
    facts.producedSlotReady = true;
    facts.producedSlotSerial = 7;
    facts.presentSerial = 7;
    facts.producedSlotSizeMatches = true;
    for( int variant = 0; variant < 8; ++variant )
    {
        PresentFacts f = facts;
        f.offloadEnabled = ( variant & 1 ) == 0;   // kill switch on and off: today's bypass either way
        f.validationProbe = ( variant & 2 ) != 0;
        f.producedSlotReady = ( variant & 4 ) == 0;
        Counts counts;
        const StepResult result = step( f, counts, /*slotPresentOk*/ true, /*inlineOk*/ false );
        ASSERT_TRUE( result.route == Route::WarmReuse );
        ASSERT_TRUE( result.ok );
        ASSERT_FALSE( result.fellBackInline );
        ASSERT_EQ( 0, counts.inlineAmaze );
        ASSERT_EQ( 0, counts.producedSlot );
    }
}

// r3b A2 (adversary ebac13c3): a Ready slot for the requested frame serves that present, even when a newer frame is
// Ready too, and the newer frame stays Ready for its own present.
TEST(PlaybackAmazeOffload, APresentGetsTheSlotOfItsOwnFrameNotTheNewestReadyOne)
{
    OutputRing ring;
    const WriteClaim c41 = ring.beginWrite( 41 );
    ASSERT_TRUE( ring.endWrite( c41, true ) );
    const WriteClaim c42 = ring.beginWrite( 42 );
    ASSERT_TRUE( ring.endWrite( c42, true ) );
    ASSERT_TRUE( c41.slot != c42.slot );

    // the adversary's present: serial 41, PresentFacts{true,false,false,true,41,41,true}, a copy callback that
    // acquires for its present and copies only when the acquired slot holds frame 41
    PresentFacts facts = matchingFacts( 41 );
    Counts counts;
    int copiedSlot = -1;
    const StepResult result = presentStep(
        ring,
        facts,
        [&]() { ++counts.inlineAmaze; return true; },
        [&]() {
            ++counts.producedSlot;
            return presentProducedSlotFromRing( ring, 41, [&]( int slot ) {
                if( ring.serial( slot ) != 41 ) return false;
                copiedSlot = slot;
                return true;
            } );
        } );
    ASSERT_TRUE( result.route == Route::ProducedSlot );
    ASSERT_TRUE( result.ok );
    ASSERT_FALSE( result.fellBackInline );
    ASSERT_EQ( 0, counts.inlineAmaze );
    ASSERT_EQ( c41.slot, copiedSlot );
    ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Presenting );
    ASSERT_TRUE( ring.state( c42.slot ) == SlotState::Ready );
    ASSERT_EQ( 42u, static_cast<unsigned>( ring.serial( c42.slot ) ) );

    // frame 42's own present then takes its slot and frees 41's
    ASSERT_EQ( c42.slot, present( ring, 42 ) );
    ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Free );

    // an older Ready frame is superseded by a newer present; an unknown or already shown serial changes nothing
    OutputRing older;
    const WriteClaim o5 = older.beginWrite( 5 );
    ASSERT_TRUE( older.endWrite( o5, true ) );
    ASSERT_FALSE( older.acquireForPresent( 6 ).valid() );
    ASSERT_TRUE( older.state( o5.slot ) == SlotState::Ready );
    ASSERT_FALSE( older.acquireForPresent( 0 ).valid() );
    ASSERT_EQ( o5.slot, present( older, 5 ) );
    ASSERT_FALSE( older.acquireForPresent( 5 ).valid() );
    // two Ready frames older than the present: both superseded, the present takes its own
    OutputRing two;
    const WriteClaim t1 = two.beginWrite( 1 );
    ASSERT_TRUE( two.endWrite( t1, true ) );
    const WriteClaim t2 = two.beginWrite( 2 );
    ASSERT_TRUE( two.endWrite( t2, true ) );
    ASSERT_EQ( t2.slot, present( two, 2 ) );
    ASSERT_TRUE( two.state( t1.slot ) == SlotState::Free );
}

// r3b fix 2, adversary 5974ba05 A1: a failed present keeps the frame shown before. The adversary's input: show 41,
// produce 42, present 42 with PresentFacts{true,false,false,true,42,42,true}, a copy that fails and an inline call
// that fails too; then retry acquireForPresent(42), or let the producer begin 43.
TEST(PlaybackAmazeOffload, AFailedPresentKeepsTheFrameShownBefore)
{
    for( int afterwards = 0; afterwards < 2; ++afterwards )
    {
        OutputRing ring;
        const WriteClaim c41 = ring.beginWrite( 41 );
        ASSERT_TRUE( ring.endWrite( c41, true ) );
        ASSERT_EQ( c41.slot, present( ring, 41 ) );
        const WriteClaim c42 = ring.beginWrite( 42 );
        ASSERT_TRUE( ring.endWrite( c42, true ) );

        Counts counts;
        int copyAttempts = 0;
        const StepResult result = presentStep(
            ring,
            matchingFacts( 42 ),
            [&]() { ++counts.inlineAmaze; return false; },
            [&]() {
                ++counts.producedSlot;
                return presentProducedSlotFromRing( ring, 42, [&]( int slot ) {
                    ++copyAttempts;
                    // while the slot is copied, the producer can take a spare free slot, never it nor the slot shown
                    ASSERT_TRUE( ring.state( slot ) == SlotState::Acquired );
                    const WriteClaim spare = ring.beginWrite( 43 );
                    ASSERT_TRUE( spare.valid() );
                    ASSERT_TRUE( spare.slot != slot && spare.slot != c41.slot );
                    ASSERT_FALSE( ring.beginWrite( 44 ).valid() );
                    ASSERT_TRUE( ring.endWrite( spare, false ) );
                    return false;
                } );
            } );
        ASSERT_FALSE( result.ok );
        ASSERT_TRUE( result.fellBackInline );
        ASSERT_EQ( 1, counts.inlineAmaze );
        ASSERT_EQ( 1, copyAttempts );
        ASSERT_EQ( c41.slot, ring.presenting() );
        ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Presenting );
        ASSERT_EQ( 41u, static_cast<unsigned>( ring.serial( c41.slot ) ) );
        ASSERT_TRUE( ring.state( c42.slot ) == SlotState::Ready );
        ASSERT_EQ( -1, ring.acquired() );

        if( afterwards == 0 )
        {
            // the retry takes frame 42 and frees 41's slot only once its copy succeeds
            ASSERT_EQ( c42.slot, present( ring, 42 ) );
            ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Free );
        }
        else
        {
            // the producer fills free slots first, then supersedes oldest Ready (42), never Presenting (41)
            const WriteClaim c43 = ring.beginWrite( 43 );
            ASSERT_TRUE( c43.valid() );
            ASSERT_TRUE( c43.slot != c41.slot );
            ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Presenting );
            ASSERT_TRUE( ring.endWrite( c43, true ) );
            for( uint64_t s = 44; s < 43u + static_cast<uint64_t>( OutputRing::kSlots - 2 ); ++s )
            {
                const WriteClaim extra = ring.beginWrite( s );
                ASSERT_TRUE( extra.valid() );
                ASSERT_TRUE( extra.slot != c41.slot );
                ASSERT_TRUE( ring.endWrite( extra, true ) );
            }
            const WriteClaim supersedeOldest = ring.beginWrite( 100 );
            ASSERT_TRUE( supersedeOldest.valid() );
            ASSERT_EQ( c42.slot, supersedeOldest.slot );
            ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Presenting );
        }
    }

    // endPresent only commits the pending acquisition, once; a second acquisition waits for it
    OutputRing ring;
    const WriteClaim a = ring.beginWrite( 1 );
    ASSERT_TRUE( ring.endWrite( a, true ) );
    PresentClaim bogus;
    bogus.slot = a.slot;
    bogus.ticket = 1;
    ASSERT_FALSE( ring.endPresent( bogus, true ) );
    const PresentClaim got = ring.acquireForPresent( 1 );
    ASSERT_EQ( a.slot, got.slot );
    ASSERT_TRUE( got.valid() );
    ASSERT_FALSE( ring.acquireForPresent( 1 ).valid() );
    PresentClaim wrongSlot = got;
    wrongSlot.slot = 1 - got.slot;
    ASSERT_FALSE( ring.endPresent( wrongSlot, true ) );
    wrongSlot.slot = -1;
    ASSERT_FALSE( ring.endPresent( wrongSlot, true ) );
    wrongSlot.slot = OutputRing::kSlots;
    ASSERT_FALSE( ring.endPresent( wrongSlot, true ) );
    ASSERT_TRUE( ring.endPresent( got, true ) );
    ASSERT_FALSE( ring.endPresent( got, true ) );
    ASSERT_EQ( got.slot, ring.presenting() );
}

// r3b fix 3, adversary e8a553fe A1 + siblings (:265 WarmReuse, :270 InlineAmaze, :277 inline fallback):
// when a frame is displayed outside a ring slot (inline fallback, inline route, or warm reuse), the ring updates the
// frame shown and frees obsolete Presenting / Ready slots.
TEST(PlaybackAmazeOffload, AnInlineOrWarmPresentTracksTheFrameShownAndFreesObsoleteSlots)
{
    // A1 exact input: show 41 in slot 0, produce 42 in slot 1, produced copy fails, inline displays 42 and succeeds
    {
        OutputRing ring;
        const WriteClaim c41 = ring.beginWrite( 41 );
        ASSERT_TRUE( ring.endWrite( c41, true ) );
        ASSERT_EQ( c41.slot, present( ring, 41 ) );
        const WriteClaim c42 = ring.beginWrite( 42 );
        ASSERT_TRUE( ring.endWrite( c42, true ) );

        Counts counts;
        const StepResult result = presentStep(
            ring,
            matchingFacts( 42 ),
            [&]() { ++counts.inlineAmaze; return true; },
            [&]() {
                ++counts.producedSlot;
                return presentProducedSlotFromRing( ring, 42, []( int ) { return false; } );
            } );
        ASSERT_TRUE( result.ok );
        ASSERT_TRUE( result.fellBackInline );
        ASSERT_EQ( 1, counts.inlineAmaze );
        ASSERT_EQ( -1, ring.presenting() );
        ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Free );
        ASSERT_TRUE( ring.state( c42.slot ) == SlotState::Free );
        ASSERT_FALSE( ring.acquireForPresent( 42 ).valid() );
        const WriteClaim c43 = ring.beginWrite( 43 );
        ASSERT_TRUE( c43.valid() );
        ASSERT_TRUE( ring.endWrite( c43, false ) );
    }

    // sibling :270 (InlineAmaze) and :265 (WarmReuse)
    for( const bool warm : { false, true } )
    {
        OutputRing ring;
        const WriteClaim c41 = ring.beginWrite( 41 );
        ASSERT_TRUE( ring.endWrite( c41, true ) );
        ASSERT_EQ( c41.slot, present( ring, 41 ) );
        const WriteClaim c42 = ring.beginWrite( 42 );
        ASSERT_TRUE( ring.endWrite( c42, true ) );

        PresentFacts facts = matchingFacts( 42 );
        if( warm ) facts.warmOutputReused = true;
        else facts.offloadEnabled = false;

        Counts counts;
        const StepResult result = step( ring, facts, counts );
        ASSERT_TRUE( result.ok );
        ASSERT_EQ( -1, ring.presenting() );
        ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Free );
        ASSERT_TRUE( ring.state( c42.slot ) == SlotState::Free );
        ASSERT_FALSE( ring.acquireForPresent( 42 ).valid() );
        ASSERT_FALSE( ring.beginWrite( 42 ).valid() );
        ASSERT_TRUE( ring.beginWrite( 43 ).valid() );
    }

    // failed inline route must NOT drop the previously shown frame
    {
        OutputRing ring;
        const WriteClaim c41 = ring.beginWrite( 41 );
        ASSERT_TRUE( ring.endWrite( c41, true ) );
        ASSERT_EQ( c41.slot, present( ring, 41 ) );
        const WriteClaim c42 = ring.beginWrite( 42 );
        ASSERT_TRUE( ring.endWrite( c42, true ) );

        PresentFacts facts = matchingFacts( 42 );
        facts.offloadEnabled = false;
        Counts counts;
        const StepResult failed = step( ring, facts, counts, true, /*inlineOk*/ false );
        ASSERT_FALSE( failed.ok );
        ASSERT_EQ( c41.slot, ring.presenting() );
        ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Presenting );
        ASSERT_TRUE( ring.state( c42.slot ) == SlotState::Ready );
    }
}

// r3b fix 3, adversary e8a553fe A2-A5 (advisories): ticketed PresentClaim, reset during copy, non-copyable ring,
// and exception-safe give-back on throwing copySlot.
TEST(PlaybackAmazeOffload, PresentClaimsAreTicketedAndCopyWrapperIsResetAndExceptionSafe)
{
    static_assert( !std::is_copy_constructible<OutputRing>::value, "OutputRing must not be copyable" );
    static_assert( !std::is_copy_assignable<OutputRing>::value, "OutputRing must not be copy-assignable" );
    static_assert( !std::is_move_constructible<OutputRing>::value, "OutputRing must not be movable" );
    static_assert( !std::is_move_assignable<OutputRing>::value, "OutputRing must not be move-assignable" );

    // A2: stale PresentClaim from a failed copy, after reset(), or from another ring is refused
    OutputRing ring;
    const WriteClaim c42 = ring.beginWrite( 42 );
    ASSERT_TRUE( ring.endWrite( c42, true ) );
    const PresentClaim first = ring.acquireForPresent( 42 );
    ASSERT_TRUE( first.valid() );
    ASSERT_TRUE( ring.endPresent( first, false ) );
    const PresentClaim retry = ring.acquireForPresent( 42 );
    ASSERT_TRUE( retry.valid() );
    ASSERT_EQ( first.slot, retry.slot );
    ASSERT_TRUE( first.ticket != retry.ticket );
    ASSERT_FALSE( ring.endPresent( first, true ) );
    ASSERT_TRUE( ring.state( retry.slot ) == SlotState::Acquired );
    ASSERT_TRUE( ring.endPresent( retry, true ) );

    OutputRing other;
    const WriteClaim o1 = other.beginWrite( 1 );
    ASSERT_TRUE( other.endWrite( o1, true ) );
    const PresentClaim fromOther = other.acquireForPresent( 1 );
    ring.reset();
    const WriteClaim c43 = ring.beginWrite( 43 );
    ASSERT_TRUE( ring.endWrite( c43, true ) );
    const PresentClaim onRing = ring.acquireForPresent( 43 );
    ASSERT_EQ( fromOther.slot, onRing.slot );
    ASSERT_FALSE( ring.endPresent( fromOther, true ) );
    ASSERT_TRUE( ring.endPresent( onRing, true ) );

    // K6 #1 (reset during copy): endPresent refuses, presentStep marks invalidatedByReset without running inline
    // fallback or calling noteShown on the reset ring, and the new session can cleanly write & present frame 1.
    OutputRing resetRing;
    const WriteClaim r42 = resetRing.beginWrite( 42 );
    ASSERT_TRUE( resetRing.endWrite( r42, true ) );
    Counts resetCounts;
    const uint64_t genBefore = resetRing.resetGeneration();
    const StepResult resetResult = presentStep(
        resetRing,
        matchingFacts( 42 ),
        [&]() { ++resetCounts.inlineAmaze; return true; },
        [&]() {
            ++resetCounts.producedSlot;
            return presentProducedSlotFromRing( resetRing, 42, [&]( int ) {
                resetRing.reset();
                return true;
            } );
        } );
    ASSERT_FALSE( resetResult.ok );
    ASSERT_FALSE( resetResult.fellBackInline );
    ASSERT_TRUE( resetResult.invalidatedByReset );
    ASSERT_EQ( 0, resetCounts.inlineAmaze );
    ASSERT_EQ( -1, resetRing.presenting() );
    ASSERT_EQ( 0u, static_cast<unsigned>( resetRing.shownSerial() ) );
    ASSERT_TRUE( resetRing.resetGeneration() > genBefore );
    const WriteClaim newSession1 = resetRing.beginWrite( 1 );
    ASSERT_TRUE( newSession1.valid() );
    ASSERT_TRUE( resetRing.endWrite( newSession1, true ) );
    ASSERT_EQ( newSession1.slot, present( resetRing, 1 ) );

    // reset during inline fallback also avoids poisoning the new ring
    OutputRing inlineResetRing;
    const WriteClaim ir42 = inlineResetRing.beginWrite( 42 );
    ASSERT_TRUE( inlineResetRing.endWrite( ir42, true ) );
    const StepResult inlineResetResult = presentStep(
        inlineResetRing,
        matchingFacts( 42 ),
        [&]() { inlineResetRing.reset(); return true; },
        [&]() { return presentProducedSlotFromRing( inlineResetRing, 42, []( int ) { return false; } ); } );
    ASSERT_FALSE( inlineResetResult.ok );
    ASSERT_TRUE( inlineResetResult.invalidatedByReset );
    ASSERT_EQ( 0u, static_cast<unsigned>( inlineResetRing.shownSerial() ) );
    ASSERT_TRUE( inlineResetRing.beginWrite( 1 ).valid() );

    // K6 #2 (superseded endWrite): beginWrite(42) -> noteShown(42/44) -> endWrite(claim, true) retires the claim and
    // releases the slot to Free instead of publishing a dead Ready slot, while a newer write becomes Ready.
    {
        OutputRing sup;
        const WriteClaim w42 = sup.beginWrite( 42 );
        ASSERT_TRUE( w42.valid() );
        sup.noteShown( 42 );
        ASSERT_TRUE( sup.endWrite( w42, true ) );
        ASSERT_TRUE( sup.state( w42.slot ) == SlotState::Free );
        ASSERT_EQ( 0u, static_cast<unsigned>( sup.serial( w42.slot ) ) );
        ASSERT_FALSE( sup.acquireForPresent( 42 ).valid() );

        const WriteClaim w43 = sup.beginWrite( 43 );
        ASSERT_TRUE( w43.valid() );
        sup.noteShown( 44 );
        ASSERT_TRUE( sup.endWrite( w43, true ) );
        ASSERT_TRUE( sup.state( w43.slot ) == SlotState::Free );
        ASSERT_EQ( 0u, static_cast<unsigned>( sup.serial( w43.slot ) ) );
        ASSERT_FALSE( sup.acquireForPresent( 43 ).valid() );

        const WriteClaim w45 = sup.beginWrite( 45 );
        ASSERT_TRUE( w45.valid() );
        ASSERT_TRUE( sup.endWrite( w45, true ) );
        ASSERT_TRUE( sup.state( w45.slot ) == SlotState::Ready );
        ASSERT_EQ( w45.slot, present( sup, 45 ) );
    }

    // 919f6f54/A1 + Codex delta K6 #1/#2: supersession during copy (ok=true, ok=false, and exception unwind) frees
    // the obsolete slot instead of returning it to Ready, suppresses inline fallback in presentStep, and preserves a
    // newer Presenting slot.
    for( const int copyMode : { 0, 1, 2 } )   // 0=returns true, 1=returns false, 2=throws
    {
        OutputRing supAcq;
        const WriteClaim w41 = supAcq.beginWrite( 41 );
        ASSERT_TRUE( supAcq.endWrite( w41, true ) );
        Counts supCounts;
        bool threw = false;
        StepResult supRes;
        try
        {
            supRes = presentStep(
                supAcq,
                matchingFacts( 41 ),
                [&]() { ++supCounts.inlineAmaze; return true; },
                [&]() {
                    ++supCounts.producedSlot;
                    return presentProducedSlotFromRing( supAcq, 41, [&]( int ) -> bool {
                        supAcq.noteShown( 42 );
                        if( copyMode == 2 ) throw 1;
                        return copyMode == 0;
                    } );
                } );
        }
        catch( int )
        {
            threw = true;
        }
        ASSERT_EQ( copyMode == 2, threw );
        if( copyMode != 2 )
        {
            ASSERT_FALSE( supRes.ok );
            ASSERT_FALSE( supRes.fellBackInline );
            ASSERT_TRUE( supRes.superseded );
        }
        ASSERT_EQ( 0, supCounts.inlineAmaze );
        ASSERT_EQ( -1, supAcq.acquired() );
        ASSERT_EQ( -1, supAcq.presenting() );
        ASSERT_TRUE( supAcq.state( w41.slot ) == SlotState::Free );
        ASSERT_EQ( 0u, static_cast<unsigned>( supAcq.serial( w41.slot ) ) );
        ASSERT_EQ( 42u, static_cast<unsigned>( supAcq.shownSerial() ) );
    }

    // Newer Presenting slot (42) is preserved when an older produced present (41) enters presentStep
    {
        OutputRing newerShown;
        const WriteClaim w42 = newerShown.beginWrite( 42 );
        ASSERT_TRUE( newerShown.endWrite( w42, true ) );
        ASSERT_EQ( w42.slot, present( newerShown, 42 ) );
        Counts newerCounts;
        const StepResult res41 = presentStep(
            newerShown,
            matchingFacts( 41 ),
            [&]() { ++newerCounts.inlineAmaze; return true; },
            [&]() {
                ++newerCounts.producedSlot;
                return presentProducedSlotFromRing( newerShown, 41, []( int ) { return true; } );
            } );
        ASSERT_FALSE( res41.ok );
        ASSERT_FALSE( res41.fellBackInline );
        ASSERT_TRUE( res41.superseded );
        ASSERT_EQ( 0, newerCounts.inlineAmaze );
        ASSERT_EQ( w42.slot, newerShown.presenting() );
        ASSERT_TRUE( newerShown.state( w42.slot ) == SlotState::Presenting );
        ASSERT_EQ( 42u, static_cast<unsigned>( newerShown.shownSerial() ) );

        // noteShown(41) also does not clobber Presenting 42
        newerShown.noteShown( 41 );
        ASSERT_EQ( w42.slot, newerShown.presenting() );
        ASSERT_TRUE( newerShown.state( w42.slot ) == SlotState::Presenting );
    }

    // Direct endPresent(claim, false) after supersession also frees the obsolete slot
    {
        OutputRing direct;
        const WriteClaim w41 = direct.beginWrite( 41 );
        ASSERT_TRUE( direct.endWrite( w41, true ) );
        const PresentClaim p41 = direct.acquireForPresent( 41 );
        ASSERT_TRUE( p41.valid() );
        direct.noteShown( 42 );
        ASSERT_FALSE( direct.endPresent( p41, false ) );
        ASSERT_EQ( -1, direct.acquired() );
        ASSERT_TRUE( direct.state( p41.slot ) == SlotState::Free );
        ASSERT_EQ( 0u, static_cast<unsigned>( direct.serial( p41.slot ) ) );
    }

    // A5: throwing copySlot rolls back Acquired -> Ready so retry and producer both still work
    OutputRing throwRing;
    const WriteClaim t41 = throwRing.beginWrite( 41 );
    ASSERT_TRUE( throwRing.endWrite( t41, true ) );
    ASSERT_EQ( t41.slot, present( throwRing, 41 ) );
    const WriteClaim t42 = throwRing.beginWrite( 42 );
    ASSERT_TRUE( throwRing.endWrite( t42, true ) );
    std::function<bool( int )> emptyCopy;
    bool caught = false;
    try
    {
        presentStep(
            throwRing,
            matchingFacts( 42 ),
            []() { return true; },
            [&]() { return presentProducedSlotFromRing( throwRing, 42, emptyCopy ); } );
    }
    catch( const std::bad_function_call & )
    {
        caught = true;
    }
    ASSERT_TRUE( caught );
    ASSERT_EQ( -1, throwRing.acquired() );
    ASSERT_TRUE( throwRing.state( t42.slot ) == SlotState::Ready );
    ASSERT_EQ( t41.slot, throwRing.presenting() );
    ASSERT_EQ( t42.slot, present( throwRing, 42 ) );
    ASSERT_TRUE( throwRing.beginWrite( 43 ).valid() );
}

// r3b A3 (adversary ebac13c3, advisory): a completion of a claim reset() dropped cannot mark a later claim Ready.
TEST(PlaybackAmazeOffload, ACompletionOfAClaimResetDroppedIsRefused)
{
    // the adversary's input: s=beginWrite(7); reset(); t=beginWrite(8); the old endWrite(s,true) arrives first
    OutputRing ring;
    const WriteClaim s = ring.beginWrite( 7 );
    ASSERT_TRUE( s.valid() );
    ring.reset();
    const WriteClaim t = ring.beginWrite( 8 );
    ASSERT_TRUE( t.valid() );
    ASSERT_EQ( s.slot, t.slot );
    ASSERT_FALSE( ring.endWrite( s, true ) );
    ASSERT_TRUE( ring.state( t.slot ) == SlotState::Writing );
    ASSERT_FALSE( ring.acquireForPresent( 8 ).valid() );
    ASSERT_TRUE( ring.endWrite( t, true ) );
    ASSERT_EQ( t.slot, present( ring, 8 ) );
    // a failed completion of a dropped claim cannot free the live write either
    const WriteClaim u = ring.beginWrite( 9 );
    ring.reset();
    const WriteClaim v = ring.beginWrite( 10 );
    ASSERT_FALSE( ring.endWrite( u, false ) );
    ASSERT_TRUE( ring.state( v.slot ) == SlotState::Writing );
    ASSERT_EQ( 10u, static_cast<unsigned>( ring.serial( v.slot ) ) );

    // r3b fix 2, adversary 5974ba05 A2 (advisory): a claim of another ring never completes this ring's write, also
    // when both claims carry the same slot (tickets are process-wide); the same-object variant r = OutputRing{} too
    OutputRing ringA;
    OutputRing ringB;
    const WriteClaim fromA = ringA.beginWrite( 7 );
    const WriteClaim fromB = ringB.beginWrite( 8 );
    ASSERT_EQ( fromA.slot, fromB.slot );
    ASSERT_TRUE( fromA.ticket != fromB.ticket );
    ASSERT_FALSE( ringB.endWrite( fromA, true ) );
    ASSERT_FALSE( ringB.endWrite( fromA, false ) );
    ASSERT_TRUE( ringB.state( fromB.slot ) == SlotState::Writing );
}

// r3b fix 2, adversary 5974ba05 A4 and A5 (advisories): frame serials in a ring are unique, and a claim naming an
// impossible slot is never valid
TEST(PlaybackAmazeOffload, FramesAreUniqueAndClaimsNameARealSlot)
{
    // the A4 input: begin and complete serial 7 twice, then acquire 7 twice
    OutputRing ring;
    const WriteClaim first = ring.beginWrite( 7 );
    ASSERT_TRUE( ring.endWrite( first, true ) );
    ASSERT_FALSE( ring.beginWrite( 7 ).valid() );
    ASSERT_FALSE( ring.beginWrite( 6 ).valid() );
    ASSERT_EQ( first.slot, present( ring, 7 ) );
    ASSERT_FALSE( ring.acquireForPresent( 7 ).valid() );
    for( int s = 0; s < OutputRing::kSlots; ++s )
    {
        if( ring.state( s ) == SlotState::Ready ) ASSERT_TRUE( ring.serial( s ) > 7 );
    }
    // a failed write frees its serial for a retry of the same frame
    const WriteClaim eight = ring.beginWrite( 8 );
    ASSERT_TRUE( ring.endWrite( eight, false ) );
    const WriteClaim eightAgain = ring.beginWrite( 8 );
    ASSERT_TRUE( eightAgain.valid() );

    WriteClaim impossible;
    impossible.slot = OutputRing::kSlots;
    impossible.ticket = 1;
    ASSERT_FALSE( impossible.valid() );
    ASSERT_FALSE( ring.endWrite( impossible, true ) );
    impossible.slot = -1;
    ASSERT_FALSE( impossible.valid() );
}

TEST(PlaybackAmazeOffload, AFailedSlotPresentFallsBackToTheInlineCallExactlyOnce)
{
    Counts counts;
    const StepResult result = step( matchingFacts( 9 ), counts, /*slotPresentOk*/ false );
    ASSERT_TRUE( result.route == Route::ProducedSlot );
    ASSERT_TRUE( result.fellBackInline );
    ASSERT_TRUE( result.ok );
    ASSERT_EQ( 1, counts.producedSlot );
    ASSERT_EQ( 1, counts.inlineAmaze );

    Counts both;
    const StepResult failed = step( matchingFacts( 9 ), both, false, false );
    ASSERT_FALSE( failed.ok );
    ASSERT_EQ( 1, both.inlineAmaze );
}

TEST(PlaybackAmazeOffload, TheProducerNeverClaimsThePresentedSlotWhileItIsShown)
{
    OutputRing ring;
    const WriteClaim first = ring.beginWrite( 1 );
    ASSERT_EQ( 0, first.slot );
    ASSERT_TRUE( ring.endWrite( first, true ) );
    ASSERT_EQ( first.slot, present( ring, 1 ) );
    // frame 2 is written while frame 1 is shown
    const WriteClaim second = ring.beginWrite( 2 );
    ASSERT_TRUE( second.valid() );
    ASSERT_TRUE( second.slot != first.slot );
    ASSERT_TRUE( ring.state( second.slot ) == SlotState::Writing );
    // a present before the write ends gets nothing new and keeps showing frame 1
    ASSERT_FALSE( ring.acquireForPresent( 2 ).valid() );
    ASSERT_EQ( first.slot, ring.presenting() );
    ASSERT_TRUE( ring.state( first.slot ) == SlotState::Presenting );
    // a second write cannot start while one is in flight (one producer, two slots)
    ASSERT_FALSE( ring.beginWrite( 3 ).valid() );
    ASSERT_TRUE( ring.endWrite( second, true ) );
    ASSERT_EQ( second.slot, present( ring, 2 ) );
    ASSERT_TRUE( ring.state( first.slot ) == SlotState::Free );
    ASSERT_EQ( first.slot, ring.beginWrite( 3 ).slot );
}

TEST(PlaybackAmazeOffload, TheRingNeverHandsThePresenterTheSlotBeingWritten)
{
    for( uint32_t seed = 1; seed <= 64; ++seed )
    {
        OutputRing ring;
        Lcg lcg { seed };
        WriteClaim writing;
        uint64_t nextSerial = 1;
        uint64_t lastShownSerial = 0;
        for( int op = 0; op < 4000; ++op )
        {
            const uint32_t pick = lcg.next() % 4u;
            if( pick == 0 || pick == 1 )
            {
                const int presentingBefore = ring.presenting();
                const WriteClaim claim = ring.beginWrite( nextSerial );
                if( writing.valid() )
                {
                    ASSERT_FALSE( claim.valid() );
                    continue;
                }
                ASSERT_TRUE( claim.valid() && claim.slot < OutputRing::kSlots );
                ASSERT_TRUE( claim.slot != presentingBefore );
                ASSERT_EQ( presentingBefore, ring.presenting() );
                ASSERT_TRUE( ring.state( claim.slot ) == SlotState::Writing );
                writing = claim;
                ++nextSerial;
            }
            else if( pick == 2 )
            {
                if( !writing.valid() ) continue;
                const bool ok = ( lcg.next() % 5u ) != 0u;
                ASSERT_TRUE( ring.endWrite( writing, ok ) );
                ASSERT_TRUE( ring.state( writing.slot ) == ( ok ? SlotState::Ready : SlotState::Free ) );
                writing = WriteClaim();
            }
            else
            {
                // ask for a recent frame: the newest claimed, or one or two before it
                const uint64_t back = lcg.next() % 3u;
                const uint64_t wanted = nextSerial > back + 1 ? nextSerial - 1 - back : 0;
                int readyMatch = -1;
                for( int s = 0; s < OutputRing::kSlots; ++s )
                {
                    if( ring.state( s ) == SlotState::Ready && ring.serial( s ) == wanted ) readyMatch = s;
                }
                const bool expectShown = wanted != 0 && readyMatch >= 0 && wanted > lastShownSerial;
                const int shownBefore = ring.presenting();
                const PresentClaim got = ring.acquireForPresent( wanted );
                ASSERT_EQ( expectShown ? readyMatch : -1, got.slot );
                if( got.valid() )
                {
                    ASSERT_TRUE( !writing.valid() || got.slot != writing.slot );
                    ASSERT_TRUE( ring.state( got.slot ) == SlotState::Acquired );
                    ASSERT_EQ( shownBefore, ring.presenting() );
                    const bool copied = ( lcg.next() % 5u ) != 0u;
                    ASSERT_TRUE( ring.endPresent( got, copied ) );
                    ASSERT_TRUE( ring.serial( got.slot ) == wanted );
                    if( copied )
                    {
                        ASSERT_TRUE( ring.state( got.slot ) == SlotState::Presenting );
                        ASSERT_EQ( got.slot, ring.presenting() );
                        lastShownSerial = wanted;
                        for( int s = 0; s < OutputRing::kSlots; ++s )
                        {
                            if( ring.state( s ) == SlotState::Ready ) ASSERT_TRUE( ring.serial( s ) > wanted );
                        }
                    }
                    else
                    {
                        // a failed copy keeps the frame shown before, and the frame stays Ready for a retry
                        ASSERT_TRUE( ring.state( got.slot ) == SlotState::Ready );
                        ASSERT_EQ( shownBefore, ring.presenting() );
                        if( shownBefore >= 0 )
                            ASSERT_TRUE( ring.state( shownBefore ) == SlotState::Presenting );
                    }
                    ASSERT_EQ( -1, ring.acquired() );
                }
            }
            // invariants after every op: at most one slot presenting, at most one writing, and never the same slot
            int presentingCount = 0;
            int writingCount = 0;
            for( int s = 0; s < OutputRing::kSlots; ++s )
            {
                if( ring.state( s ) == SlotState::Presenting ) ++presentingCount;
                if( ring.state( s ) == SlotState::Writing ) ++writingCount;
            }
            ASSERT_TRUE( presentingCount <= 1 );
            ASSERT_TRUE( writingCount <= 1 );
            if( writing.valid() ) ASSERT_TRUE( ring.state( writing.slot ) == SlotState::Writing );
            if( ring.presenting() >= 0 ) ASSERT_TRUE( ring.state( ring.presenting() ) == SlotState::Presenting );
        }
    }
}

TEST(PlaybackAmazeOffload, EndWriteRejectsASlotThatIsNotBeingWritten)
{
    OutputRing ring;
    WriteClaim bogus;
    ASSERT_FALSE( ring.endWrite( bogus, true ) );
    bogus.slot = 0;
    bogus.ticket = 1;
    ASSERT_FALSE( ring.endWrite( bogus, true ) );
    bogus.slot = -1;
    ASSERT_FALSE( ring.endWrite( bogus, true ) );
    bogus.slot = OutputRing::kSlots;
    ASSERT_FALSE( ring.endWrite( bogus, true ) );
    ASSERT_FALSE( ring.beginWrite( 0 ).valid() );   // 0 is never a frame serial
    const WriteClaim claim = ring.beginWrite( 1 );
    ASSERT_TRUE( ring.endWrite( claim, true ) );
    ASSERT_FALSE( ring.endWrite( claim, true ) );
    ASSERT_EQ( claim.slot, present( ring, 1 ) );
    ASSERT_FALSE( ring.endWrite( claim, true ) );
    ring.reset();
    ASSERT_EQ( -1, ring.presenting() );
    for( int s = 0; s < OutputRing::kSlots; ++s ) ASSERT_TRUE( ring.state( s ) == SlotState::Free );
}

TEST(PlaybackAmazeOffload, TheKillSwitchRestoresTheSynchronousInlineCall)
{
    ASSERT_TRUE( std::string( kEnvName ) == "MLVAPP_PLAYBACK_AMAZE_OFFLOAD" );
    // default and anything outside the exact off set: the new path is on
    for( const char *on : { static_cast<const char *>( nullptr ), "", "1", "on", "true", "yes", "garbage" } )
        ASSERT_TRUE( enabledFromEnvValue( on ) );
    for( const char *off : { "0", "off", "false", "no", " OFF " } )
    {
        ASSERT_FALSE( enabledFromEnvValue( off ) );
        PresentFacts facts = matchingFacts( 12 );
        facts.offloadEnabled = enabledFromEnvValue( off );
        Counts counts;
        const StepResult result = step( facts, counts );
        ASSERT_TRUE( result.route == Route::InlineAmaze );
        ASSERT_FALSE( result.fellBackInline );
        ASSERT_EQ( 1, counts.inlineAmaze );
        ASSERT_EQ( 0, counts.producedSlot );
    }
}

TEST(PlaybackAmazeOffload, UnverifiedWaitAndReleaseFailurePreserveTokenUntilRecovery)
{
    uint64_t token = 0xA1B2C3ULL;
    int offloadSlot = 3;
    uint64_t launchSeq = 42;
    bool inputUnverified = true;
    int releaseCalls = 0;

    // 1) Broken launch fence / failed slot wait keeps all fields intact and never releases token.
    ASSERT_FALSE( tryRetireRetainedBayerItem(
        token,
        offloadSlot,
        launchSeq,
        inputUnverified,
        []( int, uint64_t ) { return false; },
        [&]( uint64_t ) { ++releaseCalls; return true; } ) );
    ASSERT_EQ( 0, releaseCalls );
    ASSERT_EQ( 0xA1B2C3ULL, token );
    ASSERT_EQ( 3, offloadSlot );
    ASSERT_EQ( 42ULL, launchSeq );
    ASSERT_TRUE( inputUnverified );

    // 2) Unverified launch without a slot/seq stays unreleasable instead of silently zeroing token.
    int noSlot = -1;
    uint64_t noSeq = 0;
    bool noSlotUnverified = true;
    uint64_t preservedToken = 0xDEAD01ULL;
    ASSERT_FALSE( tryRetireRetainedBayerItem(
        preservedToken,
        noSlot,
        noSeq,
        noSlotUnverified,
        []( int, uint64_t ) { return true; },
        [&]( uint64_t ) { ++releaseCalls; return true; } ) );
    ASSERT_EQ( 0, releaseCalls );
    ASSERT_EQ( 0xDEAD01ULL, preservedToken );
    ASSERT_TRUE( noSlotUnverified );

    // 3) Once waitDeviceSlot succeeds on retry, if releaseToken fails (ring full), slot clears safely
    //    but token remains preserved so it can never strand in the pool.
    ASSERT_FALSE( tryRetireRetainedBayerItem(
        token,
        offloadSlot,
        launchSeq,
        inputUnverified,
        []( int slot, uint64_t seq ) { return slot == 3 && seq == 42; },
        [&]( uint64_t t ) { ++releaseCalls; ASSERT_EQ( 0xA1B2C3ULL, t ); return false; } ) );
    ASSERT_EQ( 1, releaseCalls );
    ASSERT_EQ( 0xA1B2C3ULL, token );
    ASSERT_EQ( -1, offloadSlot );
    ASSERT_EQ( 0ULL, launchSeq );
    ASSERT_FALSE( inputUnverified );

    // 4) Subsequent recovery retry retires token cleanly.
    ASSERT_TRUE( tryRetireRetainedBayerItem(
        token,
        offloadSlot,
        launchSeq,
        inputUnverified,
        []( int, uint64_t ) { return false; },
        [&]( uint64_t t ) { ++releaseCalls; ASSERT_EQ( 0xA1B2C3ULL, t ); return true; } ) );
    ASSERT_EQ( 2, releaseCalls );
    ASSERT_EQ( 0ULL, token );
    ASSERT_EQ( -1, offloadSlot );
    ASSERT_EQ( 0ULL, launchSeq );
    ASSERT_FALSE( inputUnverified );
}

TEST(PlaybackAmazeOffload, RetainedBayerReleaseDrainsOnIdleWorkerWithoutBusySpin)
{
    struct Item
    {
        uint64_t token = 0;
        int offloadSlot = -1;
        uint64_t offloadLaunchSeq = 0;
        bool inputUnverified = false;
    };

    std::mutex mu;
    std::condition_variable cv;
    RetainedBayerReleaseQueue<Item> queue;
    bool stop = false;
    std::atomic<bool> waitSucceeds{ true };
    std::atomic<int> outstanding{ 0 };
    std::atomic<int> drainCalls{ 0 };
    std::atomic<int> waitIterations{ 0 };

    auto drainLocked = [&]( std::unique_lock<std::mutex> &lk ) {
        if( queue.empty() ) return;
        std::vector<Item> pending = queue.takeAll();
        lk.unlock();
        std::vector<Item> failed;
        for( Item &it : pending )
        {
            ++drainCalls;
            const bool ok = tryRetireRetainedBayerItem(
                it.token,
                it.offloadSlot,
                it.offloadLaunchSeq,
                it.inputUnverified,
                [&]( int, uint64_t ) { return waitSucceeds.load(); },
                [&]( uint64_t ) {
                    --outstanding;
                    return true;
                } );
            if( !ok ) failed.push_back( it );
        }
        lk.lock();
        queue.restoreFailed( failed );
    };

    std::thread worker( [&]() {
        std::unique_lock<std::mutex> lk( mu );
        uint64_t seenSeq = 0;
        while( !stop )
        {
            ++waitIterations;
            if( queue.workerShouldDrainBeforeWait( seenSeq ) )
            {
                drainLocked( lk );
                continue;
            }
            cv.wait( lk );
        }
    } );

    // Enqueue 1 release while idle (zero recon requests): worker must wake and retire it.
    {
        std::lock_guard<std::mutex> lk( mu );
        ++outstanding;
        queue.push( Item{ 101ULL, 0, 1ULL, false } );
    }
    cv.notify_one();
    for( int spin = 0; spin < 200 && outstanding.load() > 0; ++spin )
        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    ASSERT_EQ( 0, outstanding.load() );

    // Fail CUDA wait transiently: item stays preserved and worker goes back to sleep without busy-spinning.
    waitSucceeds = false;
    const int itersBeforeFail = waitIterations.load();
    {
        std::lock_guard<std::mutex> lk( mu );
        ++outstanding;
        queue.push( Item{ 202ULL, 1, 2ULL, true } );
    }
    cv.notify_one();
    for( int spin = 0; spin < 100 && drainCalls.load() < 2; ++spin )
        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    std::this_thread::sleep_for( std::chrono::milliseconds( 25 ) );
    const int itersAfterFail = waitIterations.load();
    ASSERT_EQ( 1, outstanding.load() );
    ASSERT_TRUE( ( itersAfterFail - itersBeforeFail ) < 8 );

    // Recovery + another item arrives: worker drains BOTH preserved + new item -> outstanding == 0.
    waitSucceeds = true;
    {
        std::lock_guard<std::mutex> lk( mu );
        ++outstanding;
        queue.push( Item{ 303ULL, 2, 3ULL, false } );
    }
    cv.notify_one();
    for( int spin = 0; spin < 200 && outstanding.load() > 0; ++spin )
        std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    ASSERT_EQ( 0, outstanding.load() );

    {
        std::lock_guard<std::mutex> lk( mu );
        stop = true;
    }
    cv.notify_all();
    worker.join();
    {
        std::lock_guard<std::mutex> lk( mu );
        ASSERT_TRUE( queue.empty() );
    }
}

TEST(PlaybackAmazeOffload, RetainedBayerReleaseDrainsBeforeWarmCancelResetAndStop)
{
    struct Item
    {
        uint64_t token = 0;
        int offloadSlot = -1;
        uint64_t offloadLaunchSeq = 0;
        bool inputUnverified = false;
    };

    RetainedBayerReleaseQueue<Item> queue;
    OutputRing ring;
    const WriteClaim c1 = ring.beginWrite( 1 );
    ASSERT_TRUE( ring.endWrite( c1, true ) );

    std::vector<std::string> events;
    int outstanding = 0;
    auto syncDrain = [&]() {
        std::vector<Item> pending = queue.takeAll();
        std::vector<Item> failed;
        for( Item &it : pending )
        {
            if( tryRetireRetainedBayerItem(
                    it.token,
                    it.offloadSlot,
                    it.offloadLaunchSeq,
                    it.inputUnverified,
                    []( int, uint64_t ) { return true; },
                    [&]( uint64_t t ) {
                        events.push_back( "release:" + std::to_string( t ) );
                        --outstanding;
                        return true;
                    } ) )
            {
                continue;
            }
            failed.push_back( it );
        }
        queue.restoreFailed( failed );
    };

    // 1) Warm path must run drain before warm executes.
    ++outstanding;
    queue.push( Item{ 11ULL, 0, 10ULL, false } );
    syncDrain();
    events.push_back( "warm" );
    ASSERT_EQ( 0, outstanding );
    ASSERT_EQ( std::string( "release:11" ), events[0] );
    ASSERT_EQ( std::string( "warm" ), events[1] );

    // 2) Cancel unconditionally drains BEFORE resetOffloadRing().
    ++outstanding;
    queue.push( Item{ 22ULL, 1, 20ULL, false } );
    syncDrain();
    ring.reset();
    events.push_back( "ring_reset" );
    ASSERT_EQ( 0, outstanding );
    ASSERT_EQ( std::string( "release:22" ), events[2] );
    ASSERT_EQ( std::string( "ring_reset" ), events[3] );

    // 3) Play Stop ordering: invalidate+drain1 -> late in-flight prep releases token -> drain2 leaves outstanding == 0.
    ++outstanding;
    queue.push( Item{ 33ULL, 2, 30ULL, false } );
    syncDrain();
    ++outstanding;
    queue.push( Item{ 44ULL, 3, 40ULL, false } );   // released during drainPlaybackPrepInFlight
    syncDrain();
    ASSERT_EQ( 0, outstanding );
    ASSERT_TRUE( queue.empty() );
}

TEST(PlaybackAmazeOffload, SynchronousDrainBarrierWaitsForActiveWorkerDrain)
{
    struct Item
    {
        uint64_t token = 0;
        int offloadSlot = -1;
        uint64_t offloadLaunchSeq = 0;
        bool inputUnverified = false;
    };

    struct LockAdapter
    {
        std::unique_lock<std::mutex> &lk;
        void unlock() { lk.unlock(); }
        void relock() { lk.lock(); }
    };

    std::mutex mu;
    std::condition_variable drainCv;
    std::condition_variable probeCv;
    RetainedBayerReleaseQueue<Item> queue;
    bool drainActive = false;
    bool workerEnteredRelease = false;
    bool releaseGateOpen = false;
    bool barrierWaiting = false;
    bool barrierDone = false;
    int outstanding = 2;
    bool barrierReturnedEarly = false;
    int releasedCount = 0;

    auto runProductionDrain = [&]( bool allowBlockInRelease ) {
        std::unique_lock<std::mutex> lk( mu );
        LockAdapter locker{ lk };
        queue.drainSerialized(
            locker,
            drainActive,
            [&]() {
                barrierWaiting = true;
                probeCv.notify_all();
                drainCv.wait( lk );
            },
            [&]() { drainCv.notify_all(); },
            [&]( Item &it ) {
                return tryRetireRetainedBayerItem(
                    it.token,
                    it.offloadSlot,
                    it.offloadLaunchSeq,
                    it.inputUnverified,
                    []( int, uint64_t ) { return true; },
                    [&]( uint64_t ) {
                        if( allowBlockInRelease )
                        {
                            std::unique_lock<std::mutex> glk( mu );
                            workerEnteredRelease = true;
                            probeCv.notify_all();
                            probeCv.wait( glk, [&]() { return releaseGateOpen; } );
                        }
                        std::lock_guard<std::mutex> olk( mu );
                        --outstanding;
                        ++releasedCount;
                        return true;
                    } );
            } );
    };

    {
        std::lock_guard<std::mutex> lk( mu );
        queue.push( Item{ 501ULL, 0, 1ULL, false } );
    }
    std::thread worker( [&]() { runProductionDrain( true ); } );
    {
        std::unique_lock<std::mutex> lk( mu );
        probeCv.wait( lk, [&]() { return workerEnteredRelease; } );
        // Enqueue a second item while worker is mid-drain, then invoke synchronous barrier.
        queue.push( Item{ 502ULL, 1, 2ULL, false } );
    }

    std::thread barrier( [&]() {
        runProductionDrain( false );
        std::lock_guard<std::mutex> lk( mu );
        if( outstanding != 0 ) barrierReturnedEarly = true;
        barrierDone = true;
        probeCv.notify_all();
    } );

    bool sawWaitBeforeTimeout = false;
    bool wasWaitingBeforeRelease = false;
    bool wasDoneBeforeRelease = false;
    int outstandingBeforeRelease = -1;
    {
        std::unique_lock<std::mutex> lk( mu );
        sawWaitBeforeTimeout = probeCv.wait_for(
            lk, std::chrono::seconds( 5 ), [&]() { return barrierWaiting || barrierDone; } );
        wasWaitingBeforeRelease = barrierWaiting;
        wasDoneBeforeRelease = barrierDone;
        outstandingBeforeRelease = outstanding;
        releaseGateOpen = true;
        probeCv.notify_all();
    }

    worker.join();
    barrier.join();
    ASSERT_TRUE( sawWaitBeforeTimeout );
    ASSERT_TRUE( wasWaitingBeforeRelease );
    ASSERT_FALSE( wasDoneBeforeRelease );
    ASSERT_EQ( 2, outstandingBeforeRelease );
    ASSERT_FALSE( barrierReturnedEarly );
    ASSERT_EQ( 0, outstanding );
    ASSERT_EQ( 2, releasedCount );
}
