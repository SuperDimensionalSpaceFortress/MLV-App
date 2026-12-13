---
target: TRAPS.md
kind: trap
source_commit: PENDING
law4: attested
---
### mlv-app, 2026-12-13 — use exact timestamps in boundary tests

**Symptom.** A test for a five-second retry boundary sometimes behaved as if the synthetic event happened just inside the window.

**Cause.** The fixture added the exact interval to a real monotonic clock value. If that addition crossed a floating-point precision boundary, subtracting the start from the rounded end produced a value slightly below five.

**Rule.** Construct representable endpoints for exact-boundary fixtures. Keep the application threshold and its comparison unchanged unless the application contract itself changes.

**Falsifier.** Supply a monotonic value immediately below a binary precision boundary and exercise the exact-window case. The fixture must make the same retry decision at that offset as it does with a zero-based clock.
