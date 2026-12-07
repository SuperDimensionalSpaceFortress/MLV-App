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
//      cannot complete a later claim of the same slot (A3).
#include "../common/minitest.h"

#include "../../platform/qt/PlaybackAmazeOffloadPolicy.h"

#include <cstdint>
#include <string>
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

StepResult step( const PresentFacts &facts, Counts &counts, bool slotPresentOk = true, bool inlineOk = true )
{
    return presentStep(
        facts,
        [&]() { ++counts.inlineAmaze; return inlineOk; },
        [&]() { ++counts.producedSlot; return slotPresentOk; } );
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
        const int shown = ring.acquireForPresent( serial );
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
        facts,
        [&]() { ++counts.inlineAmaze; return true; },
        [&]() {
            ++counts.producedSlot;
            const int slot = ring.acquireForPresent( 41 );
            if( slot < 0 || ring.serial( slot ) != 41 ) return false;
            copiedSlot = slot;
            return true;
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
    ASSERT_EQ( c42.slot, ring.acquireForPresent( 42 ) );
    ASSERT_TRUE( ring.state( c41.slot ) == SlotState::Free );

    // an older Ready frame is superseded by a newer present; an unknown or already shown serial changes nothing
    OutputRing older;
    const WriteClaim o5 = older.beginWrite( 5 );
    ASSERT_TRUE( older.endWrite( o5, true ) );
    ASSERT_EQ( -1, older.acquireForPresent( 6 ) );
    ASSERT_TRUE( older.state( o5.slot ) == SlotState::Ready );
    ASSERT_EQ( -1, older.acquireForPresent( 0 ) );
    ASSERT_EQ( o5.slot, older.acquireForPresent( 5 ) );
    ASSERT_EQ( -1, older.acquireForPresent( 5 ) );
    // two Ready frames older than the present: both superseded, the present takes its own
    OutputRing two;
    const WriteClaim t1 = two.beginWrite( 1 );
    ASSERT_TRUE( two.endWrite( t1, true ) );
    const WriteClaim t2 = two.beginWrite( 2 );
    ASSERT_TRUE( two.endWrite( t2, true ) );
    ASSERT_EQ( t2.slot, two.acquireForPresent( 2 ) );
    ASSERT_TRUE( two.state( t1.slot ) == SlotState::Free );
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
    ASSERT_EQ( -1, ring.acquireForPresent( 8 ) );
    ASSERT_TRUE( ring.endWrite( t, true ) );
    ASSERT_EQ( t.slot, ring.acquireForPresent( 8 ) );
    // a failed completion of a dropped claim cannot free the live write either
    const WriteClaim u = ring.beginWrite( 9 );
    ring.reset();
    const WriteClaim v = ring.beginWrite( 10 );
    ASSERT_FALSE( ring.endWrite( u, false ) );
    ASSERT_TRUE( ring.state( v.slot ) == SlotState::Writing );
    ASSERT_EQ( 10u, static_cast<unsigned>( ring.serial( v.slot ) ) );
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
    ASSERT_EQ( first.slot, ring.acquireForPresent( 1 ) );
    // frame 2 is written while frame 1 is shown
    const WriteClaim second = ring.beginWrite( 2 );
    ASSERT_TRUE( second.valid() );
    ASSERT_TRUE( second.slot != first.slot );
    ASSERT_TRUE( ring.state( second.slot ) == SlotState::Writing );
    // a present before the write ends gets nothing new and keeps showing frame 1
    ASSERT_EQ( -1, ring.acquireForPresent( 2 ) );
    ASSERT_EQ( first.slot, ring.presenting() );
    ASSERT_TRUE( ring.state( first.slot ) == SlotState::Presenting );
    // a second write cannot start while one is in flight (one producer, two slots)
    ASSERT_FALSE( ring.beginWrite( 3 ).valid() );
    ASSERT_TRUE( ring.endWrite( second, true ) );
    ASSERT_EQ( second.slot, ring.acquireForPresent( 2 ) );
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
                const int shown = ring.acquireForPresent( wanted );
                ASSERT_EQ( expectShown ? readyMatch : -1, shown );
                if( shown >= 0 )
                {
                    ASSERT_TRUE( !writing.valid() || shown != writing.slot );
                    ASSERT_TRUE( ring.state( shown ) == SlotState::Presenting );
                    ASSERT_TRUE( ring.serial( shown ) == wanted );
                    lastShownSerial = wanted;
                    for( int s = 0; s < OutputRing::kSlots; ++s )
                    {
                        if( ring.state( s ) == SlotState::Ready ) ASSERT_TRUE( ring.serial( s ) > wanted );
                    }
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
    ASSERT_EQ( claim.slot, ring.acquireForPresent( 1 ) );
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
