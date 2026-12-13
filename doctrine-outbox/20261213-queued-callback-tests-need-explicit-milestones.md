---
target: TRAPS.md
kind: trap
source_commit: PENDING
law4: attested
---
### mlv-app, 2026-12-13 — a queued callback can run before the worker returns

**Symptom.** A callback test passed in isolation and intermittently failed during the full Windows product oracle. The merge-group run also failed with the assertion that each accepted progress value must be positive.

**Cause.** The worker queued a sentinel immediately before returning. The test treated that as equivalent to posting after the GUI had left its nested event loop. The GUI could legitimately process the sentinel while it was still pumping.

**Rule.** Use a bounded acknowledgement to keep the worker open until expected in-flight callbacks arrive. Post a separate stale event after the pump returns and before disabling its receiver, so event-loop ordering is explicit. Assert that the stale callback actually ran and that it did not append a progress value.

**Falsifier.** Run the test repeatedly and repeat the full test target on the hosted Windows runner. It should fail if an expected callback misses its deadline, arrives on the wrong thread, or leaks past shutdown. A test that only checks the sentinel was absent can pass without exercising the callback.
