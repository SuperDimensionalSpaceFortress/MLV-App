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
 *    presented, and hands a present only the slot that holds exactly its frame. It holds no lock: the caller keeps it
 *    under the same mutex as the per-slot CUDA events;
 *  - route() and presentStep(), the seam the present step calls: a verified warm reuse runs no AMaZE at all (today's
 *    warm-hit bypass, GpuDisplayWindow.cpp `warmOutputReused || gpuAmaze...`); otherwise the inline AMaZE callback runs
 *    only on the inline route, or once as the fallback when presenting the produced slot fails.
 * The CUDA side (slot buffers, events, the GL copy) is wired by the successor round; see the r2 run dir's
 * design-l1-wiring.md. */

#include "PlaybackEnvFlags.h"

#include <cstdint>

namespace playback_amaze_offload
{

constexpr const char *kEnvName = "MLVAPP_PLAYBACK_AMAZE_OFFLOAD";

// raw = the variable's value (nullptr when unset). Default on; only the exact off set turns the new path off.
inline bool enabledFromEnvValue( const char *raw )
{
    return playback_env_flag::resolve( playback_env_flag::parse( raw ), true );
}

enum class SlotState { Free, Writing, Ready, Presenting };

// A producer's claim on one slot. The ticket is unique for the ring's lifetime (reset() does not reuse it), so a
// completion that belongs to a claim reset() already dropped can never complete a later claim of the same slot.
struct WriteClaim
{
    int slot = -1;
    uint64_t ticket = 0;
    bool valid() const { return slot >= 0 && ticket != 0; }
};

class OutputRing
{
public:
    static constexpr int kSlots = 2;

    /* Producer: claim a slot for frame `serial` (0 is never a frame). Never the Presenting slot, never while a write is
     * in flight (one producer); a Free slot first, else the oldest Ready slot (a produced frame no present took is
     * superseded). Returns an invalid claim when no slot can be claimed. */
    WriteClaim beginWrite( uint64_t serial )
    {
        WriteClaim claim;
        if( serial == 0 ) return claim;
        int chosen = -1;
        for( int s = 0; s < kSlots; ++s )
        {
            if( m_state[s] == SlotState::Writing ) return claim;
        }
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
        m_ticket[chosen] = ++m_lastTicket;
        claim.slot = chosen;
        claim.ticket = m_ticket[chosen];
        return claim;
    }

    /* Producer: the write of `claim` is launched (ok: Ready) or failed (Free). False, and nothing changes, unless the
     * claim's slot is still being written for that same claim (a claim reset() dropped is refused). */
    bool endWrite( const WriteClaim &claim, bool ok )
    {
        const int slot = claim.slot;
        if( slot < 0 || slot >= kSlots || m_state[slot] != SlotState::Writing ) return false;
        if( claim.ticket == 0 || m_ticket[slot] != claim.ticket ) return false;
        m_state[slot] = ok ? SlotState::Ready : SlotState::Free;
        m_ticket[slot] = 0;
        if( !ok ) m_serial[slot] = 0;
        return true;
    }

    /* Consumer: present frame `presentSerial`. The Ready slot that holds exactly that frame becomes Presenting; the
     * slot shown before is freed, and so is every Ready slot older than this frame (superseded). A Ready slot newer
     * than this frame stays Ready for its own present. Returns -1, and nothing changes (the slot shown stays shown),
     * when presentSerial is 0, when it is not newer than the frame shown, or when no Ready slot holds it. A Writing
     * slot is never returned. Free means free to this bookkeeping only: the wiring must not let a new write reach a
     * freed slot's device buffer before the GPU copy that read it has completed (copy-done event). */
    int acquireForPresent( uint64_t presentSerial )
    {
        if( presentSerial == 0 ) return -1;
        if( m_presenting >= 0 && presentSerial <= m_serial[m_presenting] ) return -1;
        int match = -1;
        for( int s = 0; s < kSlots && match < 0; ++s )
        {
            if( m_state[s] == SlotState::Ready && m_serial[s] == presentSerial ) match = s;
        }
        if( match < 0 ) return -1;
        for( int s = 0; s < kSlots; ++s )
        {
            if( s == match ) continue;
            const bool supersededReady = m_state[s] == SlotState::Ready && m_serial[s] < presentSerial;
            if( m_state[s] == SlotState::Presenting || supersededReady )
            {
                m_state[s] = SlotState::Free;
                m_serial[s] = 0;
            }
        }
        m_state[match] = SlotState::Presenting;
        m_presenting = match;
        return match;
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
    }

private:
    SlotState m_state[kSlots] = { SlotState::Free, SlotState::Free };
    uint64_t m_serial[kSlots] = { 0, 0 };
    uint64_t m_ticket[kSlots] = { 0, 0 };
    uint64_t m_lastTicket = 0;
    int m_presenting = -1;
};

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
};

/* The present step's AMaZE decision. runInlineAmaze() is today's synchronous call; presentProducedSlot() presents
 * the produced slot (waits on its event, copies it into the window texture). Each returns success. A warm reuse calls
 * neither and succeeds, as today. On the produced route a failure falls back to the inline call exactly once, so a
 * present never shows a stale or partial slot. */
template <typename RunInlineAmaze, typename PresentProducedSlot>
inline StepResult presentStep( const PresentFacts &facts, RunInlineAmaze &&runInlineAmaze,
                               PresentProducedSlot &&presentProducedSlot )
{
    StepResult result;
    result.route = route( facts );
    if( result.route == Route::WarmReuse )
    {
        result.ok = true;
        return result;
    }
    if( result.route == Route::InlineAmaze )
    {
        result.ok = runInlineAmaze();
        return result;
    }
    result.ok = presentProducedSlot();
    if( !result.ok )
    {
        result.fellBackInline = true;
        result.ok = runInlineAmaze();
    }
    return result;
}

} // namespace playback_amaze_offload

#endif // PLAYBACKAMAZEOFFLOADPOLICY_H
