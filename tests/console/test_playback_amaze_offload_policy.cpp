// CUDA-DUALISO-1457-60P-FULLRES-GAP-1 r2 (lever L1): the GPU-free core of taking the AMaZE demosaic out of the GUI
// present step (PlaybackAmazeOffloadPolicy.h). Three properties, each pinned without a GPU:
//  (a) the present step does not invoke the AMaZE kernel when the produced slot for this frame is ready (counted
//      through the presentStep seam, never by timing);
//  (b) the double-buffered output ring never hands the presenter the slot being written, and never lets the producer
//      claim the slot being presented, across long produce/present sequences;
//  (c) with the kill switch MLVAPP_PLAYBACK_AMAZE_OFFLOAD off, the synchronous inline call is used exactly as today.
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
        const int slot = ring.beginWrite( serial );
        ASSERT_TRUE( slot >= 0 );
        ASSERT_TRUE( slot != ring.presenting() );
        ASSERT_TRUE( ring.endWrite( slot, true ) );
        const int shown = ring.acquireForPresent();
        ASSERT_EQ( slot, shown );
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
    { PresentFacts f = matchingFacts( 7 ); f.warmOutputReused = true; cases.push_back( { "warm output reused", f } ); }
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
    const int first = ring.beginWrite( 1 );
    ASSERT_EQ( 0, first );
    ASSERT_TRUE( ring.endWrite( first, true ) );
    ASSERT_EQ( first, ring.acquireForPresent() );
    // frame 2 is written while frame 1 is shown
    const int second = ring.beginWrite( 2 );
    ASSERT_TRUE( second >= 0 );
    ASSERT_TRUE( second != first );
    ASSERT_TRUE( ring.state( second ) == SlotState::Writing );
    // a present before the write ends gets nothing new and keeps showing frame 1
    ASSERT_EQ( -1, ring.acquireForPresent() );
    ASSERT_EQ( first, ring.presenting() );
    ASSERT_TRUE( ring.state( first ) == SlotState::Presenting );
    // a second write cannot start while one is in flight (one producer, two slots)
    ASSERT_EQ( -1, ring.beginWrite( 3 ) );
    ASSERT_TRUE( ring.endWrite( second, true ) );
    ASSERT_EQ( second, ring.acquireForPresent() );
    ASSERT_TRUE( ring.state( first ) == SlotState::Free );
    ASSERT_EQ( first, ring.beginWrite( 3 ) );
}

TEST(PlaybackAmazeOffload, TheRingNeverHandsThePresenterTheSlotBeingWritten)
{
    for( uint32_t seed = 1; seed <= 64; ++seed )
    {
        OutputRing ring;
        Lcg lcg { seed };
        int writing = -1;
        uint64_t nextSerial = 1;
        uint64_t lastShownSerial = 0;
        for( int op = 0; op < 4000; ++op )
        {
            const uint32_t pick = lcg.next() % 4u;
            if( pick == 0 || pick == 1 )
            {
                const int presentingBefore = ring.presenting();
                const int slot = ring.beginWrite( nextSerial );
                if( writing >= 0 )
                {
                    ASSERT_EQ( -1, slot );
                    continue;
                }
                ASSERT_TRUE( slot >= 0 && slot < OutputRing::kSlots );
                ASSERT_TRUE( slot != presentingBefore );
                ASSERT_EQ( presentingBefore, ring.presenting() );
                ASSERT_TRUE( ring.state( slot ) == SlotState::Writing );
                writing = slot;
                ++nextSerial;
            }
            else if( pick == 2 )
            {
                if( writing < 0 ) continue;
                const bool ok = ( lcg.next() % 5u ) != 0u;
                ASSERT_TRUE( ring.endWrite( writing, ok ) );
                ASSERT_TRUE( ring.state( writing ) == ( ok ? SlotState::Ready : SlotState::Free ) );
                writing = -1;
            }
            else
            {
                const int shown = ring.acquireForPresent();
                if( shown >= 0 )
                {
                    ASSERT_TRUE( shown != writing );
                    ASSERT_TRUE( ring.state( shown ) == SlotState::Presenting );
                    ASSERT_TRUE( ring.serial( shown ) > lastShownSerial );
                    lastShownSerial = ring.serial( shown );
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
            if( writing >= 0 ) ASSERT_TRUE( ring.state( writing ) == SlotState::Writing );
            if( ring.presenting() >= 0 ) ASSERT_TRUE( ring.state( ring.presenting() ) == SlotState::Presenting );
        }
    }
}

TEST(PlaybackAmazeOffload, EndWriteRejectsASlotThatIsNotBeingWritten)
{
    OutputRing ring;
    ASSERT_FALSE( ring.endWrite( 0, true ) );
    ASSERT_FALSE( ring.endWrite( -1, true ) );
    ASSERT_FALSE( ring.endWrite( OutputRing::kSlots, true ) );
    const int slot = ring.beginWrite( 1 );
    ASSERT_TRUE( ring.endWrite( slot, true ) );
    ASSERT_FALSE( ring.endWrite( slot, true ) );
    ASSERT_EQ( slot, ring.acquireForPresent() );
    ASSERT_FALSE( ring.endWrite( slot, true ) );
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
