---
target: RECEIPTS.md
kind: receipt
source_commit: PENDING
law4: attested
---
### mlv-app, 2026-12-05 — Correction to the 2026-11-28 venue-stage heavy-slot receipt: the order check decides precedence from enqueue and admit events in append order, never from a clock

**Before:** the 2026-11-28 receipt (venue stage assembles ask HeavySlot for `--class exclusive-short`) says `tools/coordination/heavy-slot-order-proof.ps1` bounds enqueue times from admit lines, so its `verdict=ahead` is a heuristic, not a proof. Adversary passes found three ways a clock decided the order: an id stamp was read as an enqueue time, a missing shared competitor read as not-ahead, and contradictory clocks read as ahead. A fourth case was a rival that enqueued after the stage's admit and still read `ahead`.
**Now:** the script reads only root `enqueue` and `admit` events, in physical append order. No `at` stamp, id stamp, `waitedMs` or file time decides an order. In a one-slot domain, admit-line order is acquire order: heavy-slot appends the admit line before the child starts and releases only after it exits. `ahead` (exit 0) is exact. It needs a shared ticket admitted after the stage's admit line whose single enqueue line precedes the stage's single enqueue line, plus receipts naming one slot. With no such ticket the verdict is `ORDER_UNOBSERVED` (exit 3), which is not a success. An enqueue line that is missing, duplicated or after its own admit, for the stage or a later shared admission, prints `unknown` (exit 4). Clock checks remain as integrity vetoes only: they can make a verdict `unknown`, never `ahead` or `ORDER_UNOBSERVED`.
**Narrowed promise:** heavy-slot writes no `enqueue` event yet. Until it appends one inside the state lock that writes its queue record, every stage with a later shared admission reads `unknown` (`stage-enqueue-event-missing`). That is exact, and is not a guess. The live check of the 2026-11-28 receipt therefore cannot pass on a real ledger until that producer change lands.
**Evidence:** RED on the base commit: 18 new rows fail (the four adversary inputs, each as a literal and as an event schedule, plus missing, duplicate and unattributable enqueue lines). 2 controls pass on both commits. All rows pass at the fix.
**Falsifier:** `pytest tests/coordination/test_heavy_slot_order_proof.py` passes. Its `test_enqueue_bounds_*` rows, except the two named controls, fail on the base commit.
