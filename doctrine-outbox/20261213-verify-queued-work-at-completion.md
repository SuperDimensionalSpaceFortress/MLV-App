---
target: TRAPS.md
kind: trap
source_commit: PENDING
law4: attested
---
### mlv-app, 2026-12-13 — count queued work at the completion boundary

**Symptom.** A playback smoke run counted 89 frames accepted for OpenGL presentation. The native window swapped only 44 distinct frames during the same run. Its event loop coalesced pending paints.

**Rule.** Keep accepted work and completed work as separate counters. Advance completion at the native callback or synchronous completion point and deduplicate using the work identity. Close counters at the measured session boundary. Preserve legitimate coalescing in the proof and report absent timings as unavailable.

**Falsifier.** Exercise deferred completion, synchronous completion, repainting the same identity and an explicit route opt-out. A receipt with successful submissions and no relevant completions must fail the completion requirement.
