#ifndef PLAYBACKAMAZEOFFLOADPOLICY_H
#define PLAYBACKAMAZEOFFLOADPOLICY_H

/* CUDA-DUALISO-1457-60P-FULLRES-GAP-1 r2 (lever L1): the GPU-free core of taking the AMaZE demosaic out of the GUI
 * present step. Today GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture calls
 * gpuAmazeDebayerRenderPostWbGlTextureFromDeviceBayer16 inline, and the CUDA DLL drains its kernels before it returns,
 * so the GUI thread waits 6.7-7.9 ms per present for the GPU (r1 bench report, section 2). L1 launches the AMaZE of
 * frame N on the recon side into one of two output slots while the presenter still shows frame N-1, and the present
 * step only presents the slot that holds its own frame.
 *
 * This header holds the parts that need no GPU, so they are unit-tested on any host:
 *  - the kill switch MLVAPP_PLAYBACK_AMAZE_OFFLOAD (PlaybackEnvFlags.h exact value set; unset or invalid keeps the new
 *    path on, 0/off/false/no restores today's synchronous inline call);
 *  - OutputRing, the double-buffered slot bookkeeping: one producer (the recon-side launch) and one consumer (the
 *    present). It never hands the consumer the slot being written, never lets the producer claim the slot being
 *    presented or copied, and hands a present only the slot that holds exactly its frame. A present is two-phase
 *    (acquire, then commit or give back), so a failed copy keeps the frame shown before, and an inline or warm
 *    present notifies the ring so obsolete slots are freed and an already-shown frame cannot be acquired again. It
 *    holds no lock: the caller keeps it under the same mutex as the per-slot CUDA events;
 *  - route(), presentStep() and presentProducedSlotFromRing(), the seam the present step calls: a verified warm reuse
 *    runs no AMaZE at all (today's warm-hit bypass, GpuDisplayWindow.cpp `warmOutputReused || gpuAmaze...`); otherwise
 *    the inline AMaZE callback runs only on the inline route, or once as the fallback when presenting the produced
 *    slot fails.
 * The CUDA side (slot buffers, events, the GL copy) is wired by the successor round; see the r2 run dir's
 * design-l1-wiring.md. */

#include "PlaybackEnvFlags.h"

#include <atomic>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

namespace playback_amaze_offload
{

constexpr const char *kEnvName = "MLVAPP_PLAYBACK_AMAZE_OFFLOAD";

// raw = the variable's value (nullptr when unset). Default on; only the exact off set turns the new path off.
inline bool enabledFromEnvValue( const char *raw )
{
    return playback_env_flag::resolve( playback_env_flag::parse( raw ), true );
}

constexpr int kOutputSlots = 6;

// Acquired: a present took the slot and is copying it; it becomes Presenting on a good copy, Ready again on a bad one.
enum class SlotState { Free, Writing, Ready, Acquired, Presenting };

/* Tickets are unique across the process (every ring draws from one counter, 0 is never issued), so a write or present
 * claim can only ever complete the exact operation that issued it: not a later claim of the same slot after reset() or
 * give-back, and not a claim of another ring. A 64-bit counter does not wrap in practice; if it ever did, zero is
 * still skipped. */
inline uint64_t nextTicket()
{
    static std::atomic<uint64_t> last { 0 };
    uint64_t ticket = ++last;
    while( ticket == 0 ) ticket = ++last;
    return ticket;
}

// A producer's claim on one slot.
struct WriteClaim
{
    int slot = -1;
    uint64_t ticket = 0;
    bool valid() const { return slot >= 0 && slot < kOutputSlots && ticket != 0; }
};

// A consumer's pending acquisition of one slot.
struct PresentClaim
{
    int slot = -1;
    uint64_t ticket = 0;
    bool valid() const { return slot >= 0 && slot < kOutputSlots && ticket != 0; }
};

class OutputRing
{
public:
    static constexpr int kSlots = kOutputSlots;

    OutputRing() = default;
    OutputRing( const OutputRing & ) = delete;
    OutputRing &operator=( const OutputRing & ) = delete;
    OutputRing( OutputRing && ) = delete;
    OutputRing &operator=( OutputRing && ) = delete;

    /* Producer: claim a slot for frame `serial`. Refused (invalid claim) for 0, for a serial not newer than every frame
     * shown or still held (frames are unique and monotonic), while a write is in flight (one producer), or when no slot
     * can be claimed. Never the Presenting or Acquired slot; a Free slot first, else the oldest Ready slot (a produced
     * frame no present took is superseded). */
    WriteClaim beginWrite( uint64_t serial )
    {
        WriteClaim claim;
        if( serial == 0 ) return claim;
        if( m_shownSerial != 0 && serial <= m_shownSerial ) return claim;
        for( int s = 0; s < kSlots; ++s )
        {
            if( m_state[s] == SlotState::Writing ) return claim;
            if( m_state[s] != SlotState::Free && serial <= m_serial[s] ) return claim;
        }
        int chosen = -1;
        for( int s = 0; s < kSlots && chosen < 0; ++s )
        {
            if( m_state[s] == SlotState::Free ) chosen = s;
        }
        for( int s = 0; s < kSlots && chosen < 0; ++s )
        {
            if( m_state[s] != SlotState::Ready ) continue;
            int oldest = s;
            for( int t = s + 1; t < kSlots; ++t )
            {
                if( m_state[t] == SlotState::Ready && m_serial[t] < m_serial[oldest] ) oldest = t;
            }
            chosen = oldest;
        }
        if( chosen < 0 ) return claim;
        m_state[chosen] = SlotState::Writing;
        m_serial[chosen] = serial;
        m_ticket[chosen] = nextTicket();
        claim.slot = chosen;
        claim.ticket = m_ticket[chosen];
        return claim;
    }

    /* Producer: the write of `claim` is launched (ok: Ready) or failed (Free). False, and nothing changes, unless the
     * claim's slot is still being written for that same claim. If `ok` is true but a newer frame has already been
     * shown via `noteShown` (superseded), the claim is retired and the slot is released to Free instead of publishing
     * a dead Ready slot. */
    bool endWrite( const WriteClaim &claim, bool ok )
    {
        if( !claim.valid() ) return false;
        const int slot = claim.slot;
        if( m_state[slot] != SlotState::Writing || m_ticket[slot] != claim.ticket ) return false;
        m_ticket[slot] = 0;
        const bool keepReady = ok && ( m_shownSerial == 0 || m_serial[slot] > m_shownSerial );
        if( keepReady )
        {
            m_state[slot] = SlotState::Ready;
        }
        else
        {
            m_state[slot] = SlotState::Free;
            m_serial[slot] = 0;
        }
        return true;
    }

    /* Consumer, phase 1: take the Ready slot that holds exactly frame `presentSerial` for copying (Acquired). Nothing
     * else changes yet: the frame shown before stays shown and no other slot is freed. Returns an invalid claim, and
     * nothing changes, when presentSerial is 0, when it is not newer than the frame shown, when another present is
     * still pending, or when no Ready slot holds it. A Writing slot is never returned. */
    PresentClaim acquireForPresent( uint64_t presentSerial )
    {
        PresentClaim claim;
        if( presentSerial == 0 || m_acquired >= 0 ) return claim;
        if( m_shownSerial != 0 && presentSerial <= m_shownSerial ) return claim;
        int match = -1;
        for( int s = 0; s < kSlots && match < 0; ++s )
        {
            if( m_state[s] == SlotState::Ready && m_serial[s] == presentSerial ) match = s;
        }
        if( match < 0 ) return claim;
        m_state[match] = SlotState::Acquired;
        m_ticket[match] = nextTicket();
        m_acquired = match;
        claim.slot = match;
        claim.ticket = m_ticket[match];
        return claim;
    }

    /* Consumer, phase 2: the copy of the acquired claim succeeded (ok) or failed. ok: the slot becomes Presenting, the
     * slot shown before is freed, and so is every Ready slot older than or equal to this frame (superseded); a Ready
     * slot newer than this frame stays Ready for its own present. Failed: the slot is Ready again (a retry can take
     * it) and the frame shown before stays shown. False, and nothing changes, unless `claim` matches the pending
     * acquisition.
     * Free means free to this bookkeeping only: the wiring must not let a new write reach a freed slot's device buffer
     * before the GPU copy that read it has completed (copy-done event). */
    bool endPresent( const PresentClaim &claim, bool ok )
    {
        if( !claim.valid() ) return false;
        const int slot = claim.slot;
        if( slot != m_acquired || m_state[slot] != SlotState::Acquired || m_ticket[slot] != claim.ticket )
            return false;
        m_acquired = -1;
        m_ticket[slot] = 0;
        if( m_shownSerial != 0 && m_serial[slot] <= m_shownSerial )
        {
            m_state[slot] = SlotState::Free;
            m_serial[slot] = 0;
            return false;
        }
        if( !ok )
        {
            m_state[slot] = SlotState::Ready;
            return true;
        }
        for( int s = 0; s < kSlots; ++s )
        {
            if( s == slot ) continue;
            const bool supersededReady = m_state[s] == SlotState::Ready && m_serial[s] <= m_serial[slot];
            if( m_state[s] == SlotState::Presenting || supersededReady )
            {
                m_state[s] = SlotState::Free;
                m_serial[s] = 0;
            }
        }
        m_state[slot] = SlotState::Presenting;
        m_presenting = slot;
        if( m_serial[slot] > m_shownSerial ) m_shownSerial = m_serial[slot];
        return true;
    }

    /* Consumer: a present succeeded outside a ring slot (inline AMaZE, inline fallback, or warm reuse), so any slot
     * still marked Presenting is no longer shown, and any Ready slot at or older than `presentSerial` is superseded.
     * Ignored when a newer-or-equal numbered frame was already shown; Writing and Acquired slots are untouched. */
    void noteShown( uint64_t presentSerial )
    {
        if( presentSerial != 0 && m_shownSerial != 0 && presentSerial <= m_shownSerial ) return;
        if( presentSerial != 0 && presentSerial > m_shownSerial ) m_shownSerial = presentSerial;
        for( int s = 0; s < kSlots; ++s )
        {
            const bool supersededReady =
                presentSerial != 0 && m_state[s] == SlotState::Ready && m_serial[s] <= presentSerial;
            if( m_state[s] == SlotState::Presenting || supersededReady )
            {
                m_state[s] = SlotState::Free;
                m_serial[s] = 0;
            }
        }
        m_presenting = -1;
    }

    SlotState state( int slot ) const
    {
        return slot >= 0 && slot < kSlots ? m_state[slot] : SlotState::Free;
    }

    uint64_t serial( int slot ) const
    {
        return slot >= 0 && slot < kSlots ? m_serial[slot] : 0;
    }

    int presenting() const { return m_presenting; }
    int acquired() const { return m_acquired; }
    uint64_t shownSerial() const { return m_shownSerial; }
    uint64_t resetGeneration() const { return m_resetGeneration; }

    // the presentation is torn down (texture destroyed, clip closed): every slot is free again; tickets are not reused
    void reset()
    {
        for( int s = 0; s < kSlots; ++s )
        {
            m_state[s] = SlotState::Free;
            m_serial[s] = 0;
            m_ticket[s] = 0;
        }
        m_presenting = -1;
        m_acquired = -1;
        m_shownSerial = 0;
        ++m_resetGeneration;
    }

private:
    SlotState m_state[kSlots] = {};
    uint64_t m_serial[kSlots] = {};
    uint64_t m_ticket[kSlots] = {};
    int m_presenting = -1;
    int m_acquired = -1;
    uint64_t m_shownSerial = 0;
    uint64_t m_resetGeneration = 0;
};

/* The produced-slot present the wiring hands presentStep: acquire this frame's slot, copy it (copySlot(slot) returns
 * success), and commit the acquisition only when both the copy and endPresent succeed. If copySlot throws, the guard
 * gives the slot back as Ready before unwinding. */
template <typename CopySlot>
inline bool presentProducedSlotFromRing( OutputRing &ring, uint64_t presentSerial, CopySlot &&copySlot )
{
    const PresentClaim claim = ring.acquireForPresent( presentSerial );
    if( !claim.valid() ) return false;
    struct AcquireGuard
    {
        OutputRing &ring;
        PresentClaim claim;
        bool done;
        AcquireGuard( OutputRing &r, const PresentClaim &c ) : ring( r ), claim( c ), done( false ) {}
        ~AcquireGuard()
        {
            if( !done ) ring.endPresent( claim, false );
        }
    };
    AcquireGuard guard( ring, claim );
    const bool copied = copySlot( claim.slot );
    const bool committed = ring.endPresent( claim, copied );
    guard.done = true;
    return copied && committed;
}

// WarmReuse: the adopted warm output already holds this frame, so neither the kernel nor a slot copy runs.
enum class Route { InlineAmaze, ProducedSlot, WarmReuse };

struct PresentFacts
{
    bool offloadEnabled = false;          // enabledFromEnvValue(kEnvName), read once
    bool validationProbe = false;         // the no-readback validation present: today's call (a warm reuse included)
    bool warmOutputReused = false;        // the adopted warm output already holds this frame (no kernel either way)
    bool producedSlotReady = false;       // the ring has a Ready slot for this present
    uint64_t producedSlotSerial = 0;      // that slot's frame serial
    uint64_t presentSerial = 0;           // this present's serial (0 = unknown, never a match)
    bool producedSlotSizeMatches = false; // the slot was produced at this present's texture size
};

/* A verified warm reuse first, whatever the switch says: today's GUI path skips the kernel on it too. Otherwise
 * ProducedSlot only when the switch is on and the produced slot holds exactly this frame at this size. */
inline Route route( const PresentFacts &facts )
{
    if( facts.warmOutputReused ) return Route::WarmReuse;
    const bool slotIsThisFrame = facts.producedSlotReady
        && facts.presentSerial != 0
        && facts.producedSlotSerial == facts.presentSerial
        && facts.producedSlotSizeMatches;
    if( !facts.offloadEnabled || facts.validationProbe || !slotIsThisFrame )
        return Route::InlineAmaze;
    return Route::ProducedSlot;
}

struct StepResult
{
    Route route = Route::InlineAmaze;
    bool ok = false;
    bool fellBackInline = false;
    bool invalidatedByReset = false;
    bool superseded = false;
};

/* The present step's AMaZE decision. runInlineAmaze() is today's synchronous call; presentProducedSlot() presents
 * the produced slot (normally presentProducedSlotFromRing: waits on its event, copies it into the window texture,
 * commits or gives back the acquisition). Each returns success. A warm reuse calls neither and succeeds, as today. On
 * the produced route a failure falls back to the inline call exactly once, unless ring.reset() occurred mid-present
 * (invalidatedByReset) or a newer-or-equal frame was already shown (superseded: suppresses inline fallback and preserves
 * any newer Presenting slot). Whenever WarmReuse or a successful inline call displays the frame without an intervening
 * reset, `ring.noteShown` advances the shown frame and frees any obsolete Presenting or Ready slots. */
template <typename RunInlineAmaze, typename PresentProducedSlot>
inline StepResult presentStep( OutputRing &ring, const PresentFacts &facts, RunInlineAmaze &&runInlineAmaze,
                               PresentProducedSlot &&presentProducedSlot )
{
    StepResult result;
    result.route = route( facts );
    const uint64_t genBefore = ring.resetGeneration();
    if( result.route == Route::WarmReuse )
    {
        ring.noteShown( facts.presentSerial );
        result.ok = true;
        return result;
    }
    if( result.route == Route::InlineAmaze )
    {
        result.ok = runInlineAmaze();
        if( ring.resetGeneration() != genBefore )
        {
            result.ok = false;
            result.invalidatedByReset = true;
            return result;
        }
        if( result.ok ) ring.noteShown( facts.presentSerial );
        return result;
    }
    result.ok = presentProducedSlot();
    if( ring.resetGeneration() != genBefore )
    {
        result.ok = false;
        result.invalidatedByReset = true;
        return result;
    }
    if( !result.ok )
    {
        if( facts.presentSerial != 0 && ring.shownSerial() != 0 && facts.presentSerial <= ring.shownSerial() )
        {
            result.superseded = true;
            return result;
        }
        result.fellBackInline = true;
        result.ok = runInlineAmaze();
        if( ring.resetGeneration() != genBefore )
        {
            result.ok = false;
            result.invalidatedByReset = true;
            return result;
        }
        if( result.ok ) ring.noteShown( facts.presentSerial );
    }
    return result;
}

struct RetainedBayerReleaseItem
{
    uint64_t token = 0;
    int offloadSlot = -1;
    uint64_t offloadLaunchSeq = 0;
    bool inputUnverified = false;
};

template <typename WaitDeviceSlot, typename ReleaseToken>
inline bool tryRetireRetainedBayerItem(
    uint64_t &token,
    int &offloadSlot,
    uint64_t &offloadLaunchSeq,
    bool &inputUnverified,
    WaitDeviceSlot &&waitDeviceSlot,
    ReleaseToken &&releaseToken )
{
    bool waitVerified = true;
    if( offloadSlot >= 0 && offloadLaunchSeq != 0 )
    {
        waitVerified = waitDeviceSlot( offloadSlot, offloadLaunchSeq );
        if( waitVerified )
        {
            inputUnverified = false;
            offloadSlot = -1;
            offloadLaunchSeq = 0;
        }
    }
    else if( inputUnverified )
    {
        waitVerified = false;
    }
    if( !waitVerified ) return false;

    if( token != 0 )
    {
        if( !releaseToken( token ) ) return false;
    }
    token = 0;
    offloadSlot = -1;
    offloadLaunchSeq = 0;
    inputUnverified = false;
    return true;
}

template <typename Entry>
class RetainedBayerReleaseQueue
{
public:
    bool empty() const { return m_items.empty(); }
    size_t size() const { return m_items.size(); }
    uint64_t enqueueSeq() const { return m_enqueueSeq; }

    void push( Entry entry )
    {
        m_items.push_back( std::move( entry ) );
        ++m_enqueueSeq;
    }

    std::vector<Entry> takeAll()
    {
        std::vector<Entry> taken;
        taken.swap( m_items );
        return taken;
    }

    void restoreFailed( std::vector<Entry> &failed )
    {
        if( failed.empty() ) return;
        m_items.insert( m_items.begin(),
                        std::make_move_iterator( failed.begin() ),
                        std::make_move_iterator( failed.end() ) );
    }

    template <typename LockGuard, typename WaitFn, typename WakeFn, typename RetireFn>
    void drainSerialized(
        LockGuard &locker,
        bool &drainActive,
        WaitFn &&waitForActiveDrain,
        WakeFn &&wakeAll,
        RetireFn &&retireOne )
    {
        while( drainActive )
        {
            waitForActiveDrain();
        }
        if( m_items.empty() ) return;
        drainActive = true;
        std::vector<Entry> failed;
        while( !m_items.empty() )
        {
            std::vector<Entry> pending = takeAll();
            locker.unlock();
            for( Entry &item : pending )
            {
                if( !retireOne( item ) )
                {
                    failed.push_back( std::move( item ) );
                }
            }
            locker.relock();
        }
        restoreFailed( failed );
        drainActive = false;
        wakeAll();
    }

    bool workerShouldDrainBeforeWait( uint64_t &lastAttemptedSeq ) const
    {
        if( m_items.empty() ) return false;
        if( m_enqueueSeq != lastAttemptedSeq )
        {
            lastAttemptedSeq = m_enqueueSeq;
            return true;
        }
        return false;
    }

private:
    std::vector<Entry> m_items;
    uint64_t m_enqueueSeq = 0;
};

} // namespace playback_amaze_offload

#endif // PLAYBACKAMAZEOFFLOADPOLICY_H
