# Invoke-VenueLeaseBatch.ps1 -- run Bachelor bench legs INSIDE one quiet lease per batch (BACHELOR-LEASE-BATCH-LEGS-1). RUN THIS ON THE VM.
#
# WHY. The Bachelor agent takes a heavy-slot.py quiet lease for every gated job. heavy-slot.py is Bachelor's, not ours (45 min max, 30 min pending, 30 min
# post-lease cooldown, <= 50 % of any 3 h), and it refuses a new lease for 30 min after the last one ends. With one lease per leg, and the venue quiet probe
# run as a light job OUTSIDE any lease (where it reads the open desktop), a leg that played about 1 min cost about 34 min (5 of 32 legs on 2026-10-23).
# WHAT. One lease per BATCH, requested FIRST. The probe and the legs then run under it:
#   1. CLAIM. The venue claim (VenueChain.psm1) is taken once per batch and held until the batch ends. VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1: the batch joins the venue's line
#      with a FIFO ticket (Request-VenueClaim -UseTicket -Ticket; -NoTicket reverts to the ticketless polling race): taken BEFORE the cooldown/budget wait (phase 'cooldown': the
#      place is kept, a ready waiter behind it is never blocked, TICKET_TAKEN), kept alive through that wait by a heartbeat every -TicketBeatSec, refreshed on every claim poll, and
#      ended once the claim is granted (TICKET_ENDED, bounded). A batch that ends without the claim (an input-guard refusal, DEADLINE) leaves its ticket to be reaped as dead-pid, so
#      no claim-folder I/O sits ahead of those bounded exits. A ticket its owner leaves behind is reaped as stale by the next waiter. Before this, lease batches took no ticket, so a later batch whose poll phase landed in
#      the few seconds the claim was free took it ahead of one that had waited longer (2026-11-20). r5 (dot B1): the claim's expiry is renewed every
#      -ClaimRenewSec while it is held (Start-VenueClaimKeeper), so no wait in the batch, however long, lets the claim of this live run read as expired.
#   2. OPEN (lease first). A trivial gated job lease-batch-open-<stamp>-lb<token> goes through um-run.ps1. The agent requests the lease for it (LeaseMaxMinutes)
#      and, when the job ends, PARKS the lease for the batch (ultra-magnus-agent.ps1, lease-batch block). Its result's admission.leaseBatch names the lease.
#      An agent that returns none is not batch-capable (exit 10), and nothing else is submitted.
#   3. PER LEG, while the lease has room for it (time left >= -LegBudgetSec + -LeaseMarginSec; the budget grows to the longest leg seen in the run):
#      a. the in-lease quiet probe: Wait-VenueQuiet.ps1, unchanged. Its probe job is light, so the agent runs it UNDER the parked lease. Threshold
#         -ThresholdPercent (20), re-probing every -RecheckSec for as long as the lease has room;
#      b. QUIET -> the leg: Invoke-VenueLeg.ps1 -LeaseBatch <token>. The agent runs its job on the parked lease. The leg's own <= 20 % check at its start is
#         unchanged. COOLDOWN_UNMET, GATE_BUSY, or a leg that ended VENUE_NOT_QUIESCENT (its own re-check failed) -> RETRY INSIDE THE SAME LEASE, back to (a).
#         The lease is never released and re-requested on a busy desktop. The lease's own end bounds the retries;
#      c. the leg's agent result is read BY NAME (outbox\<jobId>.result.json). The leg counts only if it ran on THIS batch's lease (admission.leaseBatch
#         .leaseId) and kept it (slotContinuity). Class: QUIET_PRELOAD_OK (counted) when its own pre-load mean is <= 30 %; otherwise QUIET_PRELOAD_HIGH,
#         QUIET_PRELOAD_UNKNOWN or LEASE_LOST (uncounted); a quiet pre-load whose smoke host load (result.json hostLoad) is provisional or was not collected is
#         HOSTLOAD_PROVISIONAL (uncounted, line REFERENCE_PROVISIONAL leg=<id> reason=hostload-<state>; VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1). The class takes that
#         name only for a pre-load <= 30 %: a provisional leg whose pre-load is > 30 % or unknown keeps QUIET_PRELOAD_HIGH / QUIET_PRELOAD_UNKNOWN (still uncounted,
#         the typed line still printed), and a lease or foreign-floor class keeps its own name (r3, sol r2). r5 (V-01): a FOREIGN_FLOOR line from ANY probe of the leg (an earlier attempt or batch included)
#         sticks: the leg is COOLDOWN_UNMET (uncounted) whatever a later QUIET probe reads, as in Invoke-VenueChain. It never carries into the next leg.
#   4. END. A batch ends when its legs are done (ALL_LEGS_DONE), the claim is lost (CLAIM_LOST, 8b), the open's sidecar cannot be written (LIVENESS_UNAVAILABLE,
#      8a), the next leg would outlive the lease (LEASE_REMAINING_SHORT: the rest go to the next batch; also
#      a busy probe with less room left after the leg's budget than one -RecheckSec), the lease was lost (LEASE_LOST), demoted (LEASE_DEMOTED / LEASE_RENEW_UNKNOWN, 6e)
#      or ended under a leg (LEASE_EXPIRED, 7b), the agent released it as idle while a probe waited with no job (LEASE_IDLE_ENDED: read from the agent's receipt after each probe;
#      no leg launches on that reading, the leg goes to the next batch; r3: -IdleEndedZeroLegMax consecutive such batches with no leg launched stop the run LEASE_IDLE_CHURN, exit 14,
#      and an in-lease probe's wait is cut below the agent's idle bound, AGENT_IDLE_BOUND_UNKNOWN exit 10 when the agent script gives none), the agent ended the parked lease for
#      another reason (BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1, read from the same receipt at the same three sites: a gated job of another batch reached its inbox, endReason
#      other-job -> FOREIGN_JOB_IN_LEASE; any other agent reason -> LEASE_AGENT_ENDED. No leg launches on it, the leg goes to the next batch uncounted, the run goes on: no exit
#      code, and neither counts toward -IdleEndedZeroLegMax; the batch's close job is sent as for every other end),
#      the deadline passed (DEADLINE), or a probe
#      could not measure (PROBE_<verdict>: the run stops). An open still
#      unanswered is cancelled and reconciled first (7a). The light job
#      lease-batch-close-<stamp>-lb<token> then releases the lease at once (the agent's idle bound would, later). The agent's own batch receipt is read by
#      name (logs\lease-batch-<token>.jsonl), and the claim is released.
#   5. RECEIPTS. <RunDir>\batch-<nn>.json and one line per batch in <RunDir>\batches.jsonl (mlv-app/venue-lease-batch/v1): token, lease id, held, start and
#      end, the open's wait and refusals, legs attempted / ran / counted, retries (probe and leg re-check), the end reason, the per-leg rows and the agent's
#      receipt. <RunDir>\batch.log has one line per event, UTC stamp first; the last stdout line is LEASE_BATCH_RESULT=<json>.
#   6. CAPS (r2; Bachelor's heavy-slot.py, read from heavy-slot.lease.json, CAPS-ADDENDUM 2026-10-23; each one binding). The figures below (45 / 30 / 50 %) are the
#      defaults: at run start ONE exempt light job (venue-quiet-probe-caps-<stamp>, no lease) prints C:\Users\layib\.claude\ops\heavy-slot.lease.json and the run takes
#      cooldown = cooldown_minutes*60, budget = max_fraction_per_3h*10800 and lease cap = min(2700, max_minutes*60) from it (capsSource=live in the receipts and the CAPS
#      line of batch.log). Unreadable or invalid (heavy-slot.py's own rules) -> 1800 / 5400 / 2700 (capsSource=fallback). A caller can only tighten them (LEASE_CAP_RELAXED):
#      r2 (CoS/Dot on affa0d1a): the budget is always fraction * the FIXED 10800 s, whatever -LeaseBudgetWindowSec is (a longer window only counts more earlier leases
#      against it, a shorter one only shrinks it); a cooldown is kept exactly (2880 min = 172800 s), and one no int of seconds can hold is the fallback; the probe job id is
#      venue-quiet-probe-caps-<stamp>-<12 hex GUID> (New-VenueCapsProbeId), so two runs started in the same second never share an id.
#      a. 45 min max lease: the agent asks for LeaseMaxMinutes (<= 45) and a leg is started only while the lease has room for it, and that room never runs past
#         -LeaseCapSec (2700) after the open was read, nor past the 3 h budget left (c).
#      b. 30 min cooldown: before each open the run waits until -LeaseCooldownSec (1800) after the end of the last lease it (or any earlier run on this host)
#         took, WITHOUT the venue claim (BATCH_WAIT reason=COOLDOWN, the batch's preOpenWait).
#      c. <= 50 % of any 3 h: every lease a lease-batch run takes is appended to <ClaimDir>\<venue>.lease-ledger.jsonl (VenueChain.psm1), which a run reads
#         ONCE, at its start (a lease another run takes meanwhile reaches this one only as heavy-slot.py's exit 75, d). An open waits until the 3 h window ending
#         when a full-length lease opened then would end holds at most -LeaseBudgetSec - -LeaseCapSec (Get-VenueLeaseBudgetWait; reason=BUDGET), so a day of
#         batches is paced to the budget instead of being refused. A wait that would pass the deadline ends the run DEADLINE (exit 3), nothing submitted.
#      d. exit 75 = wait and retry, NOT a failure: the agent re-asks a refused (75) request every LeaseRetrySec; the batch receipt types its refusals
#         (exit75Refusals, exit75Class WAIT_RETRY). An open that um-run gave up on while the agent still held it in its admission gate is NOT resubmitted
#         and NOT a failure: its result is read by name until the deadline (openOutcome RECEIPT_BY_NAME, openLeaseWait EXIT_75_WAIT).
#      e. renew about every 60 s; a gap over 120 s demotes the lease: the agent renews every LeaseRenewSec (<= 60), measures the longest gap between
#         SUCCESSFUL renews (okMaxGapSec) and releases a demoted parked lease. A leg counts only when its result's admission.leaseRenew.okMaxGapSec is
#         <= -RenewGapMaxSec (120): otherwise it is LEASE_DEMOTED (or LEASE_RENEW_UNKNOWN when absent), uncounted, and the batch ends; the rest go to the next.
#      f. max pending 30 min: the agent's --admit-timeout is LeasePendingMaxSec (<= 1800), or less when the open's notAfterUtc is nearer (7a); a request past it
#         is abandoned and asked again (d).
#      Foreign holders' leased time is not in the ledger: heavy-slot.py still refuses (75) on it, and (d) waits that out.
#   7. r3 (sol r2 blockers):
#      a. NO LEASE AFTER THE RUNNER LETS GO. An open with no result in hand at the END of its batch (um-run gave up, the deadline came while its result was
#         awaited, the batch threw) may still be in the agent's gate, re-asking for a lease. The runner writes its cancel file (Request-VenueJobCancel; the agent
#         reads it at the top of every gate loop, before any request), then reads its result BY NAME for up to -CancelReconcileSec, and only then closes the
#         lease and releases the claim: openCancel CANCELLED (no lease), RAN_BEFORE_CANCEL (its lease is this batch's: the close releases it), ENDED, or
#         UNRECONCILED (exit 11: the cancel file stays, and the ledger counts a full lease for it). The agent also ends a batch job's gate wait once that batch's
#         close job is queued (lease-batch r3). r4 (sol r3 B1): the open also carries the batch deadline as notAfterUtc (um-run.ps1 -NotAfterUtc; the batch
#         receipt's openNotAfterUtc), so even an agent that never answers the cancel takes no lease for it past the deadline: it requests none, its request's
#         --admit-timeout ends by then, and a lease that turns active later is released (LEASE-REQUEST-CHILD-NOT-AFTER-1). The close job carries none.
#         The bound holds to within the VM-to-Bachelor clock skew; a frozen agent process is not covered.
#      b. NO LEG PAST THE LEASE'S END. A leg runs as a bounded child (Invoke-VenueBoundedProcess) whose bound is the lease's end: still running then, it is
#         killed with its whole process tree, its agent job is asked to cancel, and it is LEASE_EXPIRED (outcome INVALID, uncounted, never re-run; exit 7).
#         The agent stops a batch job at the same bound, or on a demoted or lost lease (admission.leaseStop), which types it LEASE_EXPIRED / LEASE_DEMOTED /
#         LEASE_LOST. -LegBudgetSec only decides whether a leg STARTS; it never lets one run past the lease.
#      c. r5 (sol B1 on an early runner exit): while this run owns the open, it keeps the open's runner-liveness sidecar, <share>\notafter\<openJobId>.json (the
#         file the agent's LEASE-BATCH-OPEN-RUNNER-LIVENESS-1 reads), -LivenessWindowSec ahead, rewritten every -LivenessRenewSec by an in-process keeper. A run
#         killed early stops renewing it, so within -LivenessWindowSec (plus one agent gate loop) the agent ends the open's gate wait as expired-not-after and
#         releases a pending or just-active lease. With #644 (the open's notAfterUtc) and #663 (the agent reads the sidecar) this closes sol r3 B1. The sidecar
#         is removed once the open's result is in hand, or rewritten lapsed and left when the open is never reconciled. Not promised: the VM-to-Bachelor clock
#         skew (aliveUntilUtc is this host's clock), and a FROZEN (not dead) runner or agent.
#   8. r5b (the final narrow round, hub ACK 6389333885):
#      a. NO SIDECAR, NO OPEN (dot ef5805a4 residual B1). The open is submitted only once its FIRST sidecar write is WRITTEN. NO_NOTAFTER_DIR or UNKNOWN stops
#         the keeper, submits nothing (openOutcome NOT_SUBMITTED, no cancel, no close) and ends the batch LIVENESS_UNAVAILABLE (exit 9), uncounted.
#      b. NO PROBE OR LEG WITHOUT THE CLAIM (Grok G1). Before each in-lease probe and each leg the claim keeper's state is read (Get-VenueClaimKeeperLoss): found
#         NOT_OURS or ABSENT, or past its last good expiresUtc, the batch ends CLAIM_LOST (uncounted). The legs already run stay as measured; the rest go to the
#         next batch, which takes the claim again.
#      c. AN UNRESOLVED LEG IS WITHDRAWN (hub 13:21Z B2 clause). A leg whose job has no agent result by name (um-run said UNRESOLVED, or the read failed) gets
#         its cancel file at once (row withdraw, LEG_WITHDRAWN), so the agent never launches it later on a parked lease.
#   9. MULTI-BUILD LEG PLAN (LEASE-BATCH-MULTI-BUILD-1). The scalar form runs one build and one backend per call, so an A/B driver paid a lease (and its 30 min
#      cooldown) per build. -LegPlan <json> instead names an ordered list of legs, each with its own build: {"schema": "mlv-app/venue-lease-leg-plan/v1", "legs":
#      [{legSpec, backend, sourceCommit, buildManifestSha256, arm}, ...]} (a bare array of items is read too). legSpec is a path (as given, then beside the plan
#      file, then legs\<name>); backend is cuda or cpu; arm is a free label (A, B, base, cand...). It is a parameter set of its own: -LegSpec / -LegSet / -Repeats /
#      -Backend / -SourceCommit / -BuildManifestSha256 cannot be passed with it, and the scalar call is unchanged (same receipts, rows and exit codes).
#      a. EVERY item is validated BEFORE any claim or lease: the hex patterns of the scalar form, backend, arm, the leg spec found, and its build STAGED on the
#         venue with exactly that manifest (Get-VenueStagedBuildManifest, the file Invoke-VenueLeg hashes) and its cached exe, dll and package zip present and
#         hashing to the manifest's digests (-VerifyArtifacts; BUILD_ARTIFACT_MISSING / BUILD_ARTIFACT_MISMATCH). One bad item refuses the whole plan on stderr,
#         BATCH_USAGE LEG_PLAN_REFUSED reason=<BAD_ITEM_SHAPE | BAD_SOURCE_COMMIT | BAD_MANIFEST_SHA256 | BAD_BACKEND | BAD_ARM | LEG_SPEC_MISSING | BUILD_NOT_STAGED |
#         BUILD_MANIFEST_MISMATCH | BUILD_ARTIFACT_MISSING | BUILD_ARTIFACT_MISMATCH | SHARE_UNREACHABLE | BUILD_CHECK_ROUTE_UNKNOWN | BUILD_CHECK_NO_ANSWER | VENUE_BUSY | LEG_SPEC_INVALID> item=<n> (or LEG_PLAN_UNREADABLE | LEG_PLAN_INVALID), exit 2: nothing is submitted, so no lease ever fails
#         halfway on a build. A spec that is not a mlv-app/dual-venue-leg/v1 spec, does not list the item's backend, or has a field Invoke-VenueLeg casts or validates
#         (playSeconds, visualCapture and its opt-out reason, scaleFactor, acceptedEffectiveScale) it would throw on, is refused here (LEG_SPEC_INVALID, BAD_BACKEND)
#         because Invoke-VenueLeg would throw on it only after the lease is open.
#         The same content checks run again once the claim is held (inside -ClaimTtlSec less -ClaimRenewSec) and once the lease is open (inside the lease's room less
#         -LeaseMarginSec and the leg budget, so a slow re-hash ends SHARE_UNREACHABLE before the lease is spent, never LEG_BUDGET_EXCEEDS_LEASE after it; a lease whose
#         room cannot start the re-read is refused reason=LEG_BUDGET_EXCEEDS_LEASE at once, before any probe). r4: each check is ONE deadline over all of its reads (existence,
#         physical path and identity, spec bytes, manifest, artifact hash): the hash gets what the manifest read left, and a read still running at the deadline is abandoned
#         and the check refused SHARE_UNREACHABLE (one whose input locations were not all verified also writes nothing more into -RunDir).
#         While NO claim is held (a foreign chain holds the venue) each poll runs that check too, for locations, specs and manifests inside 30 s. No lease, leg or write hangs on it, as the
#         attempt that gets the claim checks again on its own budget, so a pass that did not finish there (a read with NO ANSWER, or reads that answered and left no room for the next) is
#         run again next poll, with nothing written into -RunDir or any output meanwhile (each poll's claim request still writes the claim directory, as every poll always has;
#         CLAIM_WAIT_GUARD_NO_ANSWER or CLAIM_WAIT_GUARD_NO_ROOM on stderr; CLAIM_WAIT_GUARD_ANSWERED in batch.log once a pass finishes). Three in a row, or one with too little time left for
#         the poll and a whole 30 s pass before the deadline (asked again after the sleep), are the same SHARE_UNREACHABLE refusal. A read that ANSWERED with a failure is refused on that
#         poll, even when the same pass then runs out of room or a later read is given up on (the refusal names that failure), and a staged manifest the pass found gone is refused
#         even when a later read in that pass finds it back (fail closed: a manifest that flickers costs a re-run, never a leg). A refusal after a pass that ran out of room, or one
#         given up on, goes to stderr only: showing batch.log is no input would read the inputs again with no bound. Each read keeps its 30 s, and the claim, gate and open checks refuse on their first as before; only the claim check that follows an unfinished pass is cut to the deadline.
#         A SHARE_UNREACHABLE from any of these checks says guardReads(sec): what each read took ('+' = still running when given up on; start = the worker's own start, nothing read yet) and
#         claimWaitBefore=yes|no (waitedSec: first denied poll to the grant, or to now while still denied).
#         HOW THE BUILD IS HASHED (VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1): venues.json names the route, printed once (BUILD_CHECK_ROUTE venue= route= reason=) and kept in the batch receipt
#         (buildCheck). share = every byte read over the agent share, as above. ssh = one bounded ssh call (90 s at most) runs venue-staged-build-remote.ps1 on the venue and returns the
#         manifest bytes and the digests, in all three checks (preflight, claim guard, open guard); the share is never the fallback. A call that gives no whole answer is BUILD_CHECK_NO_ANSWER,
#         on stderr only. A venue that works for somebody else is not hashed on: when another owner holds the venue claim (no ssh call is made then) or the venue answers busy, the preflight
#         prints PLAN_CHECK_DEFERRED and goes on to the claim wait, and the claim guard makes the full check before a lease can open. Still busy there (asked again every 60 s inside its share)
#         is VENUE_BUSY and the claim is released. In the open guard only this batch's own lease does not count as busy, and all ssh work ends within 90 s.
#      b. The legs run in plan order (-PlanOrder AsGiven), or with the arms INTERLEAVED, A B A B (-PlanOrder Interleave, Get-VenueInterleavedLegPlan), so lease
#         position and venue heat fall on every arm alike. Per-leg budget, re-check, claim loss and deadline handling are the scalar form's, leg by leg.
#      c. Each leg process gets its own -SourceCommit / -BuildManifestSha256 / -Backend; each batch leg row and run result carries name, arm, backend, sourceCommit
#         and buildManifestSha256; the LEG ... RUN line names them; <RunDir>\leg-plan.json (written once the claim is held) keeps the validated plan in run order and each build's staged state.
#  10. THERMAL (BACHELOR-THERMAL-GATE-WAIT-1, VenueThermalGate.psm1). In PR493-CONTROL-ARM-QUIET-AB-1 r1, 3 of 36 legs ran and were discarded THERMAL_HOT, each
#      directly after a CPU-saturating leg. a. WAIT FOR COOL: a QUIET in-lease probe whose own "tele heat" reading (the agent's heavy-slot feed and hot rule)
#      is hot is re-probed every -ThermalPollSec for up to -ThermalWaitCapSec (180) from its first hot reading in the batch; still hot then, the leg is
#      THERMAL_HOT_SKIPPED and re-queued at the end of the run (at most -ThermalRequeueMax times; past that it stays THERMAL_HOT_SKIPPED, uncounted, exit 7).
#      THE CAP IS A SOFT BUDGET, cap + one probe (Dot P2 on a523d461; r3): ONE function (VenueThermalGate.psm1 Get-VenueThermalProbeBudget) decides whether another
#      probe may start, from the deadline (cap from the first hot reading) and the slowest RE-probe seen in this wait, and every probe start of the wait goes through it
#      (the hot poll sleep and the busy-probe retry sleep alike: -ClaimPollSec no longer outruns the cap). The probe that made the first hot reading is not counted, so the
#      first hot reading always gets a cooling sleep and one re-probe (Dot B2). A re-probe's wait for quiet is cut to what is left of the cap, but a probe's own remote
#      sample window and job queue limits (Wait-VenueQuiet.ps1) cannot be bounded from here, so a probe slower than the slowest before it can end past the cap.
#      thermalWaitOvershootSec records exactly that (0 inside the cap). r4 (adversary r3 pass 2 A1, Dot c5946322): the sleep is only a plan, and a log append that stalls or a
#      wakeup that comes late moves the real start past it. The sleep is therefore re-evaluated AFTER the log write, and the deadline is checked on the monotonic clock
#      IMMEDIATELY before every re-probe dispatch (the same function, mayDispatchNow): an expired wait ends as THERMAL_HOT_SKIPPED (expiredBeforeProbe=1) with no further
#      probe. The soft budget is cap + at most one probe already started before the deadline (+ 1 s of timer granularity); runner delay never buys another probe.
#      Unknown heat is judged by item 11 (r2: never counted while the gate is on). Each RAN row records thermalWaitSec, thermalWaitOvershootSec, heatAtProbe (the first reading), heatAtLaunch and the agent's
#      heatAtGrant; a skipped row records thermalWaitSec and thermalWaitOvershootSec; the batch receipt counts thermalWaits and thermalSkips. b. SPREAD: -PlanOrder ThermalSpread -HeatFrom <earlier run dirs> measures heavy leg keys from those
#      receipts (a key whose next leg on the same lease read hot) and orders the plan so no two heavy legs are adjacent (leg-plan.json thermalSpread).
#      The inter-lease cooldown (CAPS b) is untouched.
#  11. START-HEAT CEILING FOR EVERY COUNTED LEG (BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1, widened by BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r1; VenueThermalGate.psm1 Get-VenueUnpacedCpuStartHeat). In
#      BACHELOR-1457-CPU-HEADROOM-ORDER-CONTROL-1 r1 the agent's rule (mean >= 88 C or > 6 throttled rows) never held a leg while six unpaced CPU legs lost 24 % of their fps (23.5 -> 18.0) across the
#      sitting; legs that started at 70.2-77 C lost 8.7-24 % against the two cooler ones. #936 (BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1) applied the ceiling to unpaced CPU legs only. WHICH LEGS IT COVERS NOW:
#      EVERY leg the batch launches, paced and unpaced, CPU and CUDA, whatever its spec says. Why: the paced OMP sweep legs (m16-1243-display-*-s1-teampart-t*.json) were outside #936's class, so item 10's
#      loose rule still let them start at 69-75 C: in PLAYBACK-CPU-OMP-SWEEP-FULLSCREEN-COUNTED-1 r1 legs 3-6 started at 69.4-73.4 C and gave the low T8/T4 readings, and PLAYBACK-CPU-OMP-ABOVE-16-SWEEP-1 r1
#      reproduced it (starts >= 66 C read 10.1-11.9 fps). A leg waits, inside -ThermalWaitCapSec and by the same poll / cap machinery, until its before-leg reading is at or below -StartMaxMeanC (66 C;
#      the old name -UnpacedCpuStartMaxMeanC is an alias) with at most -StartMaxThrottledRows (0; alias -UnpacedCpuStartMaxThrottledRows) throttled rows of the window. A wait that ends at the cap still WARM
#      does not skip the leg: it runs TAGGED, class THERMAL_WARM_UNMET (uncounted, like COOLDOWN_UNMET), so its fps is never taken for a quiet leg; a HOT reading (the agent's rule) or a busy probe still skips
#      as item 10 says. An UNREADABLE reading (UNKNOWN: no tele line, a missing or negative mean, a missing throttled count) is never cool for ANY leg (r2, sol r1 B1 and the hub's ruling: the first
#      probe's or one after a warm reading that caused a wait): the leg has not established cooling, so it waits and, at the cap, runs tagged CAP_HIT_UNKNOWN (THERMAL_WARM_UNMET, uncounted). A venue
#      with no heat feed therefore tags every leg it runs with the gate on; such a venue's spec turns the gate off (-ThermalWaitCapSec 0) with a recorded reason. Each RAN row the gate judged carries startHeatGate (ADMITTED | ADMITTED_AFTER_WAIT | CAP_HIT_WARM |
#      CAP_HIT_UNKNOWN), startHeatVerdict, startHeatMeanC, startHeatThrottled, startHeatMaxMeanC, startHeatMaxThrottledRows and startHeatWaitSec, and the log one START_HEAT_GATE line.
#      -ThermalWaitCapSec 0 turns the gate off, this ceiling included. The wait costs bench time: cooling to 66 C inside the cap is UNMEASURED (see the card). The first bench proof is PLAYBACK-CPU-OMP-ABOVE-16-SWEEP-2.
# It changes nothing on Bachelor: not heavy-slot.py's caps, not its lease file, not the quiet threshold. A batch run needs the lease-batch agent deployed.
#
#   pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueLeaseBatch.ps1 -LegSpec a.json,b.json -Backend cpu -RunDir <rd> `
#       -SourceCommit <40-hex> -BuildManifestSha256 <64-hex> [-DeadlineUtc <iso>]
#   pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueLeaseBatch.ps1 -LegPlan ab-plan.json -PlanOrder Interleave -RunDir <rd> [-DeadlineUtc <iso>]
#
# Exit codes (a leg's OUTCOME is never the exit code: read LEASE_BATCH_RESULT and the receipts): 0 every leg ran; 2 usage (or a leg budget no lease can hold,
# or a refused -LegPlan: LEG_PLAN_REFUSED);
# 3 DEADLINE before every leg ran (a cooldown, budget or exit-75 wait that reached it included); 4 GATE_UNREADABLE and 5 HOST_MISMATCH from Wait-VenueQuiet; 6 a probe ended VENUE_QUIET_UNKNOWN; 7 a leg process exited
# non-zero (LEG_FAILED), was killed at the lease's end (LEASE_EXPIRED) or stayed THERMAL_HOT_SKIPPED past its re-queues (item 10; the run goes on); 9 a batch lease could not be opened (the open job was RETRACTED,
# UNRESOLVED or not admitted, or never submitted because its sidecar could not be written: LIVENESS_UNAVAILABLE, or its job file could not be written here:
# OPEN_JOB_WRITE_FAILED, or refused at its dispatch because the agent could admit it after the claim's last good expiry while the keeper is not renewing the claim:
# OPEN_OUTLIVES_CLAIM (CLAIM_LOST when the keeper found it lost), no cancel, no close, no ledger charge); 10 the agent is not batch-capable (r3: or the agent script gives no
# LeaseBatchIdleSec default, AGENT_IDLE_BOUND_UNKNOWN: nothing runs on the lease, it is closed); 14 (r3) -IdleEndedZeroLegMax consecutive batches ended LEASE_IDLE_ENDED with no leg
# launched (LEASE_IDLE_CHURN: the venue stays busy past the agent's idle bound, so no further lease is opened); 15 (r4, Grok G6) the idle bound cannot hold the run's in-lease
# waits (IDLE_BOUND_CONFIG_REFUSED: -ProbeIdleMarginSec at or above the agent's idle bound, or -CooldownSec at or above that bound less -ProbeIdleMarginSec, so the agent would
# release the lease under a cooldown or every probe would get no wait). Checked against the agent script's default BEFORE any lease (BATCH_REFUSED on stderr, nothing submitted),
# and again against the running agent's published idleSec once a lease is in hand (no probe or leg runs on it; the lease is closed); 11 an open left in the agent's gate was cancelled but never reconciled (OPEN_CANCEL_UNRECONCILED,
# 7a); 12 an unexpected throw inside a batch after its claim was taken (BATCH_ERROR: the claim keeper is stopped, the claim released and the batch receipt written
# first; a leg whose child had started is LEG_FAILED reason=BATCH_ERROR, the legs never started are NOT_RUN). A stopping code (2-6, 9, 10, 14, 15) replaces 0 or 7; 12 replaces every other code but 11, and 11 replaces every other code.
# 13 a receipt file could not be written (batch-NN.json or batches.jsonl, e.g. occupied by a directory): RECEIPT_PERSIST_FAILED file=<path> reason=<msg> is logged once per failure, the summary still prints with
# receiptPersistFailures, and every other code keeps its own meaning (13 replaces only a clean 0), so a lost receipt is never an exit 0. Each receipt is serialized with the live logWriteFailures (the diagnostic itself can fail to log).
# r5: a receipt write the input guard skipped (an accepted input is a runner output) is a receiptPersistFailures entry too (reason WRITE_SUPPRESSED <stop reason>), and a hit seen at a receipt
# write that no later claim guard consumed is the run's typed stop (exit 2) on the final batch. An input that can no longer be opened is INPUT_VANISHED / INPUT_UNREADABLE (exit 2), never an alias.
# r6: an OUTPUT that cannot be inspected (a dangling runner-owned link in -RunDir, a zone that will not list) is OUTPUT_ZONE_UNRESOLVED (exit 2), never an alias; at a receipt write each receipt
# file (and batch.log) is then checked on its own, so a receipt no real alias threatens is still written. Before the lease, and at the open, it still refuses and suppresses as before.
# r7: every writer into -RunDir (and the claim dir's ledger) asks Test-RunDirWrite right before it writes: a destination that is an accepted input (as accepted or as its path resolves now),
# will not resolve, or could be reached through an accepted input that is there but will not resolve, is not written; the suppression turns on and the run ends in that typed stop (exit 2).
# An input that no longer resolves (INPUT_VANISHED / INPUT_UNREADABLE) suppresses the writes at the open and at a later claim, as an alias does.
# r8 (Dot residual B2): no open is sent once a write was refused, whichever writer found it (a log line just before the open, the open's own job folder): the open's dispatch asks
# one predicate (Get-OpenDispatchRefusal) right before um-run is called; the claim is released, and a close the run still owes (an open already sent) is still submitted.
# Once a batch receipt exists, every end prints LEASE_BATCH_RESULT: a log line between batches is best effort, and an input refused at a later claim (exit 2) prints the summary first.
# -QuietScript / -LegScript / -UmRunScript / -AgentShare / -ClaimDir / -StagedBuildProbeScript / -ArtifactProbeScript / -GuardReadDelay are seams for the offline tests (tools/repo_hygiene/test_venue_lease_batch.py).
# -BuildCheckSeam is the ssh route's (tools/repo_hygiene/test_venue_build_check_ssh.py).
[CmdletBinding(DefaultParameterSetName = 'Scalar')]
param(
    [ValidateSet('bachelor')][string]$Venue = 'bachelor',
    [Parameter(ParameterSetName = 'Scalar')][string[]]$LegSpec = @(),
    [Parameter(ParameterSetName = 'Scalar')][string]$LegSet = '',
    [Parameter(ParameterSetName = 'Scalar')][ValidateRange(1, 20)][int]$Repeats = 1,
    [Parameter(ParameterSetName = 'Scalar')][ValidateSet('cuda', 'cpu')][string]$Backend,
    [Parameter(Mandatory = $true)][string]$RunDir,
    [Parameter(ParameterSetName = 'Scalar', Mandatory = $true)][ValidatePattern('^[0-9a-f]{40}\z')][string]$SourceCommit,
    [Parameter(ParameterSetName = 'Scalar', Mandatory = $true)][ValidatePattern('^[0-9a-f]{64}$')][string]$BuildManifestSha256,
    # LEASE-BATCH-MULTI-BUILD-1 (item 9): an ordered leg plan, each leg with its own build, backend and arm, run in ONE batched lease series
    [Parameter(ParameterSetName = 'Plan', Mandatory = $true)][string]$LegPlan,
    [Parameter(ParameterSetName = 'Plan')][ValidateSet('AsGiven', 'Interleave', 'ThermalSpread')][string]$PlanOrder = 'AsGiven',
    # BACHELOR-THERMAL-GATE-WAIT-1 (item 10): the earlier lease-batch run dirs whose receipts measure which legs are heavy (-PlanOrder ThermalSpread)
    [Parameter(ParameterSetName = 'Plan')][string[]]$HeatFrom = @(),
    # item 10: a QUIET probe that reads hot is re-probed for up to this long before the leg is THERMAL_HOT_SKIPPED and re-queued (0 = no thermal gate).
    # A SOFT budget, cap + one probe: a probe's own sample window cannot be bounded from here (receipts name the overshoot as thermalWaitOvershootSec)
    [ValidateRange(0, 1800)][int]$ThermalWaitCapSec = 180,
    [ValidateRange(1, 600)][int]$ThermalPollSec = 30,
    [ValidateRange(0, 5)][int]$ThermalRequeueMax = 1,
    # item 11 (BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1, widened to EVERY leg by BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r1): the start-heat ceiling of every leg, paced or unpaced, CPU or CUDA.
    # A leg waits, inside -ThermalWaitCapSec, until the before-leg reading is at or below this mean and has at most this many throttled rows of its window; past the cap it runs TAGGED
    # (class THERMAL_WARM_UNMET, uncounted), never as a quiet leg. The defaults are VenueThermalGate.psm1's (test_venue_thermal_gate.py holds them equal). -ThermalWaitCapSec 0 turns this off too.
    # The names -UnpacedCpuStartMaxMeanC / -UnpacedCpuStartMaxThrottledRows (the #936 names, which said "unpaced CPU only") remain as aliases: existing callers and tests keep working.
    [Alias('UnpacedCpuStartMaxMeanC')][ValidateRange(0.0, 120.0)][double]$StartMaxMeanC = 66.0,
    [Alias('UnpacedCpuStartMaxThrottledRows')][ValidateRange(0, 60)][int]$StartMaxThrottledRows = 0,
    [string]$Purpose = '',
    [string]$SheetCopyDir = '',
    # LEASE-BATCH-RECEIPT-ROOT-1: where every leg's receipt (and the evidence directory beside it) goes. Empty (the default) forwards NOTHING and the leg writes to its own
    # default root, exactly as before. Non-empty: forwarded to EVERY Invoke-VenueLeg.ps1 call (first run and in-lease retry alike), and refused before the run dir, the claim,
    # the lease or any leg when it is not under a .claude-state directory (the leg's own rule, Test-DvUnderClaudeState, applied to the root and to the evidence directory
    # beside it). A calibration round points it at a scratch root so its receipts stop landing in the shared CUDA-HEADROOM-1 receipt root.
    [string]$ReceiptRoot = '',
    # passed through to Wait-VenueQuiet.ps1 (never relaxed here)
    [double]$ThresholdPercent = 20.0,
    [ValidateRange(1, 3600)][int]$RecheckSec = 90,
    # one in-lease probe waits at most this long (and never past the room the lease has left for the leg)
    [ValidateRange(0, 3600)][int]$ProbeMaxWaitSec = 600,
    # r3 (Grok G1 on #817): and never past the agent's idle bound for a parked lease (the running agent's admission.leaseBatch.idleSec, else the agent script's own
    # LeaseBatchIdleSec default: no copy here) less this margin, counted from the last agent job seen to end, so a probe's gate wait (no job) cannot outlast the lease
    # r4 (Grok G6): at or above that bound is refused IDLE_BOUND_CONFIG_REFUSED (exit 15), as is a -CooldownSec at or above the bound less this margin
    [ValidateRange(0, 1800)][int]$ProbeIdleMarginSec = 60,
    # r3 (Grok G1): this many CONSECUTIVE batches that ended LEASE_IDLE_ENDED with no leg launched stop the run (LEASE_IDLE_CHURN, exit 14) instead of a lease after lease
    [ValidateRange(1, 100)][int]$IdleEndedZeroLegMax = 2,
    [ValidateRange(60, 2700)][int]$LegBudgetSec = 360,
    [ValidateRange(0, 900)][int]$LeaseMarginSec = 120,
    [ValidateRange(0, 3600)][int]$CooldownSec = 0,
    [ValidateRange(60, 86400)][int]$OpenAdmissionWaitSec = 7200,
    [string]$DeadlineUtc = '',
    # Bachelor's heavy-slot.py caps, binding (see CAPS above), read LIVE at run start (the 1800 / 5400 / 2700 defaults are only the fallback). Each can only be
    # TIGHTENED: the ranges stop a longer lease, a bigger budget or a longer renew gap, and a cooldown shorter than the live one, a budget above it or a shorter window
    # is refused unless -UmRunScript is an offline stub (LEASE_CAP_RELAXED).
    [ValidateRange(60, 2700)][int]$LeaseCapSec = 2700,
    [ValidateRange(0, 86400)][int]$LeaseCooldownSec = 1800,
    [ValidateRange(60, 10800)][int]$LeaseBudgetSec = 5400,
    [ValidateRange(60, 86400)][int]$LeaseBudgetWindowSec = 10800,
    [ValidateRange(1, 120)][int]$RenewGapMaxSec = 120,
    [ValidateRange(60, 86400)][int]$ClaimTtlSec = 10800,
    # r5 (dot 242171b3 B1): the held claim's expiry is renewed this often (0 = a quarter of -ClaimTtlSec, at most 600 s) for as long as this run holds it
    [ValidateRange(0, 3600)][int]$ClaimRenewSec = 0,
    [ValidateRange(1, 3600)][int]$ClaimPollSec = 30,
    # VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1: -NoTicket reverts to the old ticketless polling race for the claim (a batch takes a FIFO ticket by default)
    [switch]$NoTicket,
    # the cooldown/budget wait is slept in slices of at most this many seconds, the ticket's heartbeat refreshed after each (its lifetime is 3 x this, at least 90 s, however long the wait is)
    [ValidateRange(1, 300)][int]$TicketBeatSec = 300,
    # r5 (sol B1, #663): while this run owns the open job, its runner-liveness sidecar is kept -LivenessWindowSec ahead, rewritten every -LivenessRenewSec
    [ValidateRange(5, 1800)][int]$LivenessWindowSec = 120,
    [ValidateRange(1, 600)][int]$LivenessRenewSec = 30,
    # r3: how long the end of a batch reads a cancelled open's result by name before it types it UNRECONCILED (exit 11)
    [ValidateRange(1, 3600)][int]$CancelReconcileSec = 300,
    [string]$ClaimDir = '',
    [string]$QuietScript = '',
    [string]$LegScript = '',
    [string]$UmRunScript = '',
    [string]$AgentShare = '',
    # LEASE-BATCH-PLAN-ARTIFACT-PREFLIGHT-1 r2: a .ps1 whose text replaces Get-VenueStagedBuildManifest's manifest read (-ProbeScript) or its artifact hash (-ArtifactProbeScript), in the
    # preflight and in the claim guard alike, so a test can time a slow share. Offline only: refused with the real um-run.ps1.
    [string]$StagedBuildProbeScript = '',
    [string]$ArtifactProbeScript = '',
    # VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1: a JSON file that stands for the venue's stagedBuildCheck setting: { route, sshExe, sshArgs, agentRoot, expectedHost, busyProcessNames
    # [, busyRetrySec] } (Resolve-VenueBuildCheckRoute), so a test runs the ssh route with a local program. Offline only: refused with the real um-run.ps1.
    [Parameter(ParameterSetName = 'Plan')][string]$BuildCheckSeam = '',
    # r8 (adversary r7 A3): the export generator the export-budget preflight calls (Get-ExportBudgetRefusal). Default: tools/profiling/bachelor/export-stage-job.ps1. Offline only: refused
    # with the real um-run.ps1, so a production run can never swap the budget check out.
    [string]$ExportBudgetScript = '',
    # r18 (sol r17 B1, EXPORT-VENUE-LEG-1-OPEN-18-2): the export-budget preflight's own read of the leg spec (Get-ExportBudgetRefusal) throws, as a transient sharing violation there would,
    # while every other read of the spec succeeds. Offline only: refused with the real um-run.ps1.
    [switch]$ExportBudgetSpecReadFault,
    # r19 (sol r18 B2 = pass20-A2): the export-budget preflight's own read of the leg spec answers only after this many seconds, as a stalled share read would, while every earlier
    # read of the spec answered. Offline only: refused with the real um-run.ps1.
    [ValidateRange(0, 3600)][int]$ExportBudgetSpecReadDelaySec = 0,
    # r4 (sol r3 B1): '<claim|open>:<existence|identity|spec>=<sec>' makes that guard's read of that kind take <sec> longer, so a test can time a slow file system read inside
    # the guard. Offline only: refused with the real um-run.ps1, like the two probe seams above. r5 (sol r4 B1): '<guard>:rundir=<sec>' delays every read of -RunDir itself, in that
    # guard's worker and on the main thread after it (Wait-RunDirReadSeam), as a -RunDir that stopped answering would. r6: and every TEMP read after it that reaches -RunDir (Get-TempReadSeamMs).
    [string]$GuardReadDelay = '',
    # DV-PLANNED-SPEC-HASH-BIND-R10-DIGEST-KEY-RESIDUE-1: '<n>:<ms>[,<n>:<ms>...]' makes the n-th file-system key lookup of the run (Get-SpecDigestKey's LocateWithin; counted from 1, one per spelled
    # path, as the memo answers every later call) answer <ms> late, so a test can time out one lookup (its bound is 1 s) while the others answer. Offline only: refused with the real um-run.ps1.
    [string]$SpecDigestKeyDelay = ''
)
$ErrorActionPreference = 'Stop'
# DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1 r2 (adversary A3 sibling): a caller's $PSNativeCommandUseErrorActionPreference = $true is inherited by `& script`; with Stop it would turn the
# raw quiet launch's documented non-zero exits into a terminating error. Every raw launch here reads $LASTEXITCODE itself.
$PSNativeCommandUseErrorActionPreference = $false
# BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r11 (adversary-e1b95135.json A1; the class of adversary-e4237b5d.json A4): a caller's $PSDefaultParameterValues is inherited by
# `& script` too. Add-Member:PassThru made the receipt scan's `$Rec | Add-Member` EMIT the record before its schema check returned $null (a rejected line ended the batch,
# and a usable one came back twice, as an array), and ConvertTo-Json:AsArray wrapped every receipt this script writes. Empty for this script's whole scope (as
# Invoke-VenueStageChain.ps1 does); the functions below that also empty it in their own scope keep doing so
$PSDefaultParameterValues = @{}
$here = $PSScriptRoot
Import-Module (Join-Path $here 'VenueChain.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $here 'VenueThermalGate.psm1') -Force
Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force -DisableNameChecking   # LEASE-BATCH-RECEIPT-ROOT-1: Test-DvUnderClaudeState, the leg's own receipt-root rule
# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the leg-spec preflight shared with Invoke-VenueChain.ps1 (the bounded spec read and the leg's own refusals: Read-SpecBytesWithin, Get-BytesSha256,
# Get-LegSpecRefusal and Get-ScalarLegShapeRefusal below call it; the claim-guard worker imports it too)
Import-Module (Join-Path $here 'VenueLegSpecPreflight.psm1') -Force -DisableNameChecking
# VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1 r1 fix 1 (adversary A2): the bounded child's job type compiles on a background runspace from here, long before the first leg (non-blocking).
# r2: after the DualVenueRunner import, so the warm-up holds that module (its Start-DvGitInJob starts each leg suspended in its job) instead of importing a second copy.
[void](& (Get-Module VenueChain) { Initialize-VenueBoundedJobType })
# r9 (sol r8 B2): every thermal-helper call passes its optional parameters explicitly (the dispatch grace below, the Stopwatch now), so an ambient $PSDefaultParameterValues
# entry can never widen the one-second dispatch grace (a probe admitted 50 s past the deadline) or freeze the thermal clock
$ThermalDispatchGraceSec = 1

$script:summaryBeforeExit = $null   # r3: set once a refusal ends a run that already has a batch receipt; the typed refusal prints the summary just before its exit 2
# LEASE-BATCH-CLAIM-WAIT-GUARD-READ-REFUSAL-1 r3 (fable r2): a claim wait can go on past a read given up on, so a later usage stop must not wait out that stuck read, as Stop-PlanRefused does not
function Stop-Usage([string]$Message) { [Console]::Error.WriteLine("BATCH_USAGE $Message"); if ($script:summaryBeforeExit) { & $script:summaryBeforeExit }; try { Complete-VenueProcess -ExitCode 2 } catch { }; exit 2 }
# VENUE-LEG-PLAYBACK-DEBAYER-ARG-1 r3 (adversary on 3770689d A7): ValidateSet binds -Backend CPU as it was typed; everything below reads the one spelling the specs and receipts use
if ($Backend) {
    # (a regex, not ValidateSet alone: the set ignores a soft hyphen, so c<U+00AD>pu bound as cpu and kept its spelling; r4: a refusal is the typed usage exit, like every other bad argument)
    if ($Backend -notmatch '\A(?:cuda|cpu)\z') { Stop-Usage "DVE_BACKEND_INVALID -Backend '$Backend' is not cuda or cpu" }
    $Backend = $Backend.ToLowerInvariant()
}

# `pwsh -File` passes an array argument as ONE string, so -LegSpec a.json,b.json is split on commas (an entry that is itself an existing path is kept whole;
# PWSH-FILE-ARRAY-PASSTHRU-1, test_pwsh_string_array_file_params.py).
# adversary r2b A5: a $null list (-HeatFrom $null) or null entry binds, and Test-Path -LiteralPath $null throws: nulls are dropped first, on their own line so the pinned line below is unchanged
$LegSpec = @($LegSpec | Where-Object { $_ })
$LegSpec = @($LegSpec | ForEach-Object { if (Test-Path -LiteralPath $_) { $_ } else { $_ -split ',' } } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
if (-not $QuietScript) { $QuietScript = Join-Path $here 'Wait-VenueQuiet.ps1' }
if (-not $LegScript) { $LegScript = Join-Path $here 'Invoke-VenueLeg.ps1' }
if (-not $UmRunScript) { $UmRunScript = Join-Path $here '..\um-run.ps1' }
foreach ($s in $QuietScript, $LegScript, $UmRunScript) { if (-not (Test-Path -LiteralPath $s -PathType Leaf)) { Stop-Usage "no script at '$s'" } }
# The caps hold against the real um-run.ps1 (by path or by content): only an offline stub may shorten the cooldown or the budget window.
$realUmRun = [IO.Path]::GetFullPath((Join-Path $here '..\um-run.ps1'))
$umRunIsReal = ([IO.Path]::GetFullPath($UmRunScript) -ieq $realUmRun) -or ((Test-Path -LiteralPath $realUmRun -PathType Leaf) -and (Get-FileHash -LiteralPath $UmRunScript).Hash -ceq (Get-FileHash -LiteralPath $realUmRun).Hash)
if ($umRunIsReal -and $LeaseBudgetWindowSec -lt 10800) {
    Stop-Usage "LEASE_CAP_RELAXED -LeaseBudgetWindowSec $LeaseBudgetWindowSec is looser than Bachelor's 10800 s window"
}
if ($umRunIsReal -and ($StagedBuildProbeScript -or $ArtifactProbeScript)) { Stop-Usage '-StagedBuildProbeScript and -ArtifactProbeScript are offline test seams: with the real um-run.ps1 the staged build is read from the share' }
if ($umRunIsReal -and $BuildCheckSeam) { Stop-Usage '-BuildCheckSeam is an offline test seam: with the real um-run.ps1 the staged build is checked by the venue''s own setting in venues.json' }
if ($umRunIsReal -and $ExportBudgetScript) { Stop-Usage '-ExportBudgetScript is an offline test seam: with the real um-run.ps1 the export budget is always read from the real export generator' }
if ($umRunIsReal -and $ExportBudgetSpecReadFault) { Stop-Usage '-ExportBudgetSpecReadFault is an offline test seam: with the real um-run.ps1 the export budget preflight reads the spec as it is' }
if ($umRunIsReal -and $ExportBudgetSpecReadDelaySec -gt 0) { Stop-Usage '-ExportBudgetSpecReadDelaySec is an offline test seam: with the real um-run.ps1 the export budget preflight reads the spec as it is' }
if (-not $ExportBudgetScript) { $ExportBudgetScript = Join-Path $here '..\bachelor\export-stage-job.ps1' }
# r11 (sol r9 B1): the export-budget preflight child's bounds (Get-ExportBudgetRefusal): a hard cap per child, and the seconds kept back from the room before -DeadlineUtc for the typed refusal
$script:ExportBudgetPreflightCapSec = 120
$script:ExportBudgetPreflightReserveSec = 2
$script:ExportBudgetPreflightCleanupMs = 1500   # (adversary r11 A6: the one budget the killed child's kill wait and stream waits share, taken out of the room before the bound is set)
# r19 (sol r18 B1): the sha256 of the leg spec bytes the export-budget preflight judged, by spec path (Get-ExportBudgetRefusal records it). Every later read of that spec before a
# lease or a leg is compared with it (Get-InputContentRefusal, and the leg itself through -ExpectSpecSha256), so a lease is never spent on bytes the budget did not judge.
# DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1 r3 (adversary pass 2 A2): ORDINAL keys. A PowerShell @{} folds case, so on a case-sensitive directory two distinct files A.json and
# a.json shared one digest and the second read overwrote the first's (a false SPEC_CHANGED_AFTER_PREFLIGHT before the claim, and the guard and child bound to the other file's bytes).
$script:SpecBudgetSha256 = [Collections.Hashtable]::new([StringComparer]::Ordinal)
$script:SpecShapeSha256 = [Collections.Hashtable]::new([StringComparer]::Ordinal)   # (and of the bytes the preflight's shape check judged, which the budget's read must equal)
$script:SpecPlannedLegType = [Collections.Hashtable]::new([StringComparer]::Ordinal)   # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r6: spec digest key -> planned leg type judged from the preflight's bytes
$script:SpecUnpaced = [Collections.Hashtable]::new([StringComparer]::Ordinal)   # BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1: spec digest key -> $true when the preflight's bytes carry generatorArgs.unpaced = the JSON boolean true
$script:SpecFirstBackend = [Collections.Hashtable]::new([StringComparer]::Ordinal)   # (and the first backend those bytes list: the one a leg planned with no backend runs)
# DV-PLANNED-SPEC-HASH-BIND-R10-DIGEST-KEY-RESIDUE-1 (key r10 B1): the key those two maps are read and written under, resolved ONCE per spelled path (Get-SpecDigestKey), and the offline delay seam's state
$script:SpecDigestKeyMemo = [Collections.Hashtable]::new([StringComparer]::Ordinal)
$script:SpecDigestKeyCalls = 0
$script:SpecDigestKeyFallback = [Collections.Hashtable]::new([StringComparer]::Ordinal)
$script:SpecDigestKeyDelayMs = @{}
if ($SpecDigestKeyDelay) {
    if ($umRunIsReal) { Stop-Usage '-SpecDigestKeyDelay is an offline test seam: with the real um-run.ps1 the spec digest key is looked up as it is' }
    foreach ($pair in ($SpecDigestKeyDelay -split ',')) {
        # (the ordinal counts from 1; adversary pass 2 A9: a 0 named a lookup that never exists)
        if ($pair.Trim() -cnotmatch '^([1-9][0-9]{0,3}):([0-9]{1,6})\z') { Stop-Usage "-SpecDigestKeyDelay '$SpecDigestKeyDelay' is not <n>:<ms>[,<n>:<ms>...]" }
        $script:SpecDigestKeyDelayMs[[int]$Matches[1]] = [int]$Matches[2]
    }
}
foreach ($s in @($StagedBuildProbeScript, $ArtifactProbeScript) | Where-Object { $_ }) { if (-not (Test-Path -LiteralPath $s -PathType Leaf)) { Stop-Usage "no script at '$s'" } }
$stagedBuildProbe = $(if ($StagedBuildProbeScript) { [scriptblock]::Create([IO.File]::ReadAllText($StagedBuildProbeScript)) } else { $null })
$artifactProbe = $(if ($ArtifactProbeScript) { [scriptblock]::Create([IO.File]::ReadAllText($ArtifactProbeScript)) } else { $null })
if ($umRunIsReal -and $GuardReadDelay) { Stop-Usage '-GuardReadDelay is an offline test seam: with the real um-run.ps1 the guard reads are never delayed' }
$script:guardDelaySeam = $null; $script:lastGuardSeam = $null
if ($GuardReadDelay) {
    # r4 adversary A3: [0-9], not \d, which also matches non-ASCII decimal digits that [int] then throws on. r5: rundir delays every read of -RunDir itself, in that guard and after it
    # x<n>: only the first n reads of that kind stall (a read that was slow once, then answered); $null left means every one. Not for rundir, whose main-thread reads do not share the count
    if ($GuardReadDelay -cnotmatch '^(claim|open):(?!rundir=[0-9]+x)(existence|identity|spec|rundir)=([0-9]{1,4})(?:x([0-9]{1,2}))?\z') { Stop-Usage "-GuardReadDelay '$GuardReadDelay' is not <claim|open>:<existence|identity|spec|rundir>=<sec>[x<n>]" }
    $script:guardDelaySeam = [pscustomobject]@{ guard = $Matches[1]; read = $Matches[2]; ms = [int]$Matches[3] * 1000; left = $(if ($Matches[4]) { [hashtable]::Synchronized(@{ n = [int]$Matches[4] }) } else { $null }) }
}
$cooldownExplicit = $PSBoundParameters.ContainsKey('LeaseCooldownSec'); $budgetExplicit = $PSBoundParameters.ContainsKey('LeaseBudgetSec')
if ($ClaimRenewSec -eq 0) { $ClaimRenewSec = [int][Math]::Max(1, [Math]::Min(600, [Math]::Floor($ClaimTtlSec / 4))) }
if (2 * $ClaimRenewSec -gt $ClaimTtlSec) { Stop-Usage "-ClaimRenewSec $ClaimRenewSec is over half of -ClaimTtlSec ${ClaimTtlSec}: one late renewal would let the claim expire" }
if (2 * $LivenessRenewSec -gt $LivenessWindowSec) { Stop-Usage "-LivenessRenewSec $LivenessRenewSec is over half of -LivenessWindowSec ${LivenessWindowSec}: one late write would lapse a live runner" }
$legPlanMode = ($PSCmdlet.ParameterSetName -ceq 'Plan')
# VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1: the resolved route (set by the -LegPlan preflight; the scalar forms hash no build), and this batch's own lease id while the open guard runs
$script:buildCheck = $null; $script:buildCheckLeaseId = ''
# -PlanOrder binds case-insensitively; every later test of it is case-sensitive, so name the canonical spelling once (sol r3 A1)
$PlanOrder = @('AsGiven', 'Interleave', 'ThermalSpread') | Where-Object { $_ -ieq $PlanOrder } | Select-Object -First 1
$HeatFrom = @($HeatFrom | Where-Object { $_ })
# r3 pass 2 A5: a path Test-Path cannot probe (a NUL in it) is not an existing path, never a throw
$HeatFrom = @($HeatFrom | ForEach-Object { $p = $_; $isPath = $(try { [bool](Test-Path -LiteralPath $p) } catch { $false }); if ($isPath) { $p } else { $p -split ',' | ForEach-Object { $_.Trim() } } } | Where-Object { $_ })
if ($HeatFrom.Count -gt 0 -and $PlanOrder -cne 'ThermalSpread') { Stop-Usage '-HeatFrom is read only by -PlanOrder ThermalSpread' }
if (-not $legPlanMode -and (($LegSpec.Count -gt 0) -eq [bool]$LegSet)) { Stop-Usage 'name the legs with exactly one of -LegSpec <path>... or -LegSet <name>' }
if (-not $AgentShare) { $AgentShare = try { [string](([IO.File]::ReadAllText((Join-Path $here 'venues.json')) | ConvertFrom-Json).venues.$Venue.agentShare) } catch { '' } }
if (-not $AgentShare) { Stop-Usage "venues.json names no agentShare for $Venue" }
# LEASE-BATCH-RECEIPT-ROOT-1: -ReceiptRoot is checked with the leg's own rule (Invoke-VenueLeg.ps1 DVE_RECEIPT_ROOT_MUST_STAY_LOCAL: the root, and the evidence directory beside it)
# BEFORE the run dir, the claim, the lease or any leg exists, so a bad root takes nothing. A blank root is "not given", as the leg reads it. Given, it is forwarded as a full path
# (the leg is a child of this process, but a relative root must not depend on the child's directory).
if ([string]::IsNullOrWhiteSpace($ReceiptRoot)) { $ReceiptRoot = '' }
else {
    # r5 ADV-A1: the RAW value goes to the one helper. It judges the raw spelling first (either slash, device forms) and resolves a relative value ONCE, against the POWERSHELL location
    # (adversary f1c42e80 A1) on the FileSystem provider only; a normalisation of our own here would rewrite `//?/C:/x` or `\/host\share` into a spelling the helper accepts.
    # r4 A2-A4: the helper RETURNS the normalised full path it certified (a device path is refused, a link onto a share is followed) and THAT is what every leg is handed
    $rrCert = Test-DvLocalReceiptRoot -Path $ReceiptRoot
    if (-not $rrCert) { Stop-Usage 'RECEIPT_ROOT_MUST_STAY_LOCAL -ReceiptRoot must be a LOCAL path (no UNC, device path, venue agentShare or network drive) under a .claude-state directory: a receipt and its evidence name an owner clip''s run' }
    $ReceiptRoot = $rrCert
    $evCert = Test-DvLocalReceiptRoot -Path (Join-Path (Split-Path -Parent $ReceiptRoot) 'evidence')
    if (-not $evCert) { Stop-Usage 'RECEIPT_ROOT_MUST_STAY_LOCAL the evidence directory beside -ReceiptRoot must be a LOCAL path (no UNC, device path, venue agentShare or network drive) under a .claude-state directory: the run evidence names an owner clip''s run' }
}
New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$RunDir = (Resolve-Path -LiteralPath $RunDir).Path
$jobDir = Join-Path $RunDir 'batch-jobs'
New-Item -ItemType Directory -Force -Path $jobDir | Out-Null
$batchLog = Join-Path $RunDir 'batch.log'
$t0 = [DateTime]::UtcNow
$deadline = $(if ($DeadlineUtc) { [DateTimeOffset]::Parse($DeadlineUtc, [Globalization.CultureInfo]::InvariantCulture).UtcDateTime } else { $t0.AddHours(6) })
$pwshExe = [Environment]::ProcessPath
if (-not $Purpose) { $Purpose = "Invoke-VenueLeaseBatch $(Split-Path -Leaf $RunDir)" }

$script:RunOutputAliased = $false; $script:openAliasHit = $null; $script:suppressionHit = $null; $script:keeperStoppedEarly = $false; $script:keeperStoppedInTime = $null; $script:outputRedirect = $null
# r16 (sol r15 B1): the job ids um-run.ps1 was called for (Submit-AgentJob sets one just before the call), so a job whose file was never complete here is known never sent
$script:umRunCalled = @{}
function L([string]$Message) {
    $line = "$([DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')) $Message"
    # r13 (adversary r13 pass 2 A1): once an accepted input was found to BE a runner output after the open, nothing more is written into -RunDir (batch.log may be that input); stderr carries the line
    if ($script:RunOutputAliased) { [Console]::Error.WriteLine($line); return }
    # r7 (key3 opus r6, sol r6 B1/B2, Dot 16:48Z): every writer into -RunDir asks Test-RunDirWrite right before it writes; a refusal turns the suppression on and the line goes to stderr
    if (-not (Test-RunDirWrite $batchLog)) { [Console]::Error.WriteLine($line); return }
    try { Add-Content -LiteralPath $batchLog -Value $line } catch { Register-LogFailure $_.Exception.Message; throw }   # r7 (adversary A1): every append failure is counted and said, whichever call site wrote the line
    Write-Output $line
}

# r6 (Dot r5 B5): the log is best effort wherever a mandatory step (keeper stop, claim release, receipt, summary, exit code) follows it. A batch.log another process holds
# exclusively must not skip them: the failure is swallowed, counted (logWriteFailures in the receipt and the summary), said once on stderr, and the line still reaches stdout.
$script:logWriteFailures = 0
function Register-LogFailure([string]$Why) {
    $script:logWriteFailures++
    if ($script:logWriteFailures -eq 1) { try { [Console]::Error.WriteLine("BATCH_LOG_FAILED the batch log cannot be written ($($Why -replace '\s+', ' ')); later failures are counted in the batch receipt as logWriteFailures") } catch { } }
}
function LogBest([string]$Message) {
    $failuresBefore = $script:logWriteFailures
    try { L $Message } catch {
        if ($script:logWriteFailures -eq $failuresBefore) { Register-LogFailure $_.Exception.Message }   # L counts a failed append itself
        try { Write-Output "$([DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')) $Message" } catch { }
    }
}

function Stop-PlanRefused([string]$Reason, [int]$Item, [string]$Detail) {
    # LEASE-BATCH-MULTI-BUILD-1 (item 9a): a -LegPlan item that cannot run refuses the WHOLE plan before any claim, open or lease. Nothing was submitted.
    $line = "LEG_PLAN_REFUSED reason=$Reason$(if ($Item -gt 0) { " item=$Item" }) $Detail"
    # The log line is best effort (sol r3 A5): a batch.log another process holds must not turn the typed refusal into an unhandled exit 1 with no BATCH_USAGE line.
    # r9: not for a refusal of an input that IS a runner output (it may be batch.log itself): the refusal must leave that file as it found it; stderr carries the line.
    # r16 (adversary r16 A1, the class): and not through a batch.log that is a link (more than one name, or a reparse point): its other name can be an input any refusal
    # names (a staged manifest refused for its digest), so only a plain one-name batch.log, or none yet, is appended to. One that cannot be read is not appended to either.
    # r4: nor once the guard could not verify where an input is (Invoke-InputGuard, locationUnknown): batch.log may be that input. r5 (sol r4 B1 sibling): and then batch.log is not
    # even probed -- the guard gave up on that location, and a -RunDir that stopped answering would hold the probe before the typed refusal
    $logPlain = $false
    # r7: nor for an input that no longer resolves (it is exactly when a write is unsafe), and only through the write guard (Test-RunDirWrite)
    # r7 pass 3 (adversary r7 pass 2 A4): nor for OUTPUT_ZONE_UNRESOLVED: the guard could not tell whether the refused input is batch.log (before any input is accepted nothing is compared)
    if (-not $script:RunOutputAliased -and $Reason -cnotin @('LEG_SPEC_IS_RUN_OUTPUT', 'LEG_PLAN_IS_RUN_OUTPUT', 'BUILD_MANIFEST_IS_RUN_OUTPUT', 'INPUT_VANISHED', 'INPUT_UNREADABLE', 'OUTPUT_ZONE_UNRESOLVED')) {
        try {
            Wait-RunDirReadSeam
            if (-not (Test-Path -LiteralPath $batchLog)) { $logPlain = $true }
            elseif (-not ((Get-Item -LiteralPath $batchLog -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) -and (Get-FileIdentity $batchLog).links -le 1) { $logPlain = $true }
        } catch { }
    }
    if ($logPlain -and (Test-RunDirWrite $batchLog)) {
        # r3 pass 3 (adversary r3 A1): a failed append is counted when a summary follows (a refusal once a batch receipt exists), so the count that summary reports includes it
        try { Add-Content -LiteralPath $batchLog -Value "$([DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')) $line" } catch { if ($script:summaryBeforeExit) { Register-LogFailure $_.Exception.Message } }
    }
    [Console]::Error.WriteLine("BATCH_USAGE $line")
    # r3 pass 3: the summary is the LAST thing this run writes, after the refusal line, so no append it reports on is still to come
    if ($script:summaryBeforeExit) { & $script:summaryBeforeExit }
    try { Complete-VenueProcess -ExitCode 2 } catch { }
    exit 2
}

# r9 (Sol r8 / Dot B7 / card LEASE-BATCH-RUNDIR-OUTPUT-COLLISION-GUARD-1): every file this runner writes under -RunDir, in ONE place. An input (a plan, a leg spec) that resolves to one
# of them would be overwritten or appended to after the lease opened, so preflight refuses it before any claim. A new output is added HERE and nowhere else: the files named
# directly in RunDir (leaf patterns, matched whole and case-insensitively) and the subdirectories the runner owns (anything under them).
# r9 B2: the runner-owned leaf names are matched with THIS option, not -imatch: -imatch follows the process culture (tr-TR: `QUIET-A.OUT.TXT` would not match `^quiet-`), and the file system treats those spellings as one file.
# r10 C1: the option (IgnoreCase -bor CultureInvariant) is spelled out at each call below, never kept in a $script: variable: the claim guard runs these functions in a SEPARATE runspace
# ($script:GuardWorkerFunctions) that receives only the function bodies and the named values of Invoke-InputGuard's $vars, so a script-scope option read there was $null, and
# [regex]::IsMatch(string, string, $null) has no overload (every input came back OUTPUT_ZONE_UNRESOLVED / LEG_PLAN_INVALID).
$script:RunDirOutputLeafPatterns = @(
    '^quiet-.+\.out\.txt\z'     # Invoke-QuietProbe: each probe's output
    '^leg-.+\.out\.txt\z'       # the leg's output (leg-<name>-b<nn>-a<n>.out.txt)
    '^gate\.log\z'              # Wait-VenueQuiet -GateLog
    '^batch-\d+\.json\z'        # the per-batch receipt
    '^batches\.jsonl\z'         # one line per batch
    '^batch\.log\z'             # one line per event
    '^leg-plan\.json\z'         # the validated -LegPlan run record
)
$script:RunDirOutputDirs = @('batch-jobs', 'quiet')   # the agent job files; Wait-VenueQuiet -WorkDir

function Get-PhysicalPath([string]$Path) {
    # r10 (adversary r9 A1): the path the file system opens for $Path, every junction, symlink, subst and 8.3 spelling resolved (GetFinalPathNameByHandle), so two spellings
    # of one file compare equal. THE one resolver of every comparison below. Throws when the path cannot be opened (the caller refuses: an unknown location is not a safe one).
    if (-not ('VenueLeaseBatchFinalPath' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
public static class VenueLeaseBatchFinalPath {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFinalPathNameByHandleW(SafeFileHandle handle, StringBuilder buffer, uint length, uint flags);
    [StructLayout(LayoutKind.Sequential)]
    struct FileTime { public uint Low; public uint High; }
    [StructLayout(LayoutKind.Sequential)]
    struct ByHandleFileInformation {
        public uint Attributes; public FileTime Created; public FileTime Accessed; public FileTime Written;
        public uint VolumeSerial; public uint SizeHigh; public uint SizeLow; public uint Links; public uint IndexHigh; public uint IndexLow;
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle handle, out ByHandleFileInformation info);
    // volume serial + file index = the file's identity, whatever name or link reached it (a hard link is a second name for the same file); Links is how many names it has
    public static string Identity(string path, out uint links) {
        using (SafeFileHandle h = CreateFileW(path, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
            if (h.IsInvalid) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
            links = info.Links;
            return info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
        }
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool GetVolumeInformationW(string root, StringBuilder volumeName, uint volumeNameSize, out uint serial, out uint maxComponent, out uint flags, StringBuilder fsName, uint fsNameSize);
    // r11 (sol r10 blocker 2): the longest single path component the volume holding $root accepts (255 on NTFS)
    public static int MaxComponent(string root) {
        uint serial, maxComponent, flags;
        if (!GetVolumeInformationW(root, null, 0, out serial, out maxComponent, out flags, null, 0)) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
        return (int)maxComponent;
    }
    public static string Resolve(string path) {
        // access 0 (attributes only), share all, OPEN_EXISTING, BACKUP_SEMANTICS (a directory opens too); no OPEN_REPARSE_POINT, so a link is followed to its target
        using (SafeFileHandle h = CreateFileW(path, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
            if (h.IsInvalid) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
            uint size = 1024;
            while (true) {
                StringBuilder sb = new StringBuilder((int)size);
                uint n = GetFinalPathNameByHandleW(h, sb, size, 0);
                if (n == 0) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
                if (n < size) {
                    string s = sb.ToString();
                    if (s.StartsWith(@"\\?\UNC\", StringComparison.Ordinal)) { return @"\\" + s.Substring(8); }
                    if (s.StartsWith(@"\\?\", StringComparison.Ordinal)) { return s.Substring(4); }
                    return s;
                }
                size = n + 1;
            }
        }
    }
    // r5 (adversary r5 A1): the path's final path and identity read on a pool thread and given up on after timeoutMs, so a path that stopped answering cannot hold the caller.
    // delayMs is the offline -GuardReadDelay seam (0 in production). false = no answer in time, or the read failed (the path cannot be opened now).
    public static bool LocateWithin(string path, int delayMs, int timeoutMs, out string physical, out string key) {
        physical = null; key = null;
        System.Threading.Tasks.Task<string[]> t = System.Threading.Tasks.Task.Run(() => { if (delayMs > 0) { System.Threading.Thread.Sleep(delayMs); } uint l; string k = Identity(path, out l); return new string[] { Resolve(path), k }; });
        try { if (!t.Wait(timeoutMs)) { return false; } } catch (AggregateException) { return false; }
        physical = t.Result[0]; key = t.Result[1];
        return true;
    }
    // r6 (sol r5 B1 = key3 r5 B1): TEMP's final path, then the identity of each folder in ancestors that exists ("" for one that does not), read on a pool thread the caller waits for
    // with Finish and gives up on at its bound, so a TEMP that reaches a -RunDir that stopped answering (a junction into it, a second name for it) cannot hold the caller.
    // resolveDelayMs / identityDelayMs are the offline -GuardReadDelay seam (0 in production).
    public static System.Threading.Tasks.Task<string[]> StartWalk(string path, string[] ancestors, int resolveDelayMs, int identityDelayMs) {
        return System.Threading.Tasks.Task.Run(() => {
            if (resolveDelayMs > 0) { System.Threading.Thread.Sleep(resolveDelayMs); }
            string[] r = new string[ancestors.Length + 1];
            r[0] = Resolve(path);
            if (identityDelayMs > 0) { System.Threading.Thread.Sleep(identityDelayMs); }
            for (int i = 0; i < ancestors.Length; i++) { uint l; r[i + 1] = System.IO.Directory.Exists(ancestors[i]) ? Identity(ancestors[i], out l) : ""; }
            return r;
        });
    }
    // false = no answer within timeoutMs (0: only one already in), or the walk failed (error says why)
    public static bool Finish(System.Threading.Tasks.Task<string[]> t, int timeoutMs, out string[] result, out string error) {
        result = null; error = null;
        try { if (!t.Wait(Math.Max(0, timeoutMs))) { return false; } } catch (AggregateException e) { error = e.InnerException != null ? e.InnerException.Message : e.Message; return false; }
        result = t.Result;
        return true;
    }
}
'@
    }
    [VenueLeaseBatchFinalPath]::Resolve([IO.Path]::GetFullPath($Path))
}

function Get-FileIdentity([string]$Path) {
    # r10 (adversary r10 A1): a hard link has its own final path but is the SAME file, so a path comparison cannot see it; the volume + file index can. links > 1 = the file has another name.
    [uint32]$links = 0
    $key = [VenueLeaseBatchFinalPath]::Identity([IO.Path]::GetFullPath($Path), [ref]$links)
    [pscustomobject]@{ key = $key; links = [int]$links }
}

# r11 (sol r10 blocker 1 / fable H1; card LEASE-BATCH-MULTI-BUILD-1): the runner's outputs are not only the files in -RunDir. VenueChain.psm1 also writes, under the claim dir, every
# file it names with Join-Path / Get-VenueClaimPath / Get-VenueTicketDir / Get-VenueLeaseLedgerPath: <venue>.claim.json (Invoke-VenueClaimAttempt creates it, Update-VenueClaim rewrites it,
# Remove-VenueClaimIfUnchanged deletes it, and deletes an unparseable one as a stale claim), <venue>.lease-ledger.jsonl (Add-VenueLeaseLedger appends) and <venue>.tickets\ (New-VenueTicket
# creates <ticks>-p<pid>-<start>.ticket.json files there). The claim dir is a second zone beside -RunDir (they may be the same folder), listed here and nowhere else, like the -RunDir one above.
$script:ClaimDirOutputLeafPatterns = @(
    ('^' + [regex]::Escape("$Venue.claim.json") + '\z')
    ('^' + [regex]::Escape("$Venue.lease-ledger.jsonl") + '\z')
)
$script:ClaimDirOutputDirs = @("$Venue.tickets")
$script:ClaimDirPath = $(try { [string](Split-Path -Parent (Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir)) } catch { '' })
# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 r2 (r1 adversary pass 3 A8, the batch sibling): -SheetCopyDir is a third zone. Invoke-VenueLeg copies a look leg's contact sheet there with -Force as
# sheet-<legId>-<venue>-<backend>-<flavor>.png, so an input that IS one of those names (or a link of one) would be overwritten after the lease opened.
$script:SheetCopyDirOutputLeafPatterns = @('^(sheet|strip)-.+\.png\z')   # (r2 adversary pass 2 A2: the visual strip, strip-<legId>-<venue>-<backend>-<commit>-<stamp>.png, too)
# (r7, adversary c329548b A6 sibling: VenueLegSpecPreflight.psm1 Resolve-VenueFileSystemPath, the chain's rule: only a FileSystem answer is a folder; another provider's internal
# path, Env:TEMP -> TEMP, is never retargeted to a relative folder. The leg writes no file through another provider, so that -SheetCopyDir is no file zone.)
# r13 (adversary r12 A1, the batch sibling): a -SheetCopyDir of only white space (U+00A0 included) is ABSENT to the leg ([string]::IsNullOrWhiteSpace), which then copies its strip
# into the default folder, but truthy here, which left that folder out of every guard. Such a value is refused before any claim (fail closed).
if ($SheetCopyDir -and [string]::IsNullOrWhiteSpace($SheetCopyDir)) { Stop-Usage "SHEET_COPY_DIR_BLANK -SheetCopyDir is only white space, which the leg reads as no folder (it copies its strip into its default folder instead); give a folder or omit the parameter; nothing was claimed" }
$script:SheetCopyDirPath = $(if ($SheetCopyDir) { [string](Resolve-VenueFileSystemPath -Path $SheetCopyDir) } else { '' })
# r10 (adversary pass 13 A3, the batch sibling): with no -SheetCopyDir the leg STILL copies its visual strip, with -Force, into <its receipt root>\..\sheets (Invoke-VenueLeg.ps1
# $stripDir: -ReceiptRoot, which the batch forwards, else the leg's default under its main checkout). That folder is a fourth zone (strip names only: no look sheet is copied
# without -SheetCopyDir), derived by the leg's own rule (VenueLegSpecPreflight.psm1 Get-VenueLegDefaultStripDir).
$script:DefaultStripDirPath = $(if (-not $SheetCopyDir) { [string](Get-VenueLegDefaultStripDir -LegScript $LegScript -ReceiptRoot $ReceiptRoot) } else { '' })
# r13 (adversary r12 A2, the batch sibling): '' is UNKNOWN, not "no folder" (a refused root and a root that could not be inspected, such as a venues.json held open, read the same),
# and the cached '' kept the zone out of every later guard while the leg could still certify the root and copy its strip. It is refused before any claim (fail closed).
if (-not $SheetCopyDir -and -not $script:DefaultStripDirPath) { Stop-Usage "LEG_SPEC_IS_RUN_OUTPUT the leg's default strip folder (<its receipt root>\..\sheets) cannot be derived now, so an input linked under one of its strip names cannot be ruled out; give -SheetCopyDir or retry; nothing was claimed" }
$script:DefaultStripDirOutputLeafPatterns = @('^strip-.+\.png\z')

function Remove-TrailingSeparator([string]$Path) {
    # r12 (adversary r12 A2): TrimEnd('\') turns the drive root C:\ into C:, which every file API reads as the drive's CURRENT directory, so a guard that listed a root zone looked at the
    # wrong folder and missed a hard link or a link directly under it. A drive root keeps its one backslash; every other path (UNC share roots too) loses its trailing ones.
    $t = $Path.TrimEnd('\')
    if ($t -match '^[A-Za-z]:\z') { return $t + '\' }
    $t
}

function Get-OutputZones {
    # The folders this run writes into: -RunDir, then the claim dir when it already exists (nothing can sit in one that does not). root = the PHYSICAL path.
    # r13: rootId / ownedIds are the zone's and each existing owned directory's file identity (Get-RunDirOutputRefusal fills them)
    Wait-GuardReadSeam 'rundir'
    $zones = @([pscustomobject]@{ label = '-RunDir'; root = (Remove-TrailingSeparator (Get-PhysicalPath $RunDir)); leaf = $script:RunDirOutputLeafPatterns; dirs = $script:RunDirOutputDirs; linked = @(); rootId = $null; ownedIds = @{} })
    if ($script:ClaimDirPath -and (Test-Path -LiteralPath $script:ClaimDirPath -PathType Container)) {
        $zones += [pscustomobject]@{ label = '-ClaimDir'; root = (Remove-TrailingSeparator (Get-PhysicalPath $script:ClaimDirPath)); leaf = $script:ClaimDirOutputLeafPatterns; dirs = $script:ClaimDirOutputDirs; linked = @(); rootId = $null; ownedIds = @{} }
    }
    if ($script:SheetCopyDirPath -and (Test-Path -LiteralPath $script:SheetCopyDirPath -PathType Container)) {   # (r2: the sheet copies, when that folder already exists)
        # r3 (adversary-95105816.json A2): leafDirsDeep, because the leg COPIES to these names: an existing directory at one receives the copy inside it, so Get-RunDirOutputRefusal
        # treats every such directory as an owned directory of this zone (links below it, files hard-linked into it, inputs inside it)
        $zones += [pscustomobject]@{ label = '-SheetCopyDir'; root = (Remove-TrailingSeparator (Get-PhysicalPath $script:SheetCopyDirPath)); leaf = $script:SheetCopyDirOutputLeafPatterns; dirs = @(); linked = @(); rootId = $null; ownedIds = @{}; leafDirsDeep = $true }
    }
    if ($script:DefaultStripDirPath -and (Test-Path -LiteralPath $script:DefaultStripDirPath -PathType Container)) {   # (r10, pass 13 A3: the leg's default strip folder)
        $zones += [pscustomobject]@{ label = 'the leg''s default strip folder'; root = (Remove-TrailingSeparator (Get-PhysicalPath $script:DefaultStripDirPath)); leaf = $script:DefaultStripDirOutputLeafPatterns; dirs = @(); linked = @(); rootId = $null; ownedIds = @{}; leafDirsDeep = $true }
    }
    $zones
}

function Get-RunDirOutputRefusal([string]$Path) {
    # '' when $Path is not a file this run writes; else the sentence for the refusal. r10 (adversary r9 A1): PHYSICAL paths on both sides (Get-PhysicalPath), so neither a spelling of -RunDir
    # (\.\, ..\, a trailing \) nor a junction or symlink that reaches it (the input, an ancestor of it, or -RunDir itself) slips past. Every caller goes through here, and so does the
    # re-check once the claim is held (Get-InputOutputRefusal). r11: and the same for each zone of Get-OutputZones (-RunDir, then the claim dir).
    # r5b (adversary r5b A2): $script:refusalInputUnopened says whether a refusal came from the input ITSELF not opening (Get-InputOutputRefusal never calls that an alias)
    # r6 (sol r5b B1 = Dot A1; card LEASE-BATCH-ZONE-UNRESOLVED-LABEL-1; RPF-06): $script:refusalOutputUnresolved says the input opened but an OUTPUT could not be inspected (a dangling
    # runner-owned link, a zone that will not list or identify): the guard has no answer about this input, which is OUTPUT_ZONE_UNRESOLVED, never "the input is a runner output"
    $hardLinkOf = ''; $hardLinkZone = $null; $script:refusalInputUnopened = $false; $script:refusalOutputUnresolved = $false
    try {
        try { $full = Get-PhysicalPath $Path } catch { $script:refusalInputUnopened = $true; throw }
        $zones = @(Get-OutputZones)
        foreach ($z in $zones) {
            # r3 (adversary-95105816.json A2): in a zone whose leaf names are copy destinations (leafDirsDeep: -SheetCopyDir), a DIRECTORY at such a name (a link to one included)
            # is an owned directory: the copy writes inside it. Listed once here, it then takes every owned-directory check below (nested links, hard links, inputs inside it).
            if ($z.PSObject.Properties['leafDirsDeep'] -and $z.leafDirsDeep) {
                $leafDirs = @(Get-ChildItem -LiteralPath $z.root -Force -Directory -ErrorAction Stop | Where-Object { $n = $_.Name; @($z.leaf | Where-Object { [regex]::IsMatch($n, $_, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant) }).Count -gt 0 } | ForEach-Object { $_.Name })
                $z.dirs = @(@($z.dirs) + $leafDirs)
            }
            # a runner-owned name inside the zone that is itself a link: what the runner writes under that name lands at the link's target, so the target is the output
            $linked = @()
            foreach ($c in @(Get-ChildItem -LiteralPath $z.root -Force -ErrorAction Stop | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint })) {
                $owned = ($c.Name -iin $z.dirs)
                foreach ($p in $z.leaf) { if ([regex]::IsMatch($c.Name, $p, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)) { $owned = $true } }
                if ($owned) { $linked += [pscustomobject]@{ name = $c.Name; isDir = [bool]$c.PSIsContainer; physical = (Get-PhysicalPath $c.FullName) } }
            }
            # r12 pass 2 (adversary r12 A1'): and a link BELOW an owned directory (quiet\x.job.ps1 -> a spec, or a junction in it) writes through just the same, whatever the target's link count:
            # anything under an owned directory is a runner output, so every reparse point found there is listed with its physical target. A link that cannot be resolved points at nothing.
            foreach ($d in $z.dirs) {
                $dp = Join-Path $z.root $d
                $top = @($linked | Where-Object { $_.isDir -and $_.name -ieq $d })
                if ($top.Count -gt 0) { $dp = $top[0].physical }
                if (-not (Test-Path -LiteralPath $dp -PathType Container)) { continue }
                foreach ($c in @(Get-ChildItem -LiteralPath $dp -Force -Recurse -ErrorAction Stop | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint })) {
                    $target = $(try { Get-PhysicalPath $c.FullName } catch { $null })
                    if ($target) { $linked += [pscustomobject]@{ name = $c.Name; isDir = [bool]$c.PSIsContainer; physical = $target; nested = $true } }
                }
            }
            $z.linked = $linked
            # r13 (Dot A2''): a final path has more than one SPELLING (\\localhost\C$\run\gate.log and C:\run\gate.log are one file, one link, no reparse point), so every location
            # below is also compared by identity (volume serial + file index), which no spelling changes. One that cannot be read refuses the input (the catch).
            $z.rootId = (Get-FileIdentity $z.root).key
            foreach ($d in $z.dirs) { $dp = Join-Path $z.root $d; if (Test-Path -LiteralPath $dp -PathType Container) { $z.ownedIds[$d] = (Get-FileIdentity $dp).key } }
            foreach ($l in $z.linked) { $l | Add-Member -NotePropertyName id -NotePropertyValue (Get-FileIdentity $l.physical).key }
        }
        # r10 (adversary r10 A1): and a HARD link is a second name for the same file, with its own final path, so the paths differ while the file is the one the runner writes. Compare file
        # identity: only an input with more than one name can be one, and then only the outputs that already exist can be its other name.
        try { $id = Get-FileIdentity $full } catch { $script:refusalInputUnopened = $true; throw }
        # r13 (Dot A2''): the identity of every directory above the input, nearest first, for the zone and owned-directory comparisons below
        $aboveIds = [System.Collections.Generic.List[string]]::new()
        $a = [IO.Path]::GetDirectoryName($full)
        try { while ($a) { $aboveIds.Add((Get-FileIdentity $a).key); $a = [IO.Path]::GetDirectoryName($a) } } catch { $script:refusalInputUnopened = $true; throw }   # r6: the input's own folders
        if ($id.links -gt 1) {
            foreach ($z in $zones) {
                $scan = [System.Collections.Generic.List[object]]::new()
                foreach ($c in @(Get-ChildItem -LiteralPath $z.root -Force -File -ErrorAction Stop)) {
                    foreach ($p in $z.leaf) { if ([regex]::IsMatch($c.Name, $p, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)) { $scan.Add($c); break } }
                }
                foreach ($d in $z.dirs) {
                    $dp = Join-Path $z.root $d
                    $lk = @($z.linked | Where-Object { $_.isDir -and -not $_.nested -and $_.name -ieq $d })
                    if ($lk.Count -gt 0) { $dp = $lk[0].physical }
                    if (Test-Path -LiteralPath $dp -PathType Container) { foreach ($c in @(Get-ChildItem -LiteralPath $dp -Force -File -Recurse -ErrorAction Stop)) { $scan.Add($c) } }
                }
                foreach ($c in $scan) {
                    if (((Get-FileIdentity $c.FullName).key -ceq $id.key) -and ((Get-PhysicalPath $c.FullName) -ine $full)) { $hardLinkOf = $c.FullName; $hardLinkZone = $z; break }
                }
                if ($hardLinkOf) { break }
            }
        }
    } catch {
        $m = $_.Exception.Message -replace '\s+', ' '
        if ($script:refusalInputUnopened) { return "'$Path' cannot be resolved to a physical path ($m); an input whose location is unknown is refused" }
        $script:refusalOutputUnresolved = $true
        return "'$Path' cannot be checked against this run's outputs: an output location could not be resolved ($m); the input itself opens, and outputs whose location is unknown are refused"
    }
    $shown = $(if ($full -ieq [IO.Path]::GetFullPath($Path)) { "'$full'" } else { "'$Path' (physical path '$full')" })
    if ($hardLinkOf) { return "$shown is a hard link to $hardLinkOf, a file this run writes under $($hardLinkZone.label)" }
    $parent = Remove-TrailingSeparator ([IO.Path]::GetDirectoryName($full))
    foreach ($z in $zones) {
        # each test by spelling OR by identity (r13, Dot A2''): the same file or directory reached by another spelling is the same output
        foreach ($l in $z.linked) {
            if (-not $l.isDir -and ($full -ieq $l.physical -or $id.key -ceq $l.id)) { return "$shown is a file this run writes into $($z.label) ($($l.name), a link to it)" }
            if ($l.isDir -and (($full + '\').StartsWith($l.physical.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase) -or $aboveIds -ccontains $l.id)) { return "$shown is inside $($l.name)\, a link to a directory this run writes into under $($z.label)" }
        }
        if ($parent -ieq $z.root -or ($aboveIds.Count -gt 0 -and $aboveIds[0] -ceq $z.rootId)) {
            $leaf = [IO.Path]::GetFileName($full)
            foreach ($p in $z.leaf) { if ([regex]::IsMatch($leaf, $p, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)) { return "$shown is a file this run writes into $($z.label) ($leaf)" } }
        }
        foreach ($d in $z.dirs) {
            if (($parent.TrimEnd('\') + '\').StartsWith($z.root.TrimEnd('\') + '\' + $d + '\', [StringComparison]::OrdinalIgnoreCase) -or ($z.ownedIds.ContainsKey($d) -and $aboveIds -ccontains $z.ownedIds[$d])) { return "$shown is inside $d\, a directory this run writes into under $($z.label)" }
        }
    }
    ''
}

function Get-OutputRefusalCode([string]$AliasCode) {
    # r6 (RPF-06): the typed reason of the refusal Get-RunDirOutputRefusal just returned: the alias code, or OUTPUT_ZONE_UNRESOLVED when it came from an output that could not be inspected
    $(if ($script:refusalOutputUnresolved) { 'OUTPUT_ZONE_UNRESOLVED' } else { $AliasCode })
}

function Get-OutputNameRefusal([string]$LegName) {
    # r11 (sol r10 blocker 2): '' when every file name the runner generates from $LegName can be opened, else the sentence. The names are Invoke-QuietProbe's quiet-<leg>-<phase>.out.txt and the
    # leg's leg-<leg>-b<nn>-a<n>.out.txt (the two generated ones; the rest are fixed names). The batch and attempt numbers are not known yet, so the check reserves room for the widest
    # it will print (b9999-a999999). A name over the volume's longest component (GetVolumeInformationW; 255 when it cannot be read), or a full path over 32000 characters, is refused.
    if ($null -eq $script:MaxNameComponent) {
        $script:MaxNameComponent = 255
        try { $n = [VenueLeaseBatchFinalPath]::MaxComponent([IO.Path]::GetPathRoot((Get-PhysicalPath $RunDir))); if ($n -gt 0) { $script:MaxNameComponent = $n } } catch { }
    }
    $phase = 'b9999-a999999'
    foreach ($name in @("quiet-$LegName-$phase.out.txt", "leg-$LegName-$phase.out.txt")) {
        if ($name.Length -gt $script:MaxNameComponent) { return "the file name '$name' this run would write is $($name.Length) characters, over the $($script:MaxNameComponent) the volume allows in one name (reserving room for batch and attempt numbers)" }
        if ($RunDir.TrimEnd('\').Length + 1 + $name.Length -gt 32000) { return "the path to '$name' under -RunDir is over 32000 characters" }
    }
    ''
}

function Get-InputUnresolvedCode([string]$Path, [switch]$SkipRead) {
    # r5 (opus r4b B1, the second trigger): Get-RunDirOutputRefusal refuses an input it cannot open, which is right before any claim, but once the claim is held a spec deleted after
    # its leg ran, or a plan briefly gone in a save-as-rename, is not a runner output. '' when the input itself opens (its refusal stands); INPUT_VANISHED when nothing is left at its
    # name and the folder it was in still resolves; INPUT_UNREADABLE for an input that is there but will not open (a dangling link, a share not answering).
    # r5b (adversary r5b A1): or that is no file any more: a folder at its name opens like one (BACKUP_SEMANTICS) and reads as nothing, so it is INPUT_UNREADABLE too.
    # r5b pass 2 (adversary A2): the guard's opens ask for no access (0), so a file whose data cannot be read (FILE_READ_DATA denied) passed them: it is opened for reading here.
    # -SkipRead: a staged build manifest's bytes are the content guard's (SHARE_UNREACHABLE, r13), so only its location and kind are checked here.
    try {
        $null = Get-PhysicalPath $Path; $null = Get-FileIdentity $Path
        if ([IO.Directory]::Exists($Path)) { return 'INPUT_UNREADABLE' }
        if (-not $SkipRead) { $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)); $fs.Dispose() }
        return ''
    } catch { }
    # r6 (adversary r6 A1): only "not found" is gone; an input whose lookup is DENIED is there and will not open (Test-NothingAtName)
    if (Test-NothingAtName $Path) { try { $null = Get-PhysicalPath ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($Path))); return 'INPUT_VANISHED' } catch { } }
    'INPUT_UNREADABLE'
}

function Test-NothingAtName([string]$Path) {
    # r6 (adversary r6 A1): $true only when the file system says nothing is at $Path (file or folder not found). Access denied, a sharing violation or any other error is an entry
    # that is there but will not answer, never "gone" (Get-Item and Test-Path said gone for a lookup that was denied). A link is the entry itself: its target is not followed.
    try { $null = [IO.File]::GetAttributes($Path); $false } catch [IO.FileNotFoundException] { $true } catch [IO.DirectoryNotFoundException] { $true } catch { $false }
}

function Get-InputOutputRefusal {
    # r11 (sol r10 blocker 3): the first validated input (the plan file, then each leg spec) that is now a file this run writes; $null when none is. Defined once the plan is built;
    # the very guard the preflight uses (Get-RunDirOutputRefusal), run again once the claim is held, because an alias can appear while the batch waits for a foreign claim.
    # r4 (sol r3 B1): once a claim or a lease is held this runs on Invoke-InputGuard's bounded worker; $script:guardProgress tells that caller which read was still running at its bound
    # r5: an input that cannot be opened any more is its own hit (kind unresolved, Get-InputUnresolvedCode), never "an input is a runner output", and a real alias outranks it.
    # r6 (sol r5b B1 = Dot A1; RPF-06): an output that could not be inspected is its own hit (kind output, OUTPUT_ZONE_UNRESOLVED), never an alias; a real alias outranks it, and it
    # outranks an unresolved input and a content hit (an output zone nobody inspected is never hidden behind them: the receipt guard asks file by file when it sees one)
    $unresolved = $null; $outputUnresolved = $null; $goneBuild = $null
    foreach ($g in $script:guardedInputs) {
        Set-GuardProgress $g "the location of the $($g.kind) input $($g.path)" 'location'
        # a staged build manifest that is gone has no location to compare; Get-InputContentRefusal types that (BUILD_NOT_STAGED). r5b (adversary r5b A1): a folder at its name is not gone.
        # r6 (adversary r6 A1 sibling): gone means not found; a manifest whose lookup is denied is still there (Test-Path said gone)
        if ($g.kind -ceq 'build') { Wait-GuardReadSeam 'existence' }
        if ($g.kind -ceq 'build' -and (Test-NothingAtName $g.path)) {
            if ($script:guardProgress) { $script:guardProgress.answeredFailure = "BUILD_NOT_STAGED $($g.path)" }   # r3 adversary pass 2 A1, r4: read by Invoke-InputGuard if a later read stalls or the pass ends with no room
            if (-not $goneBuild) { $goneBuild = $g }   # r5 (sol r4 B1): sticky, below
            continue
        }
        # the step above is this input's own share alone; the one below also walks -RunDir and -ClaimDir on this host, so guardReads tells a stalled share from a slow host
        if ($g.kind -ceq 'build') { Set-GuardProgress $g "the location of the $($g.kind) input $($g.path)" 'location' ':path' }
        Wait-GuardReadSeam 'identity'
        # r5b (adversary r5b A2): only a refusal reached with the input itself open is an alias. An input that did not open while the guard ran got no answer from it (a save-as-rename's
        # moment): the guard is asked again, at most three times, and an input that never stays open is unresolved, never a runner output.
        $code = ''
        for ($ask = 1; $ask -le 3; $ask++) {
            $why = Get-RunDirOutputRefusal $g.path
            if (-not $why -or -not $script:refusalInputUnopened) { break }
            $code = Get-InputUnresolvedCode $g.path
            if ($code) { break }
        }
        if ($why -and $script:refusalInputUnopened -and -not $code) { $code = 'INPUT_UNREADABLE' }
        if ($why -and $script:refusalOutputUnresolved) {
            # r12 (#704 merge): an output zone that will not resolve (-RunDir itself, a junction to it gone) under a guard budget is a location left unknown too (#705 r5 adversary
            # pass 2 A2), so -RunDir is not read again unbounded on the main thread (test_artifact_preflight_r5_adv_p2_a2_a_rundir_junction_removed_after_the_open_...)
            if (-not $outputUnresolved) { $outputUnresolved = [pscustomobject]@{ kind = 'output'; input = $g.kind; item = $g.item; code = 'OUTPUT_ZONE_UNRESOLVED'; path = $g.path; why = $why; locationUnknown = ($null -ne $script:guardBudget) } }
            if ($script:guardProgress) { $script:guardProgress.answeredFailure = "OUTPUT_ZONE_UNRESOLVED $($g.path)" }   # r3 adversary A2: read by Invoke-InputGuard if a later read stalls
            $why = ''   # no answer about this input: it is still checked as an input below
        }
        # r5b (adversary r5b A1): no output, but the input may be a folder now (it opens, and reads as nothing)
        if (-not $why) { $code = Get-InputUnresolvedCode $g.path -SkipRead:($g.kind -ceq 'build') }
        if (-not $code) { if ($why) { return [pscustomobject]@{ kind = $g.kind; item = $g.item; why = $why } }; continue }
        if (-not $unresolved) {
            if ($script:guardProgress) { $script:guardProgress.answeredFailure = "$code $($g.path)" }   # r3 adversary A2: read by Invoke-InputGuard if a later read stalls
            $label = $(if ($g.kind -ceq 'plan') { 'the plan file' } elseif ($g.kind -ceq 'build') { 'the staged build manifest' } else { 'the leg spec' })
            # r5 adversary pass 2 A2 (#705), kept through the #704 merge: under a guard budget, an input whose location could not be RESOLVED is a location left unknown, so the caller
            # neither reads it again unbounded (Test-OpenOutputAlias) nor probes batch.log (Stop-PlanRefused); the preflight's refusal of it is unchanged
            $unresolved = [pscustomobject]@{ kind = 'unresolved'; input = $g.kind; item = $g.item; code = $code; path = $g.path; locationUnknown = ($null -ne $script:guardBudget)
                why = "$label '$($g.path)' $(if ($code -ceq 'INPUT_VANISHED') { 'is gone (nothing at that name any more)' } else { 'can no longer be opened as a file' }) since it was accepted" }
        }
    }
    if ($script:guardProgress) { $script:guardProgress.locationsDone = $true }
    if ($outputUnresolved) { return $outputUnresolved }
    if ($unresolved) { return $unresolved }
    $content = Get-InputContentRefusal
    # r5 (sol r4 B1; hub ruling, fail closed): a manifest this pass found GONE is that pass's answer, even when a later read in the same pass finds it back (restored, STAGED, the same
    # digest): the poll refuses, naming what it saw. A build that went and came back mid-check is no build this pass vouched for; a flicker costs a re-run, a plan run on a build that
    # vanished mid-check costs a leg. Any content hit outranks it (a no-room one names it through answeredFailure, Invoke-InputGuard); the other answered failures are sticky above.
    if ($content -or -not $goneBuild) { return $content }
    [pscustomobject]@{ kind = 'content'; item = $goneBuild.item; code = 'BUILD_NOT_STAGED'
        why = "the staged build manifest $($goneBuild.path) was gone when this guard pass looked for it, so the pass does not vouch for it even though a later read in the same pass found it again; refused on this poll (fail closed), and no leg runs on it" }
}

function Wait-GuardReadSeam([string]$Read) {
    # r4: the -GuardReadDelay offline seam (refused with the real um-run.ps1); production passes none and this returns at once
    $d = $script:guardDelaySeam
    if ($null -ne $d -and $null -ne $script:guardBudget -and $d.guard -ceq $script:guardBudget.seam -and $d.read -ceq $Read) {
        if ($null -ne $d.left) { if ($d.left.n -le 0) { return }; $d.left.n-- }
        [Threading.Thread]::Sleep($d.ms)
    }
}

function Set-GuardProgress($Input_, [string]$At, [string]$Phase, [string]$Sub = '') {
    # the read the worker starts now: which one Invoke-InputGuard names if it gives up, and when it started, on the guard's own clock (Get-GuardTimingText)
    $p = $script:guardProgress; if (-not $p) { return }
    $p.item = $Input_.item; $p.at = $At
    [void]$p.steps.Add(@("${Phase}:$($Input_.kind)$(if ($Input_.item -gt 0) { $Input_.item })$Sub", $script:guardBudget.clock.Elapsed.TotalSeconds))
}

function Get-GuardTimingText($Prog, $Budget, [bool]$GaveUp) {
    # what each read of this guard took: the 'still reading' sentence names only where the worker had got to, and its seconds are the whole guard's, all reads before that one included
    $parts = [System.Collections.Generic.List[string]]::new(); $name = 'start'; $from = 0.0
    foreach ($s in $Prog.steps.ToArray()) { $parts.Add("$name=$([Math]::Round($s[1] - $from, 2))"); $name = $s[0]; $from = $s[1] }
    $parts.Add("$name=$([Math]::Round($Budget.clock.Elapsed.TotalSeconds - $from, 2))$(if ($GaveUp) { '+' })")
    $w = $script:claimWait
    # r3 (opus r2 B2): the wait ended at the grant; a gate or open guard must not count its own time as claim wait
    "guardReads(sec): $($parts -join ' ') $(if ($null -ne $w -and $w.denied -gt 0) { "claimWaitBefore=yes deniedPolls=$($w.denied) waitedSec=$([int]($(if ($w.endUtc) { $w.endUtc } else { [DateTime]::UtcNow }) - $w.startUtc).TotalSeconds)" } else { 'claimWaitBefore=no' })"
}

function Test-ClaimWaitRetryRoom([DateTime]$NowUtc, [int]$SleepSec, [DateTime]$DeadlineUtc) {
    # r3 (sol r2 B-01): may a no-claim pass that did not finish be run again? Only when the sleep and a WHOLE pass (its budget and Invoke-InputGuard's 0.5 s) end before the deadline. Refused,
    # not cut to what is left: no leg fits in that time (-LegBudgetSec is at least 60 s) so a retry can gain nothing, and a pass cut short would call a healthy slow share unanswered.
    $NowUtc.AddSeconds($SleepSec + $script:ClaimWaitGuardSec + 0.5) -lt $DeadlineUtc
}

function Invoke-ClaimRetryRequest {
    # r6 (sol r5 blocker): the claim request of a RETRY (a no-claim pass before it did not finish, and its typed refusal is saved) is bounded by the room left before -DeadlineUtc, so a
    # claim folder that stalls (on a share) cannot hold that refusal past the deadline, or for ever. Under $script:ClaimRetryRequestMinSec of room no request starts. Otherwise
    # Request-VenueClaim runs on a worker runspace (VenueChain.psm1 from $here, as Invoke-InputGuard's worker), given up on after the room less $script:ClaimRetryRequestReserveSec
    # (the refusal's own end): the worker is abandoned and counted in VenueAbandonedReads, as Invoke-VenueBoundedRead and Invoke-InputGuard do, so Complete-VenueProcess exits at once.
    # It is NOT asked to stop (BeginStop): a stop landing between the claim file's creation and the hand-off below would leave a claim nobody releases. The worker runs to its own
    # end instead, and the hand-off is decided once under a lock: if the caller gave up first, or the grant came at or after -DeadlineUtc, the worker RELEASES its own grant and
    # the caller never uses it. Should the process exit first, the claim's owner pid is dead and the next claimant breaks it as dead-pid.
    # r6 pass 2 (adversary r6 A1): the wait is also capped at $script:ClaimRetryRequestMaxSec (a far deadline's room overflowed WaitOne), and the hand-off is decided in the finally,
    # so a throw after the worker started neither hands a grant to nobody nor disposes a running worker (Dispose() would wait for it). A2: the late cutoff is the deadline, no parameter.
    # The first request of a run is master's inline call, untouched; so are Invoke-VenueChain.ps1's two callers. A worker that threw rethrows here (the caller's REQUEST_THREW).
    # .OUTPUTS Request-VenueClaim's object, or { granted = $false; state = REQUEST_NO_ROOM | REQUEST_NO_ANSWER | REQUEST_LATE_GRANT; why; broken = @(); claim = $null }
    param([Parameter(Mandatory)][DateTime]$DeadlineUtc, [Parameter(Mandatory)][hashtable]$RequestArgs)
    $room = ($DeadlineUtc - [DateTime]::UtcNow).TotalSeconds
    if ($room -lt $script:ClaimRetryRequestMinSec) {
        return [pscustomobject]@{ granted = $false; state = 'REQUEST_NO_ROOM'; broken = @(); claim = $null
            why = "no claim request was made: $([Math]::Round([Math]::Max(0.0, $room), 2)) s were left before -DeadlineUtc, under the $($script:ClaimRetryRequestMinSec) s a retry's request starts with" }
    }
    $timeoutSec = [Math]::Min([double]($room - $script:ClaimRetryRequestReserveSec), [double]$script:ClaimRetryRequestMaxSec)
    $boundWhat = $(if ($timeoutSec -lt $room - $script:ClaimRetryRequestReserveSec) { "the most a retry's request is waited for" } else { "the time left before -DeadlineUtc less $($script:ClaimRetryRequestReserveSec) s" })
    $state = [hashtable]::Synchronized(@{ lock = [object]::new(); decided = $false; abandoned = $false; late = $false; result = $null; error = $null; release = $null })
    $ps = $null; $started = $false; $ended = $false; $decided = $false
    try {
        $ps = [powershell]::Create()
        [void]$ps.AddScript($script:ClaimRetryRequestWorker.ToString())
        [void]$ps.AddArgument(@{ chainModule = (Join-Path $here 'VenueChain.psm1'); request = $RequestArgs; lateAfterUtc = $DeadlineUtc; state = $state })
        $async = $ps.BeginInvoke(); $started = $true
        $ended = $async.AsyncWaitHandle.WaitOne([TimeSpan]::FromSeconds($timeoutSec))
    } finally {
        if ($started) {
            [Threading.Monitor]::Enter($state.lock)
            try { if (-not $state.decided) { $state.abandoned = $true }; $decided = $state.decided } finally { [Threading.Monitor]::Exit($state.lock) }
            # a worker still running is a live thread the host would wait for at exit: counted, never joined or disposed (Dispose() would wait for it)
            if (-not $ended) { & (Get-Module VenueChain) { $script:VenueAbandonedReads++ } }
        }
        if ($null -ne $ps -and (-not $started -or $ended)) { $ps.Dispose() }
    }
    if (-not $decided) {
        return [pscustomobject]@{ granted = $false; state = 'REQUEST_NO_ANSWER'; broken = @(); claim = $null
            why = "the claim request did not answer in $([Math]::Round($timeoutSec, 2)) s, $boundWhat; it was given up on, and a claim it may still be granted is released by it, never used" }
    }
    if ($state.late) {
        return [pscustomobject]@{ granted = $false; state = 'REQUEST_LATE_GRANT'; broken = @(); claim = $null
            why = "the claim request was granted at or after -DeadlineUtc; that claim is released ($(if ($state.release) { $state.release } else { 'by the request''s worker' })), never used" }
    }
    if ($state.error) { throw $state.error }
    $state.result
}

function Close-BatchTicket([string]$Why) {
    # VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1: end this batch's place in the venue's line once the claim is granted (only when the file still carries its nonce). Best effort: a ticket left behind
    # is reaped as stale. r3 pass 1 (adversary A1): bounded like every other read of the claim folder (a stalled share must not hold the batch): one worker, given up on after 5 s, counted
    # as an abandoned read (Complete-VenueProcess exits at once). Only the grant path calls it: an input-guard refusal and the DEADLINE break end the process right after and leave the
    # ticket to be reaped as dead-pid, so no unbounded claim-folder I/O sits ahead of their bounded release and typed refusal.
    $t = $script:batchTicket
    if ($null -eq $t) { return }
    $res = try {
        $r = Invoke-BatchTicketCall '[string](Remove-VenueTicket $a.t)' @{ t = $t }
        if ($r.answered) { [string]@($r.value)[-1] } else { "NO_ANSWER ($($r.error))" }
    } catch { "ERROR $($_.Exception.Message -replace '\s+', ' ')" }
    # r7 A8 / pass 2 A1: a ticket is known gone only on REMOVED, ABSENT (or CHANGED: no longer ours). BUSY (a reader held the file), no answer or an error leave it standing in the line, ready: it is put on
    # $script:strandedTickets and its end is tried again at every later step (Invoke-StrandedTicketRetry: the top of the batch loop, each slice of a cooldown wait, each claim poll), so it is never discarded
    # with the batch's reference and never queues the next batch behind its own earlier ticket.
    $kept = $res -cnotin @('REMOVED', 'ABSENT', 'CHANGED')
    $script:batchTicket = $null
    if ($kept) { $script:strandedTickets.Add($t) }
    LogBest "TICKET_ENDED batch=$batchNo why=$Why result=$res$(if ($kept) { ' (not confirmed gone: tried again at every later step)' })"
}

$script:strandedTickets = [System.Collections.Generic.List[object]]::new()
function Invoke-StrandedTicketRetry([string]$Why) {
    # pass 2 A1: ends again each ticket whose end was not confirmed (Close-BatchTicket). Each call is the same bounded worker; started only with more than 6 s left before -DeadlineUtc (A5's rule). Best effort.
    if ($script:strandedTickets.Count -eq 0) { return }
    if (($deadline - [DateTime]::UtcNow).TotalSeconds -le 6.0) { return }
    foreach ($st in @($script:strandedTickets)) {
        $res = try {
            $r = Invoke-BatchTicketCall '[string](Remove-VenueTicket $a.t)' @{ t = $st }
            if ($r.answered) { [string]@($r.value)[-1] } else { "NO_ANSWER ($($r.error))" }
        } catch { "ERROR $($_.Exception.Message -replace '\s+', ' ')" }
        if ($res -cin @('REMOVED', 'ABSENT', 'CHANGED')) { [void]$script:strandedTickets.Remove($st); LogBest "TICKET_ENDED batch=$batchNo why=$Why result=$res (a ticket whose earlier end was not confirmed)" }
    }
}

function Invoke-BatchTicketCall([string]$Body, [hashtable]$Argument, [double]$Sec = 5) {
    # adversary r3 pass 2 (A1, A4): every ticket call outside Request-VenueClaim (create, heartbeat, remove) runs on ONE bounded worker (VenueChain's Invoke-VenueBoundedRead, 5 s, abandoned and
    # counted like every other claim-folder read), so a stalled claim folder cannot hold the batch or its deadline. $Body is the worker's script text; it sees VenueChain imported and
    # its argument as $a (this hashtable plus .m, the module path). Returns { answered; value; error }.
    # r8 rule 5 (adversary r7 pass 3 A3): the ONE deadline gate, immediately before EACH ticket call (every create, heartbeat, end, stranded retry and retake starts here): a call is started only with more than 6 s left
    # before -DeadlineUtc (it is bounded to 5 s), so a sequence of calls in one loop turn can never carry the batch past the deadline the turn was checked against. Not started: not answered, nothing was sent.
    if (($deadline - [DateTime]::UtcNow).TotalSeconds -le 6.0) { return [pscustomobject]@{ answered = $false; value = $null; error = 'NO_ROOM less than 6 s were left before -DeadlineUtc, so the ticket call was not started' } }
    & (Get-Module VenueChain) { param($b, $a, $s) Invoke-VenueBoundedRead -ScriptText ('param($a) Import-Module $a.m -Force -DisableNameChecking; ' + $b) -Argument $a -TimeoutSec $s } $Body ($Argument + @{ m = (Join-Path $here 'VenueChain.psm1') }) $Sec
}

function Invoke-ClaimRetryRelease([DateTime]$DeadlineUtc, [string]$Nonce) {
    # r6 pass 3 (adversary r6 pass 2 A1): a claim granted on a RETRY is let go (its guard refused, threw, or outlasted the claim) through VenueChain's own Invoke-VenueBoundedRead,
    # so a claim share that stops answering cannot hold the refusal that follows past the deadline. The bound is the room left less the reserve, at least 1 s (a healthy release
    # takes milliseconds, and is still tried when the room is gone) and at most $script:ClaimRetryRequestMaxSec. One not answered is abandoned and counted (Complete-VenueProcess
    # exits at once); the claim, still naming this process, is broken as dead-pid once it exits. A claim granted on a run's first request is let go inline, as master does.
    # r7 (adversary r6 pass 3 A1): no floor past the deadline. The wait is the reserve at most, and never past the room less $script:ClaimRetryRefusalTailSec (the refusal's own print
    # after it); with no such room the release is given up on at once, never started, and counted as abandoned like one not answered. It runs on its own worker (not
    # Invoke-VenueBoundedRead, whose -TimeoutSec starts at 1 s), with the fraction of a second kept.
    # r7 pass 2 (adversary r7 A1): a release given up on (or never started) turns the write suppression on before it returns: the claim share did not answer, -RunDir may sit on the
    # same share, and the refusal or log line that follows must not probe batch.log there unbounded (Stop-PlanRefused, L via Test-RunDirWrite). Said on stderr only from then on.
    # r8 (sol r7 blocker): a release that THREW (the claim share's read or delete raising through EndInvoke, or the worker not created) returned NO_ANSWER with it still off. Now every
    # exit turns it on in ONE place, the outer finally, unless the worker's answer was read back and is a release ($answered): no room, no answer in the wait, a throw, an answer
    # that released nothing (BUSY), and any exit added later.
    $suppress = {
        param([string]$Why)
        if (-not $script:RunOutputAliased) {
            $script:RunOutputAliased = $true; $script:batchLog = $null
            if (-not $script:suppressionHit) { $script:suppressionHit = [pscustomobject]@{ kind = 'content'; item = 0; code = 'SHARE_UNREACHABLE'; locationUnknown = $true; noAnswer = $false
                why = "the release of a claim granted on a retry $Why, so nothing more is written into -RunDir (it may be on that share)" } }
        }
    }
    $answered = $false; $why = 'ended before it answered'
    try {
        $sec = [Math]::Min([double](($DeadlineUtc - [DateTime]::UtcNow).TotalSeconds - $script:ClaimRetryRefusalTailSec), [double]$script:ClaimRetryRequestReserveSec)
        if ($sec -le 0) { & (Get-Module VenueChain) { $script:VenueAbandonedReads++ }; $why = 'had no time left before -DeadlineUtc'; return "NO_ROOM (no time was left before -DeadlineUtc to release it; the claim still names this process, so it is broken as dead-pid once the process exits)" }
        $ps = $null; $abandoned = $false
        try {
            $ps = [powershell]::Create()
            [void]$ps.AddScript($script:ClaimRetryReleaseWorker.ToString())
            [void]$ps.AddArgument(@{ chainModule = (Join-Path $here 'VenueChain.psm1'); venue = $Venue; nonce = $Nonce; claimDir = $ClaimDir })
            $async = $ps.BeginInvoke()
            if (-not $async.AsyncWaitHandle.WaitOne([TimeSpan]::FromSeconds($sec))) {
                # a worker still running is a live thread the host would wait for at exit: counted, asked to stop, never joined or disposed (Dispose() would wait for it)
                $abandoned = $true
                & (Get-Module VenueChain) { $script:VenueAbandonedReads++ }
                try { [void]$ps.BeginStop($null, $null) } catch { }
                $why = "did not answer in $([Math]::Round($sec, 2)) s"
                return "NO_ANSWER (no answer in $([Math]::Round($sec, 2)) s)"
            }
            # r8 pass 1 (adversary r8 A1): an answer that released nothing (BUSY: the claim is still there and its opens were refused) is no release either; only one that leaves
            # no claim of this nonce behind (Release-VenueClaim's RELEASED, NOT_OURS or ABSENT) keeps the suppression off
            $answer = [string]@($ps.EndInvoke($async))[-1]
            $answered = $answer -cin @('RELEASED', 'NOT_OURS', 'ABSENT')
            if (-not $answered) { $why = "answered '$answer', which released nothing" }
            $answer
        } catch { $thrown = $_.Exception.Message -replace '\s+', ' '; $why = "threw ($thrown)"; "NO_ANSWER ($thrown)" }
        finally { if ($null -ne $ps -and -not $abandoned) { $ps.Dispose() } }
    } finally { if (-not $answered) { . $suppress $why } }
}

function Get-ClaimWaitUnfinishedText([int]$Unfinished, [int]$NoAnswers) {
    # r3 (fable r2): what the refusal says of the passes that did not finish: 'no answer' only for reads really given up on
    $passes = "$Unfinished guard pass$(if ($Unfinished -ne 1) { 'es' }) in a row"
    if ($NoAnswers -eq $Unfinished) { return "(no answer on $NoAnswers read$(if ($NoAnswers -ne 1) { 's' }) in a row while no claim was held)" }
    if ($NoAnswers -eq 0) { return "($passes ran out of time while no claim was held; every read that started answered)" }
    "($passes did not finish while no claim was held: no answer on $NoAnswers read$(if ($NoAnswers -ne 1) { 's' }), and the others ran out of time)"
}

function Wait-RunDirReadSeam {
    # r5: the same seam's <guard>:rundir on THIS thread's reads of -RunDir once that guard ran: a -RunDir that stopped answering inside the guard stays stalled after the guard gave up
    # on it. Said on stderr, so a test sees every read that reached it; production passes no seam and this returns at once.
    $d = $script:guardDelaySeam
    if ($null -ne $d -and $d.read -ceq 'rundir' -and $d.guard -ceq $script:lastGuardSeam) { [Console]::Error.WriteLine('GUARD_READ_DELAY_SEAM rundir (a -RunDir read after the guard)'); [Threading.Thread]::Sleep($d.ms) }
}

# r4 (sol r3 B1): the guard's reads -- each input's existence and physical path / identity, each spec's bytes, each manifest and its artifacts -- run on ONE worker runspace that the
# caller gives up on at the guard's own deadline (New-GuardBudget), as Invoke-VenueBoundedRead does for one share read. Before r4 only the manifest and artifact reads were bounded, so
# a Test-Path or a spec read that blocked (a share that stopped answering) spent the claim's or the lease's time first, and the refusal came after the leg reserve was gone.
# The worker gets this file's own functions below by their definitions and the script values they read; it writes nothing.
# r7 (sol r6 B1): ONE rule for the least room a content read may START with -- the guard's own check before each spec and build read, its no-room typing, and the -ArtifactMinSec
# Get-VenueStagedBuildManifest holds the artifact hash to -- so a room the guard admits is never refused by the module for a rounding the guard did not make.
$script:GuardReadMinSec = 2
# LEASE-BATCH-CLAIM-WAIT-GUARD-READ-REFUSAL-1: passes in a row that did not finish, while no claim is held, that make the typed refusal (the claim loop). Each keeps its whole bound, so a
# share that never answers is refused about 2.5 minutes after its first such read at the default -ClaimPollSec (3 x 30 s reads and 2 x 30 s polls).
$script:ClaimWaitUnfinishedMax = 3
$script:ClaimWaitGuardSec = 30   # the budget of one no-claim pass (the claim loop's New-GuardBudget and Test-ClaimWaitRetryRoom)
# r6 (sol r5 blocker): a retry's claim request (Invoke-ClaimRetryRequest) starts only with at least this much room before -DeadlineUtc: the same 2 s as $script:GuardReadMinSec, the least
# room any bounded read in this file starts with (a healthy claim request takes milliseconds; under 2 s a worker's start and module import alone could spend it). It is then given
# up on at the room less the reserve: 1 s for the refusal's own end, as the claim guard keeps 1 s for its own (so the bound is never under 1 s).
$script:ClaimRetryRequestMinSec = 2
$script:ClaimRetryRequestReserveSec = 1
# r6 pass 2 (adversary r6 A1): and waited for at most this long, Invoke-VenueBoundedRead's own ceiling, however far the deadline is (WaitOne refuses past about 24.8 days)
$script:ClaimRetryRequestMaxSec = 600
# r7 (adversary r6 pass 3 A1): a claim granted on a retry keeps the deadline too. Its guard is cut to the room less Invoke-InputGuard's 0.5 s grace (its worker's wait is the budget plus
# that) and less the reserve, so the guard has given up 1 s before -DeadlineUtc and the release and the refusal fit in that second. Under $script:GuardReadMinSec of such a guard no
# content read could start (Invoke-InputGuard's no-room branch would refuse after a fixed 2 s window, past the room): it is not run, and the saved refusal prints at once.
$script:ClaimRetryGuardGraceSec = 0.5
# the least of that last second kept for the refusal's own print after the release (Invoke-ClaimRetryRelease waits the reserve at most, and never into this)
$script:ClaimRetryRefusalTailSec = 0.25
# r6: the retry's claim request on its worker (Invoke-ClaimRetryRequest; r7 moved the literal here, its one writer). The hand-off is decided once, under the lock: given up on first, or
# granted at or after the deadline, the worker releases its own grant.
$script:ClaimRetryRequestWorker = {
    param($A)
    $ErrorActionPreference = 'Stop'
    $S = $A.state; $r = $null; $err = $null
    try { Import-Module $A.chainModule -Force -DisableNameChecking; $rq = $A.request; $r = Request-VenueClaim @rq } catch { $err = $_.Exception.Message -replace '\s+', ' ' }
    $late = $false
    [Threading.Monitor]::Enter($S.lock)
    try { $S.decided = $true; $late = $S.abandoned -or ($null -ne $r -and $r.granted -and [DateTime]::UtcNow -ge $A.lateAfterUtc); $S.late = $late; $S.result = $r; $S.error = $err }
    finally { [Threading.Monitor]::Exit($S.lock) }
    if ($late -and $null -ne $r -and $r.granted) { try { $S.release = [string](Release-VenueClaim -Venue $A.request.Venue -Nonce $r.claim.nonce -ClaimDir $A.request.ClaimDir) } catch { $S.release = "THREW $($_.Exception.Message -replace '\s+', ' ')" } }
}
# r7: the release of a claim granted on a retry, on its worker (Invoke-ClaimRetryRelease, its one reader)
$script:ClaimRetryReleaseWorker = {
    param($A)
    $ErrorActionPreference = 'Stop'
    Import-Module $A.chainModule -Force -DisableNameChecking
    Release-VenueClaim -Venue $A.venue -Nonce $A.nonce -ClaimDir $A.claimDir
}
$script:GuardWorkerFunctions = @('Get-InputOutputRefusal', 'Get-InputContentRefusal', 'Wait-GuardReadSeam', 'Set-GuardProgress', 'Get-RunDirOutputRefusal', 'Get-OutputZones', 'Get-PhysicalPath', 'Get-FileIdentity', 'Remove-TrailingSeparator', 'Get-LegSpecRefusal',
    'Test-NothingAtName', 'Get-InputUnresolvedCode',   # r12 (#704 merge): Get-InputOutputRefusal now calls these two (r5b, r6)
    'Get-SpecReadBoundSec', 'Read-SpecBytesWithin', 'Get-BytesSha256')   # r19 (sol r18 B1, B2): the bounded spec read and its binding to the judged bytes
$script:GuardWorker = {
    param($A)
    $ErrorActionPreference = 'Stop'
    Import-Module $A.chainModule -Force -DisableNameChecking
    if ($A.runnerModule) { Import-Module $A.runnerModule -Force }
    if ($A.preflightModule) { Import-Module $A.preflightModule -DisableNameChecking }   # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the leg's refusals (Get-LegSpecRefusal, -LegPlan only)
    foreach ($k in $A.vars.Keys) { Set-Variable -Name $k -Value $A.vars[$k] -Scope Global }
    $hit = Get-InputOutputRefusal
    # the share reads this worker itself gave up on: the caller adds them to its own count, so Complete-VenueProcess still exits at once
    [pscustomobject]@{ hit = $hit; abandoned = (& (Get-Module VenueChain) { $script:VenueAbandonedReads }) }
}

function Invoke-InputGuard {
    # Get-InputOutputRefusal under the guard budget in force ($script:guardBudget; inline when none is). A worker that has not answered at the budget's end (plus 0.5 s, so the reads
    # inside, bounded by the same clock's deadline (r7: to the fraction of a second, no longer floored), answer first) is abandoned and the guard is a typed SHARE_UNREACHABLE refusal at once. When the reads it was still in were
    # LOCATIONS, where an input is stays unknown: locationUnknown turns the write suppression on (Test-OpenOutputAlias, Stop-InputIsOutput), as a location that cannot be resolved
    # is refused (Get-RunDirOutputRefusal). r4 (key3 H3): a read that THROWS in the worker is a typed LEG_PLAN_INVALID refusal too, never a throw past the claim guard with the claim held.
    $gb = $script:guardBudget
    if ($null -eq $gb) { return Get-InputOutputRefusal }
    $script:lastGuardSeam = $gb.seam
    $left = $gb.sec - $gb.clock.Elapsed.TotalSeconds
    # no room to read in (a short lease, no leg can start on it): the location checks still run, for the write suppression, inside 2 s (r4 adversary pass 2 A1: not 10, which ran
    # far past such a room); the content check then refuses with $gb.code before any content read. A location check still running then fails closed, typed $gb.code.
    $noRoom = $left -lt $script:GuardReadMinSec
    $bound = $(if ($noRoom) { 2 } else { $left + 0.5 })
    $prog = [hashtable]::Synchronized(@{ locationsDone = $false; item = 0; at = 'the start of the guard'; steps = [Collections.ArrayList]::Synchronized([Collections.ArrayList]::new()) })
    $vars = @{ guardedInputs = $script:guardedInputs; guardBudget = $gb; guardProgress = $prog; GuardReadMinSec = $script:GuardReadMinSec; guardDelaySeam = $script:guardDelaySeam; legPlanMode = $legPlanMode; AgentShare = $AgentShare
        stagedBuildProbe = $stagedBuildProbe; artifactProbe = $artifactProbe; RunDir = $RunDir; Venue = $Venue; ClaimDir = $ClaimDir; here = $here; ClaimDirPath = $script:ClaimDirPath
        buildCheck = $script:buildCheck; buildCheckLeaseId = $script:buildCheckLeaseId
        RunDirOutputLeafPatterns = $script:RunDirOutputLeafPatterns; RunDirOutputDirs = $script:RunDirOutputDirs; ClaimDirOutputLeafPatterns = $script:ClaimDirOutputLeafPatterns; ClaimDirOutputDirs = $script:ClaimDirOutputDirs
        SheetCopyDirPath = $script:SheetCopyDirPath; SheetCopyDirOutputLeafPatterns = $script:SheetCopyDirOutputLeafPatterns
        DefaultStripDirPath = $script:DefaultStripDirPath; DefaultStripDirOutputLeafPatterns = $script:DefaultStripDirOutputLeafPatterns }
    $ps = $null; $abandoned = $false
    try {
        $iss = [initialsessionstate]::CreateDefault()
        foreach ($n in $script:GuardWorkerFunctions) { $iss.Commands.Add([Management.Automation.Runspaces.SessionStateFunctionEntry]::new($n, (Get-Item -LiteralPath "function:$n").Definition)) }
        $ps = [powershell]::Create($iss)
        [void]$ps.AddScript($script:GuardWorker.ToString())
        [void]$ps.AddArgument(@{ chainModule = (Join-Path $here 'VenueChain.psm1'); runnerModule = $(if ($legPlanMode) { Join-Path $here 'DualVenueRunner.psm1' } else { '' }); preflightModule = $(if ($legPlanMode) { Join-Path $here 'VenueLegSpecPreflight.psm1' } else { '' }); vars = $vars })
        $async = $ps.BeginInvoke()
        if (-not $async.AsyncWaitHandle.WaitOne([TimeSpan]::FromSeconds($bound))) {
            $abandoned = $true
            & (Get-Module VenueChain) { $script:VenueAbandonedReads++ }
            try { [void]$ps.BeginStop($null, $null) } catch { }
            # r3 (adversary r3 A2): a pass that had already been answered with a failure is that failure, refused on this poll as ever, not a read to try again: noAnswer stays off
            # #705 r14 (adversary r14 A1): a worker given up on is still in a read of an input's share (a spec, a manifest or its artifacts, all on the shares the inputs live on), so where
            # that input is cannot be read again on this thread inside the room either, even when its location was verified first: every location is left unknown, and nothing more is
            # written into -RunDir (Get-WriteDestinationHit, behind each L and receipt write, would re-read every input's path unbounded)
            $unknown = $true
            return [pscustomobject]@{ kind = 'content'; item = [int]$prog.item; code = $(if ($noRoom -and $gb.code) { $gb.code } else { 'SHARE_UNREACHABLE' }); locationUnknown = $unknown; noAnswer = (-not $prog.answeredFailure); readAbandoned = $true
                why = "the guard's reads did not finish within $($gb.what) (still reading $($prog.at) after $([Math]::Round($gb.clock.Elapsed.TotalSeconds, 1)) s)$(if ($unknown) { '; an input whose location is unknown is refused, and nothing more is written into -RunDir' })$(if ($prog.answeredFailure) { "; an input had already answered with a failure: $($prog.answeredFailure)" }); no leg runs on it [$(Get-GuardTimingText $prog $gb $true)]" }
        }
        $out = @($ps.EndInvoke($async))
        $n = $(if ($out.Count -gt 0) { [int]$out[-1].abandoned } else { 0 })
        if ($n -gt 0) { & (Get-Module VenueChain) { param($k) $script:VenueAbandonedReads += $k } $n }
        if ($out.Count -gt 0) {
            $h = $out[-1].hit
            # r4 (sol, fable, opus r3): the same answer as the abandon branch above, for a worker that returned: a pass already answered with a failure that then ended on no room or a read given up on
            # is that failure, refused on this poll, not a read to try again. Every exit that sets noAnswer returns through here or that branch.
            if ($h -and $h.noAnswer -and $prog.answeredFailure) { $h.noAnswer = $false; $h.why = "$($h.why); an input had already answered with a failure: $($prog.answeredFailure)" }
            # r3 (sol, fable, opus r2): the '+' is for a read really given up on (readAbandoned), never for noAnswer, which also covers a pass whose reads answered and left no room for the next
            if ($h -and $h.kind -ceq 'content' -and $h.code -ceq 'SHARE_UNREACHABLE') { $h.why = "$($h.why) [$(Get-GuardTimingText $prog $gb ([bool]$h.readAbandoned))]" }
            return $h
        }
        $null
    } catch {
        $unknown = -not $prog.locationsDone
        [pscustomobject]@{ kind = 'content'; item = [int]$prog.item; code = 'LEG_PLAN_INVALID'; locationUnknown = $unknown
            why = "the guard could not re-validate $($prog.at) within $($gb.what): $($_.Exception.Message -replace '\s+', ' ')$(if ($unknown) { '; an input whose location is unknown is refused, and nothing more is written into -RunDir' })" }
    } finally { if ($null -ne $ps -and -not $abandoned) { $ps.Dispose() } }
}

function Assert-TempOutsideRunDir([string]$RunDirPath, [string]$TempPath, [string]$Shown) {
    # TEMP set inside -RunDir would put the close redirect back in it: a pure comparison of two spellings (no file system call), thrown as the redirect's failure
    $runDirPrefix = Remove-TrailingSeparator $RunDirPath; if (-not $runDirPrefix.EndsWith('\')) { $runDirPrefix += '\' }
    $tp = Remove-TrailingSeparator ([IO.Path]::GetFullPath($TempPath)); if (-not $tp.EndsWith('\')) { $tp += '\' }
    if ($tp.StartsWith($runDirPrefix, [StringComparison]::OrdinalIgnoreCase)) { throw "TEMP ($Shown) is inside -RunDir (physical $TempPath)" }
}

function Get-TempReadSeamPlan {
    # r6: the -GuardReadDelay seam's '<guard>:rundir' on the TEMP reads after that guard, as a -RunDir that stopped answering holds the reads that reach it: TEMP's final path when
    # TEMP is inside -RunDir (a junction into it), the identity reads when a folder from TEMP up IS -RunDir (a second name: \\localhost\C$\<RunDir>). Offline only, and decided ONCE at
    # the preflight (adversary r6 A4: its own reads never run after the guard); $null, and no read at all, without that seam (production).
    $d = $script:guardDelaySeam
    if ($null -eq $d -or $d.read -cne 'rundir' -or $null -eq $script:runDirKnown) { return $null }
    $resolveMs = 0; $identityMs = 0
    $up = Remove-TrailingSeparator ([IO.Path]::GetFullPath([IO.Path]::GetTempPath()))
    $p = $null; try { $p = Get-PhysicalPath $up } catch { }
    if ($p) { try { Assert-TempOutsideRunDir $script:runDirKnown.physical $p $up } catch { $resolveMs = $d.ms } }
    while ($up -and -not $identityMs) {
        try { if ((Test-Path -LiteralPath $up -PathType Container) -and (Get-FileIdentity $up).key -ceq $script:runDirKnown.idKey) { $identityMs = $d.ms } } catch { }
        $up = [IO.Path]::GetDirectoryName($up)
    }
    ,@($resolveMs, $identityMs)
}

function Test-AliasHit($Hit) {
    # r5: a guard hit that means an accepted input IS a runner output (the hits that suppress every write into -RunDir); a content, unresolved or (r6) output hit is not one
    [bool]($Hit -and $Hit.kind -cne 'content' -and $Hit.kind -cne 'unresolved' -and $Hit.kind -cne 'output')
}

function Test-SuppressingHit($Hit) {
    # r6 (RPF-06): the hits that turn the write suppression on at the open and the claim guard: an alias, and an output that could not be inspected (nothing there vouches for a write,
    # the pre-r6 rule kept). The receipt guard asks file by file instead (Get-WriteDestinationHit, r9: the typed hit itself), so a receipt no real alias threatens is still written.
    # r7 (key3 opus r6 = sol r6 B1; RPF-08): and an accepted input that no longer resolves (INPUT_VANISHED / INPUT_UNREADABLE): nothing was compared with it, so nothing vouches for a write
    [bool]((Test-AliasHit $Hit) -or ($Hit -and ($Hit.kind -ceq 'output' -or $Hit.kind -ceq 'unresolved')))
}

function Get-WriteDestinationHit([string]$Path, [switch]$Directory) {
    # r7 (key3 opus r6, sol r6 B1/B2, Dot 16:48Z): THE question every writer into -RunDir (and the claim dir's ledger) asks right before it writes: $null when a write to $Path cannot land in
    # an accepted input, else the hit (Get-HitRefusal names it). Nothing at the name: the write makes a new file, which is no accepted input. Something there (a link too, dangling or not):
    # its physical path and file identity are compared with every accepted input, as it was accepted ($g.accepted: an input renamed away and re-linked is still that file) and as its own
    # path resolves now; a name that will not resolve is refused, since where the write lands is unknown. -Directory: a folder the write creates files in (an input under it is the hit).
    # r6 pass 3 (adversary r6 pass 2 A1) compared an unresolved input by its accepted identity only and let a one-name destination through. r7 (sol r6 B2; RPF-09): a one-name destination
    # proves nothing about the INPUT side (a junction above the input retargeted at -RunDir reaches the destination with one name), so an input that is there and will not resolve refuses.
    if (Test-NothingAtName $Path) {
        # r7 pass 3 (adversary r7 pass 2 A2): a new file is no accepted input, unless an input that is there will not resolve: a link on its side may name this very file once written
        foreach ($g in $script:guardedInputs) {
            if (Test-NothingAtName $g.path) { continue }
            try { $null = Get-PhysicalPath $g.path; $null = Get-FileIdentity $g.path } catch {
                return [pscustomobject]@{ kind = 'unresolved'; input = $g.kind; item = $g.item; code = 'INPUT_UNREADABLE'; path = $g.path
                    why = "the accepted input '$($g.path)' is there but cannot be resolved ($($_.Exception.Message -replace '\s+', ' ')): a link on its side may name '$Path' once it is written" }
            }
        }
        return $null
    }
    try { $phys = (Get-PhysicalPath $Path).TrimEnd('\'); $di = Get-FileIdentity $Path }
    catch { return [pscustomobject]@{ kind = 'output'; input = ''; item = 0; code = 'OUTPUT_ZONE_UNRESOLVED'; path = $Path; why = "'$Path' cannot be resolved ($($_.Exception.Message -replace '\s+', ' ')), so where a write to it lands is unknown" } }
    $inputKeys = @{}   # r7 pass 2: file identity -> input, for the files already under a -Directory destination
    # r9 (adversary r9 A1, the RPF-10 class): an input that will not resolve is kept, not returned at once, so a LATER input the destination demonstrably is (its accepted identity, or
    # its path now) still names the hit: an alias outranks an unresolved input, and an unresolved input outranks an output that will not resolve, as Get-InputOutputRefusal ranks them
    $unresolvedHit = $null
    foreach ($g in $script:guardedInputs) {
        $at = { param($p, $k) $p -and ($phys -ieq $p -or $di.key -ceq $k -or ($Directory -and ($p + '\').StartsWith($phys + '\', [StringComparison]::OrdinalIgnoreCase))) }
        if ($g.accepted -and (& $at $g.accepted.phys $g.accepted.key)) { return [pscustomobject]@{ kind = $g.kind; item = $g.item; why = "'$($g.path)' (as it was accepted) is reached by a write to '$Path', a file this run writes" } }
        if ($g.accepted) { $inputKeys[$g.accepted.key] = $g }
        if (Test-NothingAtName $g.path) { continue }
        try { $gp = Get-PhysicalPath $g.path; $gk = (Get-FileIdentity $g.path).key } catch {
            $label = $(if ($g.kind -ceq 'plan') { 'the plan file' } elseif ($g.kind -ceq 'build') { 'the staged build manifest' } else { 'the leg spec' })
            if (-not $unresolvedHit) { $unresolvedHit = [pscustomobject]@{ kind = 'unresolved'; input = $g.kind; item = $g.item; code = 'INPUT_UNREADABLE'; path = $g.path
                why = "$label '$($g.path)' is there but cannot be resolved ($($_.Exception.Message -replace '\s+', ' ')): a link on its side may reach '$Path', so nothing is written there" } }
            continue
        }
        if (& $at $gp $gk) { return [pscustomobject]@{ kind = $g.kind; item = $g.item; why = "'$($g.path)' is reached by a write to '$Path', a file this run writes" } }
        $inputKeys[$gk] = $g
    }
    if ($Directory) {
        # r7 pass 2 (adversary r7 A2): a folder's writer (Wait-VenueQuiet in quiet\, the job files) opens names inside it, and a file already there under such a name (a hard link or a
        # link to an input) is written through: every file under it is compared by identity with every input. One that will not identify: where a write lands is unknown.
        try {
            foreach ($c in @(Get-ChildItem -LiteralPath $Path -Force -Recurse -File -ErrorAction Stop)) {
                $ci = Get-FileIdentity $c.FullName
                if ($inputKeys.ContainsKey($ci.key)) { $g = $inputKeys[$ci.key]; return [pscustomobject]@{ kind = $g.kind; item = $g.item; why = "'$($g.path)' is '$($c.FullName)' (another name for it) inside '$Path', a folder this run writes into" } }
            }
        } catch {
            if ($unresolvedHit) { return $unresolvedHit }
            return [pscustomobject]@{ kind = 'output'; input = ''; item = 0; code = 'OUTPUT_ZONE_UNRESOLVED'; path = $Path; why = "a file inside '$Path' cannot be resolved ($($_.Exception.Message -replace '\s+', ' ')), so where a write into it lands is unknown" }
        }
    }
    $unresolvedHit
}

function Enable-WriteSuppression($Hit) {
    # r14 (Dot 2e6eb21d; adversary r13 pass 3 A1, A2), moved here in r7 so the open guard and the write guard turn it on alike: nothing more is written into -RunDir. The log and the
    # receipt go to stderr, the claim keeper (which rewrites the claim file in place) is stopped, and while a batch is in flight the close job goes to a fresh folder under TEMP.
    if ($script:RunOutputAliased) { return }
    $script:suppressionHit = $Hit
    # Suppression first, so nothing below can leave it off: no batch.log at all until a redirect exists (r5: the result line is then on stdout only, and no log failure).
    $script:RunOutputAliased = $true; $script:batchLog = $null
    # adversary r14 A3: the claim keeper rewrites the claim file in place, and that file may be the input too: it is stopped now, not after the close. The claim can then lapse
    # at its TTL while the lease is closed; it is still released (by nonce, a delete that changes no linked input's bytes) in the finally.
    $inBatch = $script:keeperLive
    if ($inBatch) { $script:keeperStoppedEarly = $true; $script:keeperStoppedInTime = Stop-VenueKeeper -Keeper $claimKeeper; $script:keeperLive = $false }
    # adversary r14 A1, A2: the redirect is a NEW folder with an unguessable name, created without -Force (an existing one, prepared with links, is never reused), and its files are
    # created new (Submit-AgentJob). A redirect that cannot be made is no throw: the close job then cannot be written, its submit is typed JOB_WRITE_FAILED, and the finally goes on.
    # r16 (sol r15 B2): no job folder at all until the redirect is made, and the redirect's path is built inside the try: TEMP on a drive that does not exist threw from Join-Path
    # before it, so BATCH_ERROR replaced the open's typed stop and the close job was still written into <RunDir>\batch-jobs. The failure is the outputRedirect field instead.
    $script:jobDir = $null
    if (-not $inBatch) { return }   # r7: between batches no job is submitted any more (the next claim guard ends the run)
    $tempDir = [IO.Path]::GetTempPath(); $redirect = $null
    try {
        $redirect = [IO.Path]::Combine($tempDir, "venue-lease-batch-close-$token-$([guid]::NewGuid().ToString('N'))")
        # TEMP set inside -RunDir would put the redirect back in it: refused, by spelling and (adversary r14 pass 2 A2: a junction to -RunDir) by the physical path of both.
        # r5 (sol r4 B1, key3 H-B): a guard that gave up on a location read (locationUnknown) may have given up on -RunDir itself, so -RunDir is never read here unbounded: its
        # physical path and identity are read NOW on a pool thread given 2 s (adversary r5 A1: a junction re-pointed since the preflight is compared where it points now). r7 (sol
        # r6 B2): one that does not answer in that is a location left unknown, and the redirect fails closed (the close job then cannot be written: JOB_WRITE_FAILED); where the
        # preflight found -RunDir ($script:runDirKnown) only adds a spelling refusal below, never stands in for where it is now.
        $unknownLoc = [bool]$Hit.locationUnknown
        # r16 (fable r15 H1): and by identity, as Get-RunDirOutputRefusal compares (volume serial + file index): a loopback UNC TEMP (\\localhost\C$\<RunDir>) has no
        # prefix in common with -RunDir by spelling or by final path, so every existing folder from TEMP up is compared with -RunDir itself
        $tempFull = Remove-TrailingSeparator ([IO.Path]::GetFullPath($tempDir))
        $ancestors = [Collections.Generic.List[string]]::new(); $up = $tempFull
        while ($up) { $ancestors.Add($up); $up = [IO.Path]::GetDirectoryName($up) }
        if ($unknownLoc) {
            # r6 (sol r5 B1 = key3 r5 B1): nor is TEMP read here unbounded, for TEMP can reach that -RunDir too. It is first kept out of -RunDir by SPELLING alone (as given, and
            # where the preflight found it): a TEMP nested in a -RunDir that stopped answering fails closed at once, before any file system call on it. Its final path and the
            # identity of every folder from it up are then read on a pool thread (StartWalk) raced against the 2 s re-read of -RunDir and given up on at the same 2 s, so a
            # TEMP that does not answer in that (a junction into the stalled -RunDir, a second name for it whose identity read stalls) fails the redirect closed too.
            foreach ($root in @($RunDir, $(if ($script:runDirKnown) { $script:runDirKnown.physical })) | Where-Object { $_ }) { Assert-TempOutsideRunDir $root $tempFull $tempDir }
            $tempSeam = @(0, 0)
            if ($null -ne $script:tempSeamPlan -and $script:guardDelaySeam.guard -ceq $script:lastGuardSeam -and ($script:tempSeamPlan[0] -or $script:tempSeamPlan[1])) {
                $tempSeam = $script:tempSeamPlan
                [Console]::Error.WriteLine("TEMP_READ_DELAY_SEAM resolve=$($tempSeam[0]) identity=$($tempSeam[1]) (TEMP reaches the stalled -RunDir)")
            }
            $walkClock = [Diagnostics.Stopwatch]::StartNew()
            $walk = [VenueLeaseBatchFinalPath]::StartWalk($tempFull, $ancestors.ToArray(), $tempSeam[0], $tempSeam[1])
            $d = $script:guardDelaySeam
            $seamMs = $(if ($null -ne $d -and $d.read -ceq 'rundir' -and $d.guard -ceq $script:lastGuardSeam) { $d.ms } else { 0 })
            $ph = $null; $ik = $null
            # r7 (sol r6 B2 = adversary r6 A1): a re-read that does not answer (or fails) leaves where -RunDir IS NOW unknown. Never the preflight's location in its place: a
            # junction re-pointed at TEMP since then had the redirect made inside the current -RunDir while the run said it wrote nothing more there. The redirect fails closed.
            if (-not [VenueLeaseBatchFinalPath]::LocateWithin([IO.Path]::GetFullPath($RunDir), $seamMs, 2000, [ref]$ph, [ref]$ik)) {
                throw "-RunDir ($RunDir) did not answer within 2 s once the guard gave up on a location: where it is now is unknown, so TEMP is not known to be outside it"
            }
            $runLoc = [pscustomobject]@{ physical = $ph; idKey = $ik }
            Assert-TempOutsideRunDir $runLoc.physical $tempFull $tempDir
            $walked = $null; $walkError = $null
            if (-not [VenueLeaseBatchFinalPath]::Finish($walk, [int](2000 - $walkClock.ElapsedMilliseconds), [ref]$walked, [ref]$walkError)) {
                throw "TEMP ($tempDir) $(if ($walkError) { "could not be read ($walkError)" } else { 'did not answer within 2 s' }) once the guard gave up on a location: it is not known to be outside -RunDir"
            }
            Assert-TempOutsideRunDir $runLoc.physical $walked[0] $tempDir
            for ($i = 0; $i -lt $ancestors.Count; $i++) { if ($walked[$i + 1] -and $walked[$i + 1] -ceq $runLoc.idKey) { throw "TEMP ($tempDir) is inside -RunDir ($($ancestors[$i]) is -RunDir by file identity)" } }
        } else {
            Assert-TempOutsideRunDir $RunDir $tempFull $tempDir
            Wait-RunDirReadSeam; Assert-TempOutsideRunDir (Get-PhysicalPath $RunDir) (Get-PhysicalPath $tempDir) $tempDir
            Wait-RunDirReadSeam; $runDirId = (Get-FileIdentity $RunDir).key
            foreach ($up in $ancestors) {
                if ((Test-Path -LiteralPath $up -PathType Container) -and (Get-FileIdentity $up).key -ceq $runDirId) { throw "TEMP ($tempDir) is inside -RunDir ($up is -RunDir by file identity)" }
            }
        }
        $null = New-Item -ItemType Directory -Path $redirect -ErrorAction Stop
        $script:jobDir = $redirect; $script:batchLog = Join-Path $redirect 'batch.log'
        $script:outputRedirect = [ordered]@{ state = 'MADE'; path = $redirect; temp = $tempDir; error = $null }
    }
    catch {
        $why = $_.Exception.Message -replace '\s+', ' '
        $script:outputRedirect = [ordered]@{ state = 'FAILED'; path = $redirect; temp = $tempDir; error = $why }
        [Console]::Error.WriteLine("BATCH_OUTPUT_REDIRECT_FAILED temp=$tempDir redirect=$redirect ($why): the close job cannot be written (nothing is written into -RunDir instead); the result line is on stdout only")
    }
}

function Test-RunDirWrite([string]$Path, [switch]$Directory) {
    # r7: $true when the writer may write $Path now. Asked right before EVERY write into -RunDir (and the claim dir's ledger): L, Stop-PlanRefused, Write-RunSummary, the receipts,
    # leg-plan.json, the probe's and the leg's output, the job folder, the ledger (tools/repo_hygiene/test_venue_lease_batch.py lists the writers and fails on a new unguarded one).
    # A hit turns the suppression on (Enable-WriteSuppression), is kept as the run's typed stop ($script:receiptGuardHit, an alias outranking any other hit), and is said on stderr.
    if ($script:RunOutputAliased) { return $false }
    $hit = Get-WriteDestinationHit $Path -Directory:$Directory
    if (-not $hit) { return $true }
    Register-WriteRefusal $Path $hit
    $false
}

function Register-WriteRefusal([string]$Path, $hit) {
    # r7 pass 3 (adversary r7 pass 2 A3): a refusal acts on the hit the guard found, never on a second lookup (which a swapped file could answer differently)
    if (-not $script:receiptGuardHit -or ((Test-AliasHit $hit) -and -not (Test-AliasHit $script:receiptGuardHit))) { $script:receiptGuardHit = $hit }
    $hr = Get-HitRefusal $hit
    [Console]::Error.WriteLine("BATCH_WRITE_REFUSED file=$Path reason=$($hr[0])$(if ($hr[1] -gt 0) { " item=$($hr[1])" }) $($hr[2]) (nothing more is written into -RunDir)")
    Enable-WriteSuppression $hit
}

function Stop-BatchOnSuppression([System.Collections.IDictionary]$B) {
    # r7: a write refused inside a batch ends it in the typed stop of the hit that refused it; no probe or leg runs after it
    $hr = Get-HitRefusal $script:suppressionHit
    $B.endReason = $hr[0]; $B.endDetail = "a write into -RunDir was refused: $($hr[2])"
    Set-Stop $hr[0] 2
}

function Get-HitRefusal($Hit) {
    # r5: the typed reason, plan item and sentence of a guard hit, in ONE place (the claim guard, the open, the receipt guard and the summary name a hit alike)
    if ($Hit.kind -ceq 'content' -or $Hit.kind -ceq 'unresolved' -or $Hit.kind -ceq 'output') { return $Hit.code, $Hit.item, $Hit.why }
    if ($Hit.kind -ceq 'plan') { return 'LEG_PLAN_IS_RUN_OUTPUT', 0, "the plan file $($Hit.why)" }
    if ($Hit.kind -ceq 'build') { return 'BUILD_MANIFEST_IS_RUN_OUTPUT', $Hit.item, "the staged build manifest $($Hit.why)" }
    return 'LEG_SPEC_IS_RUN_OUTPUT', $Hit.item, "the leg spec $($Hit.why)"
}

function Test-OpenOutputAlias {
    # r14 (Dot 2e6eb21d; adversary r13 pass 3 A1, A2): the guard run once the open returns, WHATEVER it returned (a failed open, one with no lease batch, one still held in the gate, one
    # held to the deadline), before anything more is written. A location hit means a runner output IS an accepted input, so it turns the write suppression on by itself: the log and
    # the receipt go to stderr, the close job file to a fresh folder under TEMP, the ledger row is said, not appended. Which typed stop the run then takes is decided apart from it.
    # adversary r14 pass 2 A1: a location hit is sticky. The gate-wait guard can find it and a later call find the link gone, but the keeper is stopped and the writes are
    # suppressed by then, so the run must still end in the refusal: no probe or leg ever runs once an alias was found.
    if ($script:openAliasHit) { return $script:openAliasHit }
    # r7: a write the write guard (Test-RunDirWrite) refused before the open returned turned the suppression on already: that hit is the open's, so no probe or leg runs
    if ($script:RunOutputAliased -and $script:suppressionHit) { $script:openAliasHit = $script:suppressionHit; return $script:openAliasHit }
    $hit = Invoke-InputGuard
    # r4: a guard that could not verify where an input is (locationUnknown) is treated as a location hit for the suppression: fail closed, never a write into an unverified input
    if (((Test-SuppressingHit $hit) -or ($hit -and $hit.locationUnknown)) -and -not $script:RunOutputAliased) {
        $script:openAliasHit = $hit
        Enable-WriteSuppression $hit   # r7: the one place that turns the suppression on (the claim keeper stopped, the close job redirected under TEMP)
        [Console]::Error.WriteLine("BATCH_OUTPUT_ALIASED kind=$($hit.kind) item=$($hit.item) $($hit.why) (found once the open returned: nothing more is written into -RunDir; the log and the receipt go to stderr; claim keeper stopped inTime=$($script:keeperStoppedInTime))")
    }
    $hit
}

function New-GuardBudget([double]$Sec, [string]$What, [string]$Code, [bool]$ContentOff, [string]$Seam, [bool]$ArtifactsOff = $false) {
    # r3 (Dot 780783c4): the time the guard's content reads may take, counted on ONE monotonic clock started here (a Stopwatch, never the wall clock, which can step). $Code types a
    # share too small to start a read in. $ContentOff: this call checks locations only, because the content is checked again, on its own budget, before anything can run on it.
    # r4: ONE absolute deadline for every read of the guard (Invoke-InputGuard bounds them all by it). $Seam names the guard for -GuardReadDelay (claim | gate | open).
    # r5 (key3 r4 B1, Dot 6457724432): $ArtifactsOff: the specs and the manifests are re-read but no cached artifact is hashed -- a batch that holds no claim reads nothing more than
    # master's wait did from the venue's share; the artifacts are hashed again once the claim is held.
    # VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1: sshEndSec, on this clock: where the open guard's ssh check must have ended (set by the open guard, read by it only)
    [pscustomobject]@{ clock = [Diagnostics.Stopwatch]::StartNew(); sec = $Sec; what = $What; code = $Code; contentOff = $ContentOff; seam = $Seam; artifactsOff = $ArtifactsOff; sshEndSec = 90.0 }
}

function Get-InputContentRefusal {
    # r12 pass 2 (adversary r12 A2'): the CONTENT the preflight validated (each leg spec the leg would run, each staged build manifest's digest and fields) can change in the same wait as
    # a location can, and the leg job would then throw or refuse after the lease opened. The same reads and the same typed reasons as the preflight, run again with the location re-check.
    # $null when nothing changed. r13 (Dot A1''): a manifest whose bytes cannot be read now (write-locked, the share not answering) is a hit too, SHARE_UNREACHABLE as in the preflight:
    # its digest cannot be re-validated, and no lease is opened on a build nobody re-validated.
    # r19 (sol r18 B1 = pass20-A1): the scalar forms (-LegSpec, -LegSet) used to return here, so a spec changed during the claim wait reached a lease unread. Every form now re-reads
    # each spec and compares its bytes with the ones the export-budget preflight judged (specSha256); the scalar forms read nothing else here (their one build is read by the leg job)
    # r3 adversary A2: the open still held in the agent's gate is guarded for locations only; its content is checked once the result is in hand, inside the lease's room
    if ($null -ne $script:guardBudget -and $script:guardBudget.contentOff) { return $null }
    foreach ($g in $script:guardedInputs) {
        if (-not $legPlanMode -and $g.kind -cne 'spec') { continue }
        # r4 adversary A1 (pass 1), A2 (pass 2): under 2 s left of the budget no content read STARTS, checked before EACH spec and build read (a spec read comes before the builds,
        # and an earlier read can use up the room): the typed refusal is at once, never after a read that spends the leg reserve
        if (($g.kind -ceq 'spec' -or $g.kind -ceq 'build') -and $null -ne $script:guardBudget -and ($script:guardBudget.sec - $script:guardBudget.clock.Elapsed.TotalSeconds) -lt $script:GuardReadMinSec) {
            # r20 (hosted CI on 41f4ffd9, test_r3_a_leg_still_running_at_lease_end_is_killed_as_a_whole_tree_and_uncounted): on master the scalar forms (-LegSpec, -LegSet) read no spec
            # here, so a lease whose room after the open held the leg and no re-read still ran the leg. That stays so: the scalar form SKIPS a spec re-read it has no room for (it
            # is not refused), and the bytes the leg runs are still bound to the judged ones by the leg's own -ExpectSpecSha256 (DVE_LEG_SPEC_CHANGED). The plan form keeps r4's refusal.
            # adversary pass 24 A1 (on 9b8c4753): ONLY at the open guard (seam 'open'), where the lease is already held and the leg's own check comes before anything is generated.
            # The claim and gate guards run BEFORE a lease opens: a spec they had no room to re-read is refused there as in the plan form, so no lease opens on unjudged bytes.
            if (-not $legPlanMode -and [string]$script:guardBudget.seam -ceq 'open') { continue }
            return [pscustomobject]@{ kind = 'content'; item = $g.item; code = $script:guardBudget.code; noAnswer = $true; noRoom = $true; readAbandoned = $false; why = "no time is left in $($script:guardBudget.what) to re-read the $($g.kind) input $($g.path); no leg runs on it" }
        }
        Set-GuardProgress $g "the $($g.kind) input $($g.path)" 'content'
        if ($g.kind -ceq 'spec') {
            Wait-GuardReadSeam 'spec'
            # r19 (sol r18 B1, B2): the spec's bytes, read within what is left of the guard's budget, must be the bytes the export-budget preflight judged. A change is the typed
            # SPEC_CHANGED_AFTER_PREFLIGHT before the lease opens (the claim guard) and before any leg runs (the open guard); a read with no answer in the budget is SHARE_UNREACHABLE
            # (no answer: a claim-wait pass is read again next poll), as a manifest read is.
            $specBound = $(if ($null -ne $script:guardBudget) { $script:guardBudget.sec - $script:guardBudget.clock.Elapsed.TotalSeconds } else { Get-SpecReadBoundSec })
            $noAnswerHit = [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SHARE_UNREACHABLE'; noAnswer = $true; readAbandoned = $true; locationUnknown = $true; why = "the leg spec $($g.path) did not answer within $([Math]::Round([Math]::Max(0.0, $specBound), 2)) s of the guard's budget, so its bytes cannot be compared with the ones the export budget judged; no leg runs on it" }
            if ($legPlanMode) {
                # r20 (hosted CI on 41f4ffd9, test_r12_a2b_a_leg_spec_the_leg_would_throw_on_after_the_wait_is_refused_before_the_lease): master's typed refusals come FIRST, so a spec
                # changed in the wait into one the leg would throw on is LEG_SPEC_INVALID (or BAD_BACKEND) as on master; only a spec that is still runnable but is not the judged bytes
                # is SPEC_CHANGED_AFTER_PREFLIGHT. Both come from ONE bounded read (Get-LegSpecRefusal answers '' with the sha256 of the bytes it judged), so no second read can differ.
                $sr = @(Get-LegSpecRefusal $g.path $g.backend $specBound)
                if ([string]$sr[0] -ceq 'SPEC_READ_TIMEOUT') { return $noAnswerHit }
                if ($sr[0]) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = [string]$sr[0]; why = [string]$sr[1] } }
                if ($g.specSha256 -and [string]$sr[2] -cne [string]$g.specSha256) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SPEC_CHANGED_AFTER_PREFLIGHT'; why = "the leg spec $($g.path) changed after the export budget preflight judged it (sha256 $($sr[2]), judged $($g.specSha256)); no lease is spent on bytes the budget did not judge" } }
            } elseif ($g.specSha256) {
                $specRead = Read-SpecBytesWithin $g.path $specBound
                if ($specRead.state -ceq 'TIMEOUT') { return $noAnswerHit }
                if ($specRead.state -cne 'OK') { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SPEC_READ_FAILED'; why = "the leg spec $($g.path) could not be read again after the preflight ($($specRead.error -replace '\s+', ' ')), so its bytes cannot be compared with the ones the export budget judged; no leg runs on it" } }
                $nowSha = Get-BytesSha256 $specRead.bytes
                if ($nowSha -cne [string]$g.specSha256) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SPEC_CHANGED_AFTER_PREFLIGHT'; why = "the leg spec $($g.path) changed after the export budget preflight judged it (sha256 $nowSha, judged $($g.specSha256)); no lease is spent on bytes the budget did not judge" } }
            }
        } elseif ($g.kind -ceq 'build') {
            # adversary r1 A2, r2 A1: this guard runs between the claim grant and the keeper's start, so it must end inside $ClaimTtlSec less $ClaimRenewSec of the grant or the claim is let go
            # and asked for again, for ever. r3 (Dot 780783c4): once the lease is open it must end with room left for a leg, or the lease is spent on the re-hash and charged with no leg.
            # Each build's read is bounded by what is left of the budget in force (r5: all of it, no longer an equal split) (script:guardBudget, from New-GuardBudget's own monotonic clock, set by the grant loop or after the open; a
            # pre-claim call has none, 300 s), and the manifest read AND the artifact hash both come out of that share. r4 (hub ruling 2026-10-27T17:18:14Z; key3 and fable r3 B1): one
            # deadline through both phases -- the read takes what it actually takes and the hash gets the real remainder of the share (Get-VenueStagedBuildManifest with no explicit artifact bound),
            # never a fixed split that left the hash 1 s while the read had used 0.1 s of its 30. A share under 2 s cannot hold both and is a typed refusal ($script:guardBudget.code), as
            # is a read or a hash that does not finish in the share -- never a release-and-retry loop, and never a leg the lease cannot hold.
            $short = $g.commit.Substring(0, 12)
            # r5 (adversary r5 A3): the read gets ALL that is left of the budget, never an equal split of it: N healthy fast builds in a room under 2N s were refused before a byte was
            # read (and a lease that opened charged with no leg). Each read still ends inside the budget (its bound is what is left), and a slow one leaves the next build "no time"
            # r7 (sol r6 B1): the remainder goes over as the sub-second quantity it is, never floored: a 2.8 s room floored to 2 here and again to 1 after a 100 ms manifest read
            # left the hash under its 2 s minimum, and a healthy build was refused with no hash. Get-VenueStagedBuildManifest rounds nothing either.
            # r7 adversary A1: under a budget the share is all that is left of it, up to the preflight's own bounds for the same two reads (30 s for its manifest read plus 300 s
            # for its hash): a hash the preflight accepted (310 s of a 519 s room) is never refused for a 300 s cap under the room
            $share = 300
            # r10 (sol r9 B1): 330.0, never 330 -- an integer first operand selects [Math]::Min's Int32 overload and rounds the double room (2.3 s -> 2, under the hash's 2 s minimum)
            # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r12 (adversary A1 on 7754d16e, sibling :1239): the share's END goes over too, so nothing between this sample and the call's own clock
            # start moves the read's end past the budget's. r22 (sol r21 blocker = adversary pass-23 A1 on a8e76648): it goes over as the budget's OWN Stopwatch and the share's end
            # on it (-CallBudgetClock/-CallBudgetEndSec), never as a UTC instant: r12's instant was read back against a second UtcNow in the module, so a forward wall-clock step between
            # the two reads (NTP, a VM resume) read as the share spent and a healthy build ended SHARE_UNREACHABLE (noAnswer false: no retry) with most of the guard left. No wall-clock read
            # sits between the two monotonic clocks now.
            $shareClock0 = $null; $shareEndSec = 0.0
            if ($null -ne $script:guardBudget) { $shareAtSec = $script:guardBudget.clock.Elapsed.TotalSeconds; $share = [Math]::Min(330.0, $script:guardBudget.sec - $shareAtSec); $shareClock0 = $script:guardBudget.clock; $shareEndSec = $shareAtSec + [Math]::Max(0.0, $share) }
            if ($share -lt $script:GuardReadMinSec) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = $script:guardBudget.code; noAnswer = $true; noRoom = $true; readAbandoned = $false; why = "no time is left in $($script:guardBudget.what) to read and hash the staged build for $short; no leg runs on it" } }
            # r5 (key3 r4 B1): no artifact hash while no claim is held (a budget with artifactsOff); the manifest itself is still re-read and compared
            $verifyArtifacts = -not ($null -ne $script:guardBudget -and $script:guardBudget.artifactsOff)
            # r12 (#704 merge): nor at a receipt write (Test-ReceiptWriteSuppressed): the legs already ran, and the artifacts were hashed under the claim and after the open
            if ($script:receiptGuardActive) { $verifyArtifacts = $false }
            $abandonedBefore = & (Get-Module VenueChain) { $script:VenueAbandonedReads }; $shareClock = [Diagnostics.Stopwatch]::StartNew()
            # VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1: on the ssh route a VENUE_BUSY answer is asked again inside this share: every 60 s in the claim guard (no lease is open), every 10 s in the
            # open guard, whose ssh work all ends within 90 s of the open's result (the agent releases an idle lease after 300 s). A repeat starts only when the wait and a whole call still fit.
            $sshCheck = $verifyArtifacts -and $null -ne $buildCheck -and [string]$buildCheck.route -ceq 'ssh'
            $atOpen = $null -ne $script:guardBudget -and [string]$script:guardBudget.seam -ceq 'open'
            if ($sshCheck -and $atOpen) { $shareEndSec = [Math]::Min([double]$script:guardBudget.sshEndSec, $shareEndSec) }
            $st = $null
            while ($true) {
                $answer = Get-VenueStagedBuildManifest -AgentShare $AgentShare -SourceCommit $g.commit -TimeoutSec $share -VerifyArtifacts:$verifyArtifacts -ArtifactMinSec $script:GuardReadMinSec -ProbeScript $stagedBuildProbe -ArtifactProbeScript $artifactProbe -CallBudgetClock $shareClock0 -CallBudgetEndSec $shareEndSec -BuildCheck $buildCheck -AllowLeaseId ([string]$buildCheckLeaseId)
                # a repeat that found no room for its call (the wait woke late) says nothing new: the venue's last answer, busy, stands
                if ($null -ne $st -and [string]$answer.kind -ceq 'no-room') { break }
                $st = $answer
                if (-not $sshCheck -or $st.state -cne 'VENUE_BUSY' -or $null -eq $shareClock0) { break }
                $againSec = [double]$(if ($atOpen) { $buildCheck.openBusyRetrySec } else { $buildCheck.busyRetrySec })
                if (($shareEndSec - $shareClock0.Elapsed.TotalSeconds) -lt ($againSec + [double]$buildCheck.minSec)) { break }
                Start-Sleep -Milliseconds ([int]($againSec * 1000.0))
            }
            if ($st.state -ceq 'VENUE_BUSY') { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'VENUE_BUSY'; why = "the venue was still busy when the staged build for $short had to be hashed on it ($($st.error)); a build nobody re-validated opens no lease and runs no leg" } }
            if ($st.state -ceq 'BUILD_CHECK_NO_ANSWER') {
                # a failed check: nothing may read the inputs again with no bound, so where they are is left unknown (stderr only, nothing more into -RunDir). A call never made for want of
                # room gave up on nothing, and is the no-room refusal.
                $noCall = [string]$st.kind -ceq 'no-room'
                return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'BUILD_CHECK_NO_ANSWER'; locationUnknown = (-not $noCall); noRoom = $noCall; readAbandoned = $false
                    why = "the staged build for $short could not be checked on the venue: $($st.error); it is not re-validated, and the share is never read instead, so no leg runs on it$(if (-not $noCall) { '; an input whose location is unknown is refused, and nothing more is written into -RunDir' })" }
            }
            $within = $(if ($null -ne $script:guardBudget) { "a $([Math]::Round($share, 2)) s share of $($script:guardBudget.what)" } else { "a ${share} s bound" })
            # #705 r14 (adversary r14 A1 sibling): a bounded manifest read or hash given up on under a guard budget is a read still held on the manifest's share, so its location is
            # left unknown as Invoke-InputGuard leaves it for a worker given up on (a "no time left" refusal gave up on no read, and keeps the location it verified)
            $gaveUp = ($null -ne $script:guardBudget) -and ((& (Get-Module VenueChain) { $script:VenueAbandonedReads }) -gt $abandonedBefore)
            # r5 adversary A1 (sol r4 B2 sibling): a manifest read that answered and left the hash no room (VenueChain: artifactsUnhashed, under 2 s left of THIS read's share, no read given up on)
            # is a no-room hit like the two above (noRoom: its refusal reads no input again). The share's own remainder, measured from before the call, never the budget's (pass 2 A1: the
            # share is capped at 330 s, so a 1000 s budget still had 671 s when the share ran out). An artifact read that ERRORED with room left stays an answered failure.
            $noRoomHash = (-not $gaveUp) -and [bool]$st.artifactsUnhashed -and ($share - $shareClock.Elapsed.TotalSeconds) -lt $script:GuardReadMinSec
            if ($st.state -ceq 'UNREACHABLE') { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SHARE_UNREACHABLE'; locationUnknown = $gaveUp; noAnswer = $gaveUp; noRoom = $noRoomHash; readAbandoned = $gaveUp; why = "the staged build manifest for $short could not be read after the claim wait (or the open) within $within at $($st.path): $($st.error -replace '\s+', ' '); its digest cannot be re-validated, so no leg runs on it$(if ($gaveUp) { '; an input whose location is unknown is refused, and nothing more is written into -RunDir' })" } }
            if ($st.state -cne 'STAGED' -and $st.state -cne 'NOT_STAGED') { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SHARE_UNREACHABLE'; why = "the staged build manifest for $short read as '$($st.state)' after the claim wait; only STAGED with the validated digest opens a lease" } }
            if ($st.state -ceq 'NOT_STAGED') { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'BUILD_NOT_STAGED'; why = "no staged build manifest for $short at $($st.path) any more; the runner stages and builds nothing" } }
            if ($st.state -ceq 'STAGED' -and $st.sha256 -cne $g.sha256) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'BUILD_MANIFEST_MISMATCH'; why = "the staged build manifest for $short changed while the batch waited: sha256 $($st.sha256), not $($g.sha256)" } }
            if ($st.state -ceq 'STAGED' -and $st.contentProblem) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'BUILD_MANIFEST_MISMATCH'; why = "the staged build manifest for $short at $($st.path) is no longer one the leg job accepts: $($st.contentProblem)" } }
            if ($st.state -ceq 'STAGED' -and $st.artifactProblem) { $ap = $st.artifactProblem -split ' ', 2; return [pscustomobject]@{ kind = 'content'; item = $g.item; code = $ap[0]; why = "the staged build for $short after the claim wait: $($ap[1])" } }
        }
    }
    $null
}

function Stop-InputIsOutput($Hit) {
    # the typed refusal of Get-InputOutputRefusal's hit: the same reason words and exit 2 as the preflight's
    # r4: a guard that could not verify an input's location writes nothing more into -RunDir (Stop-PlanRefused's batch.log line included)
    if ($Hit.locationUnknown) { $script:RunOutputAliased = $true }
    $hr = Get-HitRefusal $Hit
    # r5 (sol r4 B2): nor after a guard that ran out of room on the inputs' share (noRoom, Get-InputContentRefusal; an answered failure Invoke-InputGuard names on it too). Showing
    # batch.log is no input would read every input again on this thread with no bound (Test-RunDirWrite), and a share that stopped answering there would hold the typed refusal
    # for ever. Its locations were verified in that pass, but nothing bounds a second look: the refusal goes to stderr only, as the unknown-location one does, and says so.
    if ($Hit.noRoom -and -not $Hit.locationUnknown) {
        $script:RunOutputAliased = $true
        $hr = @($hr[0], $hr[1], "$($hr[2]); the guard ran out of room on the inputs' share, so batch.log is not written (showing it is no input would read every input again with no bound): this refusal is on stderr only")
    }
    # r12 (#704 merge): a content hit (in the scalar form only Invoke-InputGuard's own bound or throw makes one) stays LEG_PLAN_REFUSED, as on #705 before the merge
    if ($legPlanMode -or $Hit.kind -ceq 'content') { Stop-PlanRefused $hr[0] $hr[1] $hr[2] } else { Stop-Usage "$($hr[0]) $($hr[2])" }
}

function Resolve-LegSpecPath([string]$Ref, [string]$BesideDir) {
    # a leg spec as given, then beside the plan file (-LegPlan only), then legs\<name>; $null when none is a file
    foreach ($c in @($Ref, $(if ($BesideDir -and -not [IO.Path]::IsPathRooted($Ref)) { Join-Path $BesideDir $Ref }), (Join-Path $here "legs\$Ref"))) {
        # a candidate the file system cannot probe (a NUL in the name, sol r3 second pass A2) is not a file
        try { if ($c -and (Test-Path -LiteralPath $c -PathType Leaf)) { return (Resolve-Path -LiteralPath $c).Path } } catch { }
    }
    $null
}

function Get-LegSpecId([string]$Path) {
    # r19 (sol r18 B2 sibling sweep): a bounded read (no answer before -DeadlineUtc names the leg by its file, as an unreadable spec always did; the spec's content was judged already)
    $legId = try { $specRead = Read-SpecBytesWithin $Path (Get-SpecReadBoundSec); if ($specRead.state -cne 'OK') { '' } else { [string](([IO.StreamReader]::new([IO.MemoryStream]::new([byte[]]$specRead.bytes), $true).ReadToEnd() | ConvertFrom-Json).legId) } } catch { '' }
    # \z, not $: '$' also matches before a final LF, which would ride into the leg name and then into file names (sol r3 A3)
    if ($legId -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,80}\z') { $legId = [IO.Path]::GetFileNameWithoutExtension($Path) }
    $legId
}

function Get-SpecReadBoundSec {
    # r19 (sol r18 B2 = pass20-A2): the longest a spec read may take now: what is left before -DeadlineUtc less the refusal's reserve, under the preflight child's own cap (120 s). A guard
    # worker (no -DeadlineUtc in its scope) has the cap: the worker is itself given up on at its guard budget, and its callers pass that budget's remainder instead.
    $dl = Get-Variable -Name deadline -ValueOnly -ErrorAction Ignore
    $cap = 120.0
    if ($dl -isnot [datetime]) { return $cap }
    # adversary pass 22 A1 (on d8ad4c8d): no floor. A 1 s floor let a read that started with 0.25 s left end 0.75 s past the deadline; a room under the reserve is a bound of 0, and
    # Read-SpecBytesWithin starts no read on it (TIMEOUT at once), so every caller's typed refusal lands before -DeadlineUtc
    # r20 (hosted CI on 41f4ffd9, test_artifact_preflight_r10_no_dual_venue_math_min_or_max_rounds_a_double_through_an_integer_first_operand): the first operand is a double in its own text
    [Math]::Min([double]$cap, ($dl - [DateTime]::UtcNow).TotalSeconds - 2.0)
}

function Get-SpecDigestKey([string]$Path) {
    # DV-PLANNED-SPEC-HASH-BIND-R9-R2-RESIDUE-1 (adversary pass 2 A3): the key SpecBudgetSha256 / SpecShapeSha256 are read and written under. The maps are ORDINAL (r3 A2: A.json and a.json
    # are two files in a case-sensitive directory), so the key must be the file's own canonical name: the path the file system opens (GetFinalPathNameByHandle: the on-disk case, links
    # resolved), read on a pool thread and given up on after 1 s. One file named by two spellings (a case twin, a junction) is then ONE key, so the second read overwrites the first's digest
    # and the first entry is refused (SPEC_CHANGED_AFTER_PREFLIGHT) before any claim; two distinct files of a case-sensitive directory stay two. A path that cannot be resolved (missing,
    # no answer in time) falls back to its full path, still ordinal.
    # DV-PLANNED-SPEC-HASH-BIND-R10-DIGEST-KEY-RESIDUE-1 (key r10 B1, fable + opus): that choice was made PER CALL, so a spelling off the on-disk name (a case twin, 8.3, subst, a mapped drive) whose
    # first call got no answer in 1 s stored a digest under the spelled path and was looked up under the final one: an entry with no digest, which '' -cne '' did not refuse, and a leg
    # launched with no -ExpectSpecSha256. The key is now resolved ONCE per spelled path for the run (the memo, by the full path), so every call for one spelling gets the same key whichever way the
    # first one went; and an entry with no judged digest is refused before any claim in every form (Get-UnjudgedSpecRefusal), whatever the key did.
    $digestFull = try { [IO.Path]::GetFullPath($Path) } catch { return $Path }
    if ($script:SpecDigestKeyMemo.ContainsKey($digestFull)) { return [string]$script:SpecDigestKeyMemo[$digestFull] }
    if (-not ('VenueLeaseBatchFinalPath' -as [type])) { try { $null = Get-PhysicalPath $PSScriptRoot } catch { } }
    if (-not ('VenueLeaseBatchFinalPath' -as [type])) { return $digestFull }
    # R10 pass 1 A2 (on 5a73d8e8): the wait is bounded by what is left before -DeadlineUtc too (the read bound's own room, less its 2 s reserve), under the 1 s: a lookup that started with 250 ms left held
    # the typed refusal 750 ms past the deadline. R10 pass 2 A3 (on 0cffc10b): no room is NO lookup (a zero wait still handed the pool a task that opened the file after the caller gave up), and the
    # read right after it is then the typed SPEC_READ_TIMEOUT before the deadline. R10 pass 2 A4: the deadline is read as the script's own variable, never through the variable-lookup cmdlet (a caller's
    # $PSDefaultParameterValues default for its Scope parameter made that call answer nothing, and the room fell back to the 120 s cap).
    $room = $(if ($script:deadline -is [datetime]) { ($script:deadline - [DateTime]::UtcNow).TotalSeconds - 2.0 } else { 120.0 })
    $waitMs = [int][Math]::Floor([Math]::Max(0.0, [Math]::Min(1.0, $room)) * 1000.0)
    $located = $false; $ph = $null; $ik = $null
    if ($waitMs -gt 0) {
        $script:SpecDigestKeyCalls++
        $keyDelayMs = $(if ($script:SpecDigestKeyDelayMs.ContainsKey([int]$script:SpecDigestKeyCalls)) { [int]$script:SpecDigestKeyDelayMs[[int]$script:SpecDigestKeyCalls] } else { 0 })   # offline seam (-SpecDigestKeyDelay); 0 in production
        $located = try { [VenueLeaseBatchFinalPath]::LocateWithin($digestFull, $keyDelayMs, $waitMs, [ref]$ph, [ref]$ik) } catch { $false }
    }
    # R10 pass 2 A1 (on 0cffc10b): the key is the file's IDENTITY (volume serial + file index, the second answer LocateWithin gives), not its final path: two hard links of one file have two final paths and one
    # identity, so the second read overwrites the first's digest and the first entry is refused before any claim, as a case twin or a junction spelling is; two distinct files stay two. (An identity
    # cannot collide with the spelled-path fallback: it has no path separator.)
    $key = $(if ($located -and $ik) { [string]$ik } else { $digestFull })
    # R10 pass 1 A1 (on 5a73d8e8): a spelling that fell back keeps its fallback for the run, but is recorded: it was not folded with its twin spellings (a twin that resolved has the identity as its key), so
    # Get-UnresolvedSpecKeyRefusal ends the run before any claim instead of leaving the swap of one twin's bytes to the content guard after the claim
    if (-not ($located -and $ik)) { $script:SpecDigestKeyFallback[$digestFull] = $true }
    $script:SpecDigestKeyMemo[$digestFull] = $key
    $key
}

function Get-UnresolvedSpecKeyRefusal([string]$Spec) {
    # DV-PLANNED-SPEC-HASH-BIND-R10-DIGEST-KEY-RESIDUE-1 (adversary pass 1 A1): $null unless this spec's key is the spelled-path fallback (the file system gave no final path in time, or none), in which case a
    # readable spec cannot be told from a twin spelling of another entry, and the run is refused before any claim: a rerun, not a claim taken and given back by the content guard
    $full = try { [IO.Path]::GetFullPath($Spec) } catch { return $null }
    if (-not $script:SpecDigestKeyFallback.ContainsKey($full)) { return $null }
    "SPEC_KEY_UNRESOLVED '$Spec' cannot be run: the file system gave no final path for this leg spec in time, so it cannot be told apart from another spelling of the same file; no claim or lease is taken on it (run it again)"
}

function Get-UnjudgedSpecRefusal([string]$Spec, [string]$JudgedSha, [string]$BoundSha) {
    # DV-PLANNED-SPEC-HASH-BIND-R10-DIGEST-KEY-RESIDUE-1 (key r10 B1): $null when the entry has a judged digest AND its path is bound to one. An empty one (nothing stored it, or it was stored under another key)
    # is never "equal to another empty one": a leg is never launched without -ExpectSpecSha256, and the typed refusal comes before any claim or lease.
    if ($JudgedSha -and $BoundSha) { return $null }
    "SPEC_NOT_JUDGED '$Spec' cannot be run: no export budget read judged this leg spec's bytes (entry sha256 '$JudgedSha', path-bound sha256 '$BoundSha'), so no leg could be bound to them with -ExpectSpecSha256; no claim or lease is taken on bytes nothing judged"
}

function Read-SpecBytesWithin([string]$Path, [double]$BoundSec, [int]$DelayMs = 0) {
    # r19 (sol r18 B2): a leg spec's bytes read on a pool thread and given up on after $BoundSec, so a share that stopped answering cannot hold the caller past -DeadlineUtc (a
    # synchronous ReadAllBytes could, before any remaining-room check ran). state OK (bytes), FAILED (error: the read threw) or TIMEOUT (no answer in the bound, or no bound left).
    # $DelayMs is the offline -ExportBudgetSpecReadDelaySec seam (0 in production).
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the reader is VenueLegSpecPreflight.psm1's (Read-VenueLegSpecBytesWithin, the one Invoke-VenueChain.ps1 reads its plan through). This body
    # calls its process-wide native type directly, because the claim-guard worker receives this function's body by name ($script:GuardWorkerFunctions) and imports no module on the
    # scalar routes; the module compiled the type at import, in this process.
    if (-not ('VenueLegSpecNative' -as [type])) { Import-Module (Join-Path @(Get-Module VenueChain)[0].ModuleBase 'VenueLegSpecPreflight.psm1') -DisableNameChecking -Global }   # a body lifted alone (a worker, an offline probe): the module beside VenueChain.psm1
    # (r7, adversary c329548b A10 sibling: a NaN bound is no room at all, 0 ms and TIMEOUT, never an [int] cast that throws; inline, because this body travels alone to the worker)
    if ([double]::IsNaN($BoundSec)) { $BoundSec = 0.0 }
    $ms = [int][Math]::Floor([Math]::Max(0.0, [Math]::Min(3600.0, $BoundSec)) * 1000.0)
    $b = $null; $e = $null
    $full = try { [IO.Path]::GetFullPath($Path) } catch { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = ($_.Exception.Message -replace '\s+', ' ') } }
    # (r1 adversary A8 sibling: the run's -DeadlineUtc, when this scope has one, is the absolute end: no read starts at or after it and no answer is taken after it; a guard worker,
    # which has no deadline in scope, keeps its budget's relative bound)
    $notAfterTicks = $(if ($script:deadline -is [datetime]) { [long]$script:deadline.ToUniversalTime().Ticks } else { [long]0 })
    $rc = [VenueLegSpecNative]::ReadWithin($full, $DelayMs, $ms, $notAfterTicks, [ref]$b, [ref]$e)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT')[$rc]; bytes = $b; error = $e }
}

function Get-BytesSha256([byte[]]$Bytes) {
    # r19 (sol r18 B1): the RAW bytes' sha256 (no line-ending normalisation): the binding is to the exact bytes judged, and Invoke-VenueLeg -ExpectSpecSha256 hashes its read the same way
    # (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: VenueLegSpecPreflight.psm1 Get-VenueLegSpecSha256 is the same hash; this body stays self-contained for the claim-guard worker)
    $h = [Security.Cryptography.SHA256]::Create()
    try { ([BitConverter]::ToString($h.ComputeHash($Bytes)) -replace '-', '').ToLowerInvariant() } finally { $h.Dispose() }
}

function Get-LegSpecRefusal([string]$Path, [string]$Backend, [double]$BoundSec = -1) {
    # sol r3 A4: the refusal Invoke-VenueLeg would throw (DVE_LEG_SPEC_INVALID) AFTER the lease is open, found before it. '' when the leg can take this backend.
    # Same reads as Invoke-VenueLeg: the file's bytes as UTF-8, ConvertFrom-Json, the schema, then the backend against the spec's own list.
    # sol r3 second pass A1: then the spec fields Invoke-VenueLeg casts or validates BEFORE its terminal try (playSeconds, visualCapture and its opt-out reason,
    # scaleFactor and acceptedEffectiveScale, displayMode), by calling the functions it calls. r5 (key3 F2): and the card and legId it binds to New-DvReceipt's
    # Mandatory [string] parameters. NOT mirrored: the leg's pre-submit REFUSALS (LEG_SPEC_NOT_COMMITTED, clipId admission; OPEN
    # LEASE-BATCH-PLAN-PREFLIGHT-ADMISSION-PARITY-1) and the generatorArgs casts, which sit inside the leg's try and end as a typed receipt. The playSeconds window (the lowest
    # floor any clip admits, PLAY_WINDOW_TOO_SHORT, and the generator's 3600 s ceiling) IS judged by the shared predicate (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 r2, r1 pass 3 A9).
    # CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r6 (adversary r5 A1): the leg's root, control-container and look.pairedSeekFrames refusals, by the SAME
    # module predicate the leg calls (Get-DvLegSpecShapeRefusal), and -NoEnumerate as the leg reads it (a one-element array root is an array).
    # r19 (sol r18 B2 sibling :1340): the read is bounded (Read-SpecBytesWithin), by what is left before -DeadlineUtc or by the caller's guard budget; no answer in it is the typed
    # SPEC_READ_TIMEOUT, never a read that holds the batch past its deadline. A read that threw stays what it was (not a JSON object).
    # r20: the read's result is $specRead, never $rd (rd is the rmdir alias the owner-footage route census refuses as a delete primitive, test_dual_venue_owner_footage_gate.py)
    $specRead = Read-SpecBytesWithin $Path $(if ($BoundSec -ge 0) { $BoundSec } else { Get-SpecReadBoundSec })
    if ($specRead.state -ceq 'TIMEOUT') { return 'SPEC_READ_TIMEOUT', "'$Path' cannot be run: the leg spec could not be read within the time left before -DeadlineUtc (or the guard's budget); no claim or lease is taken on it" }
    if ($specRead.state -cne 'OK') { return 'LEG_SPEC_INVALID', "'$Path' is not a JSON object" }   # a read that threw stays what it was (not a JSON object)
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the judging moved to VenueLegSpecPreflight.psm1 (Get-VenueLegSpecRefusal), the ONE predicate Invoke-VenueChain.ps1 and this script's scalar
    # route (Get-ScalarLegShapeRefusal) call too: not one JSON object; R2-NARROW-1 r2 (adversary-7c5bfe86.json A7) a legType the strict reader cannot type ('unknown': the shape check
    # and the export budget read these bytes last-wins, the host-load classification takes the strict reader's answer); CPU-DUALISO r6 the shape predicate (-NoEnumerate, as the leg reads
    # it); the schema; the backend; sol r3 second pass A1 / r5 key3 F2 the fields the leg casts before its terminal try. Same codes and the same wording as before.
    if (-not (Get-Command Get-VenueLegSpecRefusal -ErrorAction Ignore)) { Import-Module (Join-Path @(Get-Module VenueChain)[0].ModuleBase 'VenueLegSpecPreflight.psm1') -DisableNameChecking -Global }   # a body lifted alone
    $rf = Get-VenueLegSpecRefusal -Bytes ([byte[]]$specRead.bytes) -Path $Path -Backend $Backend -PlannedLegType (Get-VenuePlannedLegType -SpecText ([Text.Encoding]::UTF8.GetString($specRead.bytes).TrimStart([char]0xFEFF)))
    # r19 (sol r18 B1 sibling): the bytes this shape check judged, so the budget preflight can prove it judged the same ones (Get-ExportBudgetRefusal)
    # r20: and the third element of a '' answer, so the content guard compares THESE bytes with the judged ones (one read, after master's own typed refusals)
    if ($rf.judged -and $script:SpecShapeSha256 -is [hashtable]) { $script:SpecShapeSha256[(Get-SpecDigestKey $Path)] = [string]$rf.sha256 }   # (R9-R2 A3: keyed by the file's canonical name)
    if ($rf.code) { return [string]$rf.code, [string]$rf.message }
    return '', '', [string]$rf.sha256
}

function Get-ExportBudgetRefusal([string]$Path) {
    # r8 (adversary r7 A3): an export leg whose job budget the agent would refuse (DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED: the submitted timeout passes the agent's 86400 s cap) used to be
    # refused only by the generator Invoke-VenueLeg runs AFTER the batch's lease was open, so an impossible window spent a lease (and its 30 min cooldown) on a refusal known in advance.
    # The generator's own -PreflightBudgetOnly mode (the SAME Get-ExportJobTimeBudget, over the resolved clip's real size) is asked here, in the preflight, before any claim or lease.
    # Returns 'EXPORT_TIME_BUDGET_EXCEEDED', <the generator's reason>, 'SPEC_READ_FAILED' (r18: the spec could not be read or parsed here), or '', '' for a leg that is not an export, export fields the shape predicates refuse (they own that), and a clip
    # this host cannot resolve (the leg's generator still refuses it, typed, as before: the budget of an unreadable clip is unknowable here).
    # r18 (sol r17 B1, EXPORT-VENUE-LEG-1-OPEN-18-2 = adversary pass18 A2): every caller runs this AFTER the shape check, whose own read of the same file parsed one JSON object. A read
    # here that throws (a transient sharing violation, the share not answering), bytes that no longer parse, or a root that is no longer one object is NOT "no refusal": it used to return
    # '', '', every caller (-LegPlan, -LegSet, -LegSpec) went on, and no later check repeats the budget, so an over-cap window reached a claim and a lease. It is the typed refusal
    # SPEC_READ_FAILED, which all three callers already turn into an exit 2 before any claim or lease (they act on any non-empty code), and no budget child is started.
    # r19 (sol r18 B2 = pass20-A2): this read used to be a synchronous ReadAllBytes BEFORE the remaining-room check below, so a share that stopped answering here held the batch past
    # -DeadlineUtc and no child bound could interrupt it. It is bounded by the same room (Read-SpecBytesWithin, Get-SpecReadBoundSec); no answer in it is the typed
    # EXPORT_BUDGET_PREFLIGHT_TIMEOUT, which every caller turns into an exit 2 before any claim or lease.
    try {
        if ($ExportBudgetSpecReadFault) { throw [IO.IOException]::new("EXPORT_BUDGET_SPEC_READ_FAULT seam: the process cannot access the file '$Path' because it is being used by another process") }
        $readBound = Get-SpecReadBoundSec
        $specRead = Read-SpecBytesWithin $Path $readBound ($ExportBudgetSpecReadDelaySec * 1000)
        if ($specRead.state -ceq 'TIMEOUT') { return 'EXPORT_BUDGET_PREFLIGHT_TIMEOUT', "'$Path' cannot be run: the export budget preflight's read of the leg spec did not answer within $([Math]::Round([Math]::Max(0.0, $readBound), 1)) s (the time left before -DeadlineUtc, less 2 s, under a 120 s cap), so its job budget is unchecked; no claim or lease is taken on it" }
        if ($specRead.state -cne 'OK') { throw [IO.IOException]::new([string]$specRead.error) }
        $specBytes = [byte[]]$specRead.bytes
    } catch { return 'SPEC_READ_FAILED', "'$Path' cannot be run: the export budget preflight could not read the leg spec ($($_.Exception.Message -replace '\s+', ' ')), so its job budget is unchecked; no claim or lease is taken on it" }
    # r19 (sol r18 B1 = pass20-A1): these are the bytes the budget judges. Their sha256 is recorded, and every later read before a lease or a leg is compared with it
    # (Get-InputContentRefusal; the leg's own read through -ExpectSpecSha256). The shape check's earlier read must have judged the same bytes, or the two checks judged two specs.
    $judgedSha = Get-BytesSha256 $specBytes
    $digestKey = Get-SpecDigestKey $Path   # DV-PLANNED-SPEC-HASH-BIND-R9-R2-RESIDUE-1 (adversary pass 2 A3): one file under two spellings is one key
    if ($script:SpecShapeSha256.ContainsKey($digestKey) -and [string]$script:SpecShapeSha256[$digestKey] -cne $judgedSha) {
        return 'SPEC_CHANGED_AFTER_PREFLIGHT', "'$Path' cannot be run: the leg spec changed between the preflight's shape check (sha256 $($script:SpecShapeSha256[$digestKey])) and its export budget read (sha256 $judgedSha); no claim or lease is taken on bytes no single check judged"
    }
    $script:SpecBudgetSha256[$digestKey] = $judgedSha
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r6 (adversary-fa329743.json A3/A4): the planned leg type is judged HERE, from the judged bytes, and recorded; the
    # host-load read after the leg uses the record and never reopens the spec (no unbounded read at classification, no later file change can grant or revoke)
    $script:SpecPlannedLegType[$digestKey] = Get-VenuePlannedLegType -SpecText ([Text.Encoding]::UTF8.GetString($specBytes).TrimStart([char]0xFEFF))
    try { $spec = [Text.Encoding]::UTF8.GetString($specBytes) | ConvertFrom-Json -NoEnumerate -ErrorAction Stop }
    catch { return 'SPEC_READ_FAILED', "'$Path' cannot be run: the leg spec no longer parses on the export budget preflight's read ($($_.Exception.Message -replace '\s+', ' ')), so its job budget is unchecked; no claim or lease is taken on it" }
    if ($spec -isnot [System.Management.Automation.PSCustomObject]) { return 'SPEC_READ_FAILED', "'$Path' cannot be run: the leg spec is no longer one JSON object on the export budget preflight's read, so its job budget is unchecked; no claim or lease is taken on it" }
    # BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1: whether the leg is unpaced is read from THESE judged bytes (never a second read at gate time): only the JSON boolean true counts
    $unpacedArg = Get-DvProp (Get-DvProp $spec 'generatorArgs') 'unpaced'
    $script:SpecUnpaced[$digestKey] = ($unpacedArg -is [bool] -and $unpacedArg)
    # adversary-9c232bf4.json A1: a scalar call with no -Backend plans backend '' and Invoke-VenueLeg then runs the FIRST backend the spec lists (Invoke-VenueLeg.ps1:326, the same expression)
    $specBackends = Get-DvProp $spec 'backends'   # (assigned first: Get-DvProp returns `, $value`, and @(Get-DvProp ...) would hold the whole array as ONE element)
    # adversary-9bed3018.json A2: a spec whose backends list is empty passed the shape check; indexing [0] of it threw an unhandled 'Index was outside the bounds of the array.' where the scalar call
    # used to get its typed refusal (BAD_BACKEND / the generator's). No first backend is '' (a leg with no known backend is not an unpaced CPU leg), never an exception.
    $script:SpecFirstBackend[$digestKey] = $(if (@($specBackends).Count -gt 0) { [string]@($specBackends)[0] } else { '' })
    if ([string](Get-DvProp $spec 'legType') -cne 'export') { return '', '' }
    $export = Get-DvProp $spec 'export'
    $clipId = [string](Get-DvProp $spec 'clipId'); $format = [string](Get-DvProp $export 'format'); $frames = Get-DvProp $export 'maxFrames'
    if ($clipId -cnotmatch '^[A-Za-z]\d{2}-\d{3,4}\z' -or $format -cnotin @('cdng-lossless', 'prores') -or -not ($frames -is [int] -or $frames -is [long]) -or $frames -lt 24 -or $frames -gt 100000) { return '', '' }
    $pwshExe = [Diagnostics.Process]::GetCurrentProcess().MainModule.FileName
    # r11 (sol r9 B1, EXPORT-BUDGET-PREFLIGHT-CHILD-DEADLINE-1): the child resolves the clip (a gate script, a share read) and used to be waited for with no deadline, so a hung resolver held the
    # batch before any claim for ever. It is now a BOUNDED child: the room left before -DeadlineUtc (less $script:ExportBudgetPreflightReserveSec for the refusal) under a hard cap. No room, or
    # a child still running at its bound (killed with its tree; the kill is confirmed or said to be unconfirmed), is the typed refusal EXPORT_BUDGET_PREFLIGHT_TIMEOUT, which all three callers
    # turn into an exit 2 before any claim or lease. A clip that merely cannot be resolved stays what it was (the generator refuses it later, typed): only the HANG is refused here.
    # (adversary r11 A4: the room is compared as a DOUBLE before any Int32 narrowing: a -DeadlineUtc far in the past is a room of billions of negative seconds, which no [int] holds; A6: the child's
    # post-bound cleanup waits (kill, both streams) share $script:ExportBudgetPreflightCleanupMs, which is taken out of the room too, so the whole call ends before -DeadlineUtc)
    $room = ($deadline - [DateTime]::UtcNow).TotalSeconds - $script:ExportBudgetPreflightReserveSec - ($script:ExportBudgetPreflightCleanupMs / 1000.0)
    $boundFloor = [Math]::Floor([Math]::Min([double]$script:ExportBudgetPreflightCapSec, $room))
    if ($boundFloor -lt 1) { return 'EXPORT_BUDGET_PREFLIGHT_TIMEOUT', "'$Path' cannot be run: the export budget preflight was not started, $([Math]::Round([Math]::Max(0.0, $room), 1)) s were left before -DeadlineUtc (less $($script:ExportBudgetPreflightReserveSec) s)" }
    $boundSec = [int]$boundFloor   # (in range: the floor is between 1 and the 120 s cap)
    $bp = Invoke-VenueBoundedProcess -FilePath $pwshExe -ArgumentList @('-NoProfile', '-File', $ExportBudgetScript, '-PreflightBudgetOnly', '-ClipId', $clipId, '-Format', $format, '-MaxFrames', [string][int]$frames) -TimeoutSec $boundSec -CleanupWaitMs $script:ExportBudgetPreflightCleanupMs
    if ($bp.timedOut) { return 'EXPORT_BUDGET_PREFLIGHT_TIMEOUT', $(if ($bp.started -eq $false) { "'$Path' cannot be run: the export budget preflight was not started: the process listing before its launch used the whole $boundSec s allowance (nothing was launched, so nothing was killed)" } else { "'$Path' cannot be run: the export budget preflight did not answer in $boundSec s and was killed ($(if ($bp.killConfirmed) { 'kill confirmed' } else { 'kill UNCONFIRMED: the child may still be running' }))" }) }
    $text = (@($bp.stdout, $bp.stderr) | Where-Object { $_ }) -join "`n"
    if ($text -match '(?m)DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED[^\r\n]*') { return 'EXPORT_TIME_BUDGET_EXCEEDED', "'$Path' cannot be run: $($Matches[0] -replace '\s+', ' ')" }
    if ($bp.exit -eq 0) { return '', '' }
    # r18 sibling (sol r17 B1 class: an input this preflight could not read was "no refusal"): the child failed with no budget marker, i.e. the clip did not resolve here. Its size is
    # unknowable, but the clip-INDEPENDENT floor is not: the generator's -DescribeTimeBudgetBytes 0 (no identity read; the same Get-ExportJobTimeBudget) still holds the export wait of
    # max(900, 4 x maxFrames) s, so maxFrames=100000 is past the agent's cap whatever the clip. A window whose floor alone is refused is refused HERE, before any claim or lease; a
    # window whose floor fits is left to the leg's generator, which refuses the unresolvable clip typed, as before. The same bounded child, under what is left of the same room.
    $room = ($deadline - [DateTime]::UtcNow).TotalSeconds - $script:ExportBudgetPreflightReserveSec - ($script:ExportBudgetPreflightCleanupMs / 1000.0)
    $boundFloor = [Math]::Floor([Math]::Min([double]$script:ExportBudgetPreflightCapSec, $room))
    if ($boundFloor -lt 1) { return 'EXPORT_BUDGET_PREFLIGHT_TIMEOUT', "'$Path' cannot be run: the clip did not resolve here and the clip-independent export budget floor was not started, $([Math]::Round([Math]::Max(0.0, $room), 1)) s were left before -DeadlineUtc (less $($script:ExportBudgetPreflightReserveSec) s)" }
    $boundSec = [int]$boundFloor
    $fp = Invoke-VenueBoundedProcess -FilePath $pwshExe -ArgumentList @('-NoProfile', '-File', $ExportBudgetScript, '-DescribeTimeBudgetBytes', '0', '-MaxFrames', [string][int]$frames) -TimeoutSec $boundSec -CleanupWaitMs $script:ExportBudgetPreflightCleanupMs
    if ($fp.timedOut) { return 'EXPORT_BUDGET_PREFLIGHT_TIMEOUT', $(if ($fp.started -eq $false) { "'$Path' cannot be run: the clip did not resolve here and the clip-independent export budget floor was not started: the process listing before its launch used the whole $boundSec s allowance (nothing was launched, so nothing was killed)" } else { "'$Path' cannot be run: the clip did not resolve here and the clip-independent export budget floor did not answer in $boundSec s and was killed ($(if ($fp.killConfirmed) { 'kill confirmed' } else { 'kill UNCONFIRMED: the child may still be running' }))" }) }
    $floorText = (@($fp.stdout, $fp.stderr) | Where-Object { $_ }) -join "`n"
    if ($floorText -match '(?m)DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED[^\r\n]*') { return 'EXPORT_TIME_BUDGET_EXCEEDED', "'$Path' cannot be run: the clip did not resolve here, and the clip-independent floor alone (a 0-byte clip) is refused: $($Matches[0] -replace '\s+', ' ')" }
    # (adversary pass 19 A1: the floor reads no clip, so a floor child that ends with no answer -- a nonzero exit and no marker, e.g. its module import held without read sharing -- is
    # not "unknowable": the window's budget is unchecked, and that is the typed refusal, never "no refusal")
    if ($fp.exit -ne 0) {
        $firstLine = @(($floorText -split '\r?\n') | Where-Object { $_.Trim() } | Select-Object -First 1)
        return 'EXPORT_BUDGET_PREFLIGHT_FAILED', "'$Path' cannot be run: the clip did not resolve here and the clip-independent export budget floor could not be evaluated (exit $($fp.exit)$(if ($firstLine.Count) { ': ' + ($firstLine[0] -replace '\s+', ' ') })), so its job budget is unchecked; no claim or lease is taken on it"
    }
    return '', ''
}

function Get-ScalarLegShapeRefusal([string]$Path, [string]$LegBackend = $Backend) {
    # CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r8 (adversary r8 A3): the -LegSpec / -LegSet modes run the leg's SHAPE predicate (Get-DvLegSpecShapeRefusal, the one
    # the leg and Get-LegSpecRefusal call) before any claim, read the way the leg reads the spec (-NoEnumerate). A spec that does not parse is left to the
    # existing paths (unchanged); only a shape the leg would throw on after the lease opened is refused here. '' when the shape is runnable.
    # fix 2 (adversary r8 fix-1 A1): a root the leg rejects is refused too -- bytes that are not JSON (the leg's ConvertFrom-Json throws) and a JSON null (it parses
    # to $null, which the predicate refuses as not one object); a predicate that throws is a refusal, never an unhandled exit.
    # r19 (sol r18 B2 sibling :1421): a bounded read (Read-SpecBytesWithin); no answer before -DeadlineUtc is the typed SPEC_READ_TIMEOUT (its caller stops on the code itself)
    if ($script:SpecShapeSha256 -is [hashtable]) { [void]$script:SpecShapeSha256.Remove((Get-SpecDigestKey $Path)) }   # BATCH-3 r9 (adversary pass 11 A2): only THIS read may answer for the path (a read that fails leaves no digest)
    $specRead = Read-SpecBytesWithin $Path (Get-SpecReadBoundSec)
    if ($specRead.state -ceq 'TIMEOUT') { return "SPEC_READ_TIMEOUT '$Path' cannot be run: the leg spec could not be read within the time left before -DeadlineUtc; no claim or lease is taken on it" }
    if ($specRead.state -cne 'OK') { return "the leg spec is not valid JSON (it could not be read: $($specRead.error -replace '\s+', ' '))" }
    # r19 (sol r18 B1 sibling): the bytes this shape check judged. DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-3 r9 (adversary pass 11 A2): recorded BEFORE the parse, so the
    # -LegSet caller compares them with the planner's sha256 before a parse refusal can stand in for SPEC_CHANGED_AFTER_PREFLIGHT
    $script:SpecShapeSha256[(Get-SpecDigestKey $Path)] = Get-BytesSha256 $specRead.bytes
    try { $spec = [Text.Encoding]::UTF8.GetString($specRead.bytes) | ConvertFrom-Json -NoEnumerate -ErrorAction Stop }
    catch { return "the leg spec is not valid JSON ($($_.Exception.Message -replace '\s+', ' '))" }
    try { $refusal = Get-DvLegSpecShapeRefusal -Spec $spec } catch { return "the leg spec cannot be shape-checked ($($_.Exception.Message -replace '\s+', ' '))" }
    # R2-NARROW-1 r2 (adversary-7c5bfe86.json A7, sibling of Get-LegSpecRefusal): a spec the strict reader cannot type (a member repeated in any spelling) is refused on the scalar route too, before any claim
    if ($null -eq $refusal -and [string]::Equals((Get-VenuePlannedLegType -SpecText ([Text.Encoding]::UTF8.GetString($specRead.bytes).TrimStart([char]0xFEFF))), 'unknown', [StringComparison]::Ordinal)) {
        return "the leg spec cannot be run: its legType cannot be judged by the strict spec reader (a member repeated in any spelling): a spec whose legType is ambiguous is never planned or run"
    }
    if ($null -ne $refusal) { return [string]$refusal }
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A8, batch sibling): the rest of what the leg refuses before it generates anything -- the schema, the backend (-Backend, or the
    # entry's; blank = the spec's first, as the leg does), the visual-capture pair, scale, display, card, legId -- by the ONE predicate the -LegPlan route and the chain call, on
    # the same bytes. Before this the scalar and set routes opened a lease on such a spec and the leg ended LEG_FAILED.
    $rf = Get-VenueLegSpecRefusal -Bytes ([byte[]]$specRead.bytes) -Path $Path -Backend $LegBackend -PlannedLegType (Get-VenuePlannedLegType -SpecText ([Text.Encoding]::UTF8.GetString($specRead.bytes).TrimStart([char]0xFEFF)))
    $(if ($rf.code) { [string]$rf.reason } else { '' })
}

# The planned legs: name, spec path, backend ('' = whatever the spec lists). Same naming as Invoke-VenueChain.
$plan = [System.Collections.Generic.List[object]]::new()
$planRecord = $null
if ($legPlanMode) {
    # LEASE-BATCH-MULTI-BUILD-1 (item 9): read the plan, validate EVERY item (shape first, then each build staged with that manifest), then order it.
    try {
        Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force   # the leg process's own spec predicates, run in preflight (Get-LegSpecRefusal)
        $planPath = $(if (Test-Path -LiteralPath $LegPlan -PathType Leaf) { (Resolve-Path -LiteralPath $LegPlan).Path } else { $null })
        if (-not $planPath) { Stop-PlanRefused 'LEG_PLAN_UNREADABLE' 0 "no plan file at '$LegPlan'" }
        $outputRefusal = Get-RunDirOutputRefusal $planPath   # r9: the plan is an input too (leg-plan.json is written over it once the claim is held)
        if ($outputRefusal) { Stop-PlanRefused (Get-OutputRefusalCode 'LEG_PLAN_IS_RUN_OUTPUT') 0 "the plan file $outputRefusal" }
        # r19 (sol r18 B2 sibling sweep): the plan's read is bounded by the room before -DeadlineUtc too; no answer in it is the typed LEG_PLAN_UNREADABLE, never a read past the deadline
        $planRead = Read-SpecBytesWithin $planPath (Get-SpecReadBoundSec)
        if ($planRead.state -ceq 'TIMEOUT') { Stop-PlanRefused 'LEG_PLAN_UNREADABLE' 0 "'$planPath' could not be read within the time left before -DeadlineUtc" }
        $doc = try { if ($planRead.state -cne 'OK') { throw [string]$planRead.error }; [IO.StreamReader]::new([IO.MemoryStream]::new([byte[]]$planRead.bytes), $true).ReadToEnd() | ConvertFrom-Json -NoEnumerate } catch { Stop-PlanRefused 'LEG_PLAN_UNREADABLE' 0 "'$planPath' is not JSON: $($_.Exception.Message)" }
        # Dot B1: the entries are kept exactly as written, nulls included, so each is shape-checked at its ORIGINAL position below. Nothing here filters, unrolls or wraps them.
        $rawItems = $null
        if ($doc -is [array]) { $rawItems = $doc }
        elseif ($doc -is [System.Management.Automation.PSCustomObject] -and $doc.PSObject.Properties['legs']) {
            if ($doc.PSObject.Properties['schema'] -and [string]$doc.schema -cne 'mlv-app/venue-lease-leg-plan/v1') { Stop-PlanRefused 'LEG_PLAN_UNREADABLE' 0 "schema '$($doc.schema)' is not mlv-app/venue-lease-leg-plan/v1" }
            if ($doc.legs -isnot [array]) { Stop-PlanRefused 'LEG_PLAN_UNREADABLE' 0 "'legs' in '$planPath' is not an array (a single leg is a one-item array)" }
            $rawItems = $doc.legs
        }
        if ($null -eq $rawItems -or $rawItems.Count -eq 0) { Stop-PlanRefused 'LEG_PLAN_UNREADABLE' 0 "'$planPath' names no legs (an array of items, or an object with a legs array)" }
        $planDir = Split-Path -Parent $planPath
        $items = [System.Collections.Generic.List[object]]::new()
        for ($i = 0; $i -lt $rawItems.Count; $i++) {
            $it = $rawItems[$i]; $n = $i + 1
            if ($it -isnot [System.Management.Automation.PSCustomObject]) { Stop-PlanRefused 'BAD_ITEM_SHAPE' $n "an item is an object {legSpec, backend, sourceCommit, buildManifestSha256, arm}, not $(if ($null -eq $it) { 'null' } else { $it.GetType().Name }); the whole plan is refused" }
            $sc = [string]$it.sourceCommit; $ms = [string]$it.buildManifestSha256; $be = [string]$it.backend; $arm = [string]$it.arm; $ref = [string]$it.legSpec
            # the scalar form's own patterns (ValidatePattern, case-insensitive) and backend set; \z, not $, so a final LF is not accepted (sol r3 A3)
            if ($sc -notmatch '^[0-9a-f]{40}\z') { Stop-PlanRefused 'BAD_SOURCE_COMMIT' $n "sourceCommit '$sc' is not 40 hex" }
            if ($ms -notmatch '^[0-9a-f]{64}\z') { Stop-PlanRefused 'BAD_MANIFEST_SHA256' $n "buildManifestSha256 '$ms' is not 64 hex" }
            if ($be -notmatch '\A(?:cuda|cpu)\z') { Stop-PlanRefused 'BAD_BACKEND' $n "backend '$be' is not cuda or cpu" }
            if ($arm -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,31}\z') { Stop-PlanRefused 'BAD_ARM' $n "arm '$arm' is not a label of 1-32 of [A-Za-z0-9._-]" }
            $path = $(if ($ref) { Resolve-LegSpecPath $ref $planDir } else { $null })
            if (-not $path) { Stop-PlanRefused 'LEG_SPEC_MISSING' $n "no leg spec at '$ref'" }
            # adversary r7 pass 2 A1, r9: a spec that IS one of the files this run writes under -RunDir (the one list above) would be overwritten after the lease opened.
            $outputRefusal = Get-RunDirOutputRefusal $path
            if ($outputRefusal) { Stop-PlanRefused (Get-OutputRefusalCode 'LEG_SPEC_IS_RUN_OUTPUT') $n "the leg spec $outputRefusal" }
            $specRefusal = Get-LegSpecRefusal $path $be
            if ($specRefusal[0]) { Stop-PlanRefused $specRefusal[0] $n $specRefusal[1] }
            $budgetRefusal = Get-ExportBudgetRefusal $path   # r8 (adversary r7 A3): an export window the agent's job cap refuses is refused HERE, before any claim or lease
            if ($budgetRefusal[0]) { Stop-PlanRefused $budgetRefusal[0] $n $budgetRefusal[1] }
            $items.Add([pscustomobject]@{ item = $n; legId = (Get-LegSpecId $path); spec = $path; backend = $be.ToLowerInvariant(); arm = $arm; sourceCommit = $sc.ToLowerInvariant(); buildManifestSha256 = $ms.ToLowerInvariant()
                    specSha256 = [string]$script:SpecBudgetSha256[(Get-SpecDigestKey $path)] })   # r2 (adversary A1 class): THIS item's judged bytes
        }
        # Each build once (the read Invoke-VenueChain's supplementary leg makes): staged on the venue, and with exactly the manifest the item names.
        # VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1: how the build is hashed (the venue's setting), said once and kept in the batch receipt. (stdout: a manifest that is batch.log is only found below)
        try { $script:buildCheck = Resolve-VenueBuildCheckRoute -Venue $Venue -AgentShare $AgentShare -SeamPath $BuildCheckSeam }
        # (stderr only: no manifest was looked at yet, so batch.log may be one of them)
        catch { $script:RunOutputAliased = $true; Stop-PlanRefused 'BUILD_CHECK_ROUTE_UNKNOWN' 0 ($_.Exception.Message -creplace '^BUILD_CHECK_ROUTE_UNKNOWN ', '') }
        Write-Output "BUILD_CHECK_ROUTE venue=$Venue route=$($script:buildCheck.route) reason=$($script:buildCheck.reason)"
        $builds = [ordered]@{}
        foreach ($it in $items) {
            $short = $it.sourceCommit.Substring(0, 12)
            if (-not $builds.Contains($it.sourceCommit)) {
                # another owner that holds the claim may be measuring: its venue gets no ssh call from here, not even a busy test
                $putOff = ''
                if ($script:buildCheck.route -ceq 'ssh') {
                    $cs = Get-VenueClaimForCheck -Venue $Venue -ClaimDir $ClaimDir
                    # who holds the venue is not known: no call goes to a venue that may be measuring, and only a claim that was read, or a busy venue, puts the check off
                    if ($cs.unread) { $script:RunOutputAliased = $true; Stop-PlanRefused 'BUILD_CHECK_NO_ANSWER' $it.item "the staged build for $short was not checked: kind=claim-unread the venue claim file could not be read (another process holds it or it is half written), so whether another owner holds the venue is unknown; no ssh call was made" }
                    if ($cs.state -cin @('LIVE', 'BUSY') -and -not ($null -ne $cs.claim -and [string]$cs.claim.ownerPid -ceq [string]$PID)) { $putOff = "claim-held state=$($cs.state)$(if ($null -ne $cs.claim) { " holderPid=$($cs.claim.ownerPid) runDir=$($cs.claim.runDir)" })" }
                }
                if (-not $putOff) {
                    $builds[$it.sourceCommit] = Get-VenueStagedBuildManifest -AgentShare $AgentShare -SourceCommit $it.sourceCommit -BuildCheck $script:buildCheck -ProbeScript $stagedBuildProbe -ArtifactProbeScript $artifactProbe -TimeoutSec 30 -VerifyArtifacts -ArtifactTimeoutSec 300 }
                $checked = $builds[$it.sourceCommit]   # $null when no check was made
                if ($null -ne $checked -and $checked.state -ceq 'VENUE_BUSY') { $putOff = "venue-busy $($checked.error)" }
                if ($putOff) {
                    $builds[$it.sourceCommit] = [pscustomobject]@{ state = 'DEFERRED'; sha256 = $null; path = (Get-VenueBuildManifestPath -AgentShare $AgentShare -SourceCommit $it.sourceCommit); error = $putOff; deferred = $true; deferredManifestSha256 = $it.buildManifestSha256 }
                    Write-Output "PLAN_CHECK_DEFERRED reason=$putOff build=$short item=$($it.item) (the claim guard makes the full check before a lease can open)"
                }
            }
            $st = $builds[$it.sourceCommit]
            # a check that could not be made: refused at once, on stderr only. The manifest is not opened again over a share that may have stopped answering, and batch.log is not written, as
            # nothing showed that it is no input (#705 r14, adversary r14 pass 2 A1: a manifest that is batch.log is never appended to by a refusal's own log line).
            if ($st.state -ceq 'BUILD_CHECK_NO_ANSWER') { $script:RunOutputAliased = $true; Stop-PlanRefused 'BUILD_CHECK_NO_ANSWER' $it.item "the staged build for $short could not be checked on the venue: $($st.error) (the share is never read instead)" }
            if ($st.artifactsUnhashed) { $script:RunOutputAliased = $true; Stop-PlanRefused 'SHARE_UNREACHABLE' $it.item "the staged build manifest for $short could not be read at $($st.path): $($st.error)" }
            if ($st.state -ceq 'UNREACHABLE') { Stop-PlanRefused 'SHARE_UNREACHABLE' $it.item "the staged build manifest for $short could not be read at $($st.path): $($st.error)" }
            if ($st.state -cne 'STAGED' -and -not ($st.deferred -and -not (Test-NothingAtName $st.path))) {
                # the venue has no manifest, but the share's name was not looked at: a file there may be batch.log, so this one is on stderr only too
                if ($script:buildCheck.route -ceq 'ssh') { $script:RunOutputAliased = $true }
                Stop-PlanRefused 'BUILD_NOT_STAGED' $it.item "no staged build manifest for $short at $($st.path); the runner stages and builds nothing" }
            # r12 (adversary r12 A1): the manifest is an input the legs read, so it gets the guard the plan and the specs get: a hard link or a link that makes it one of the files this run writes
            # (leg-plan.json, a batch receipt, ...) would have it overwritten after the lease opened. r16 (adversary r16 A1): BEFORE its digest and content refusals, as the specs' guard
            # comes before theirs: a manifest that is batch.log was appended to by the BUILD_MANIFEST_MISMATCH refusal's own log line.
            $outputRefusal = Get-RunDirOutputRefusal $st.path
            if ($outputRefusal) { Stop-PlanRefused (Get-OutputRefusalCode 'BUILD_MANIFEST_IS_RUN_OUTPUT') $it.item "the staged build manifest for $short $outputRefusal" }
            if ($st.deferred) {
                # no digest to compare yet. The claim guard checks each build once, against the first item's digest, so two items may not name two manifests for one build here either.
                if ($st.deferredManifestSha256 -cne $it.buildManifestSha256) { Stop-PlanRefused 'BUILD_MANIFEST_MISMATCH' $it.item "the plan names two manifests for $short ($($st.deferredManifestSha256) and $($it.buildManifestSha256)); one build has one manifest" }
                continue
            }
            if ($st.sha256 -cne $it.buildManifestSha256) { Stop-PlanRefused 'BUILD_MANIFEST_MISMATCH' $it.item "the staged build manifest for $short is sha256 $($st.sha256), not $($it.buildManifestSha256) (a different build is never substituted)" }
            # r5 (adversary A2): and the manifest must be one the leg job's validator accepts (its commit, dll pair digest and symbol presence), not only the one named by hash
            if ($st.contentProblem) { Stop-PlanRefused 'BUILD_MANIFEST_MISMATCH' $it.item "the staged build manifest for $short at $($st.path) is not one the leg job accepts: $($st.contentProblem)" }
            # LEASE-BATCH-PLAN-ARTIFACT-PREFLIGHT-1: and the cached artifacts the manifest's digests name must exist and hash to them (the leg job throws on either after the lease opened)
            if ($st.artifactProblem) { $ap = $st.artifactProblem -split ' ', 2; Stop-PlanRefused $ap[0] $it.item "the staged build for ${short}: $($ap[1])" }
        }
        $ordered = $(if ($PlanOrder -ceq 'Interleave') { @(Get-VenueInterleavedLegPlan -Items @($items)) } else { @($items) })
        $spread = $null
        if ($PlanOrder -ceq 'ThermalSpread') {
            # item 10: heavy is measured from the -HeatFrom receipts (a leg key whose next leg on the same lease read hot), never a hand-kept list
            $hh = Read-VenueLegHeatHistory -RunDir $HeatFrom
            $hk = Get-VenueHeavyLegKeys -Rows @($hh.rows)
            $sp = Get-VenueThermalSpreadOrder -Items @($items) -Heavy ([bool[]]@($items | ForEach-Object { $hk.Contains("$($_.legId)|$($_.backend)") }))
            $ordered = @($sp.items)
            $spread = [ordered]@{ heatFrom = @($HeatFrom); heatRows = @($hh.rows).Count; skipped = @($hh.skipped); heavyKeys = @($hk.Keys); heavyAdjacentBefore = $sp.heavyAdjacentBefore; heavyAdjacent = $sp.heavyAdjacent }
        }
        foreach ($it in $ordered) {
            $plan.Add([pscustomobject]@{ name = ('{0:00}-{1}-{2}-{3}' -f ($plan.Count + 1), $it.legId, $it.backend, $it.arm); spec = $it.spec; backend = $it.backend
                    arm = $it.arm; sourceCommit = $it.sourceCommit; buildManifestSha256 = $it.buildManifestSha256; planItem = $it.item; specSha256 = $it.specSha256 })
        }
        $planRecord = [ordered]@{ schema = 'mlv-app/venue-lease-leg-plan-run/v1'; legPlan = $planPath; order = $PlanOrder; arms = @($plan | ForEach-Object { $_.arm } | Select-Object -Unique)
            legs = @($plan | ForEach-Object { [ordered]@{ name = $_.name; planItem = $_.planItem; arm = $_.arm; backend = $_.backend; sourceCommit = $_.sourceCommit; buildManifestSha256 = $_.buildManifestSha256; spec = $_.spec } })
            builds = @($builds.Keys | ForEach-Object { [ordered]@{ sourceCommit = $_; state = $builds[$_].state; sha256 = $builds[$_].sha256; path = $builds[$_].path } }) }
        if ($null -ne $spread) { $planRecord.thermalSpread = $spread }
    } catch {
        # sol r3 second pass A2: whatever else a plan item makes the validation throw on is still the typed refusal of the whole plan (exit 2, BATCH_USAGE), never an exit 1.
        Stop-PlanRefused 'LEG_PLAN_INVALID' 0 "the plan could not be validated: $($_.Exception.Message -replace '\s+', ' ')"
    }
} elseif ($LegSet) {
    Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force
    $sp = try { Get-DvLegSetPlan -LegSetPath (Join-Path $here "legsets\$LegSet.json") -Repeats $Repeats -Backend $(if ($Backend) { $Backend } else { '' }) } catch { Stop-Usage $_.Exception.Message }
    foreach ($e in $sp.plan) {
        $shapeRefusal = Get-ScalarLegShapeRefusal ([string]$e.specPath) ([string]$e.backend)   # (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the entry's own backend) CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r8 (adversary r8 A3): before the lease, as -LegPlan does
        if ($shapeRefusal -clike 'SPEC_READ_TIMEOUT *') { Stop-Usage "$shapeRefusal (planned_sha256=$($e.specSha256))" }   # r19 (sol r18 B2 sibling): the read's own typed code (r2 A4: with the planner's hash, as the other -LegSet refusals)
        # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-3 r9 (adversary pass 11 A2): the planner comparison comes BEFORE the shape and budget verdicts, so bytes that changed after
        # planning are named as changed (with the planned hash) whatever those checks would have said about the new bytes
        $shapeSha = [string]$script:SpecShapeSha256[(Get-SpecDigestKey ([string]$e.specPath))]
        if ($shapeSha -and $shapeSha -cne [string]$e.specSha256) {
            Stop-Usage "SPEC_CHANGED_AFTER_PREFLIGHT '$($e.specPath)' cannot be run: the leg spec read as sha256 $shapeSha after the leg-set planner judged sha256 $($e.specSha256) (planned_sha256=$($e.specSha256)); no claim or lease is taken on bytes the planner did not judge"
        }
        if ($shapeRefusal) { Stop-Usage "LEG_SPEC_INVALID '$($e.specPath)' cannot be run: $shapeRefusal" }
        $budgetRefusal = Get-ExportBudgetRefusal ([string]$e.specPath)   # r8 (adversary r7 A3): before the lease, as -LegPlan does
        # DV-PLANNED-SPEC-HASH-BIND-R9-RESIDUE-1 r1 (sol r9): bytes replaced AFTER the shape read and BEFORE the budget read are refused by the budget read itself, whose message knows no
        # planner. In this -LegSet loop that refusal names the planner's hash like every other spec-changed refusal here.
        # (r2, adversary pass 1 A4: every budget-read refusal here, SPEC_READ_FAILED and the preflight timeout included, names the hash the planner judged)
        if ($budgetRefusal[0]) { Stop-Usage "$($budgetRefusal[0]) $($budgetRefusal[1]) (planned_sha256=$($e.specSha256))" }
        # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1 (sol r6 INV-3 sibling): the set planner judged THESE bytes (legId, twin, the name it reached; Get-DvLegSetPlan's specSha256), and the
        # shape and budget reads above are later reads of the same path. The bytes they judged (and every later read, the leg's own -ExpectSpecSha256 included, is bound to) must
        # be the planner's, or bytes swapped in after planning (a committed visual twin's) would pass both checks and run in the planned speed slot. Refused before any claim or lease.
        $entryBoundSha = [string]$script:SpecBudgetSha256[(Get-SpecDigestKey ([string]$e.specPath))]
        # R10 (key r10 B1): no digest at all is not "changed bytes" (the old refusal named an empty sha256): it is bytes nothing judged
        $unjudged = Get-UnjudgedSpecRefusal ([string]$e.specPath) ([string]$e.specSha256) $entryBoundSha
        if ($unjudged) { Stop-Usage "$unjudged (planned_sha256=$($e.specSha256))" }
        if ($entryBoundSha -cne [string]$e.specSha256) {
            Stop-Usage "SPEC_CHANGED_AFTER_PREFLIGHT '$($e.specPath)' cannot be run: the leg spec read as sha256 $entryBoundSha after the leg-set planner judged sha256 $($e.specSha256) (planned_sha256=$($e.specSha256)); no claim or lease is taken on bytes the planner did not judge"
        }
        $plan.Add([pscustomobject]@{ name = ('{0:00}-{1}-{2}' -f $e.seq, $e.legId, $e.backend); spec = $e.specPath; backend = $e.backend; specSha256 = [string]$e.specSha256 })
    }
} else {
    Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force
    foreach ($ref in $LegSpec) {
        $path = Resolve-LegSpecPath $ref ''
        if (-not $path) { Stop-Usage "no leg spec at '$ref'" }
        $outputRefusal = Get-RunDirOutputRefusal $path   # r9: the same guard as a -LegPlan item's spec
        if ($outputRefusal) { Stop-Usage "$(Get-OutputRefusalCode 'LEG_SPEC_IS_RUN_OUTPUT') the leg spec $outputRefusal" }
        # CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r8 (adversary r8 A3): the leg's shape refusals (Get-DvLegSpecShapeRefusal: a non-object control container, a look
        # leg with no look, a malformed look.pairedSeekFrames) are refused HERE, before any claim or lease, as the -LegPlan preflight refuses them; the leg would
        # throw them only after the lease opened (LEG_FAILED, no receipt).
        $shapeRefusal = Get-ScalarLegShapeRefusal $path
        if ($shapeRefusal -clike 'SPEC_READ_TIMEOUT *') { Stop-Usage $shapeRefusal }   # r19 (sol r18 B2 sibling): the read's own typed code
        if ($shapeRefusal) { Stop-Usage "LEG_SPEC_INVALID '$path' cannot be run: $shapeRefusal" }
        $budgetRefusal = Get-ExportBudgetRefusal $path   # r8 (adversary r7 A3): before any claim or lease, as -LegPlan does
        if ($budgetRefusal[0]) { Stop-Usage "$($budgetRefusal[0]) $($budgetRefusal[1])" }
        $legId = Get-LegSpecId $path
        $judgedSha = [string]$script:SpecBudgetSha256[(Get-SpecDigestKey $path)]   # r2 (adversary A1 class): THIS entry's judged bytes
        for ($r = 1; $r -le $Repeats; $r++) {
            $plan.Add([pscustomobject]@{ name = ('{0:00}-{1}-{2}' -f ($plan.Count + 1), $legId, $(if ($Backend) { $Backend } else { 'spec' })); spec = $path; backend = $(if ($Backend) { $Backend } else { '' }); specSha256 = $judgedSha })
        }
    }
}
# DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1 r2 (adversary A1): the input guard and the leg child below are bound through the PATH-keyed SpecBudgetSha256, which holds the LAST
# preflight read of a path. A path named by two entries (a set, a -LegSpec list or a plan naming it twice) whose bytes changed between their preflights would bind the first
# entry (planned and judged as other bytes) to the second's. Every entry must have been judged as the bytes its path is bound to, in every form, before any claim or lease.
foreach ($leg in $plan) {
    $boundSha = [string]$script:SpecBudgetSha256[(Get-SpecDigestKey ([string]$leg.spec))]
    # DV-PLANNED-SPEC-HASH-BIND-R10-DIGEST-KEY-RESIDUE-1 (key r10 B1): an entry with no judged digest, or a path bound to none, is refused FIRST, in every form (-LegSpec, -LegPlan, -LegSet): '' -cne '' is false, so
    # the check below let one through, the content guard skipped its re-read and the leg launched with no -ExpectSpecSha256
    # (adversary pass 1 A1: a key that fell back to the spelled path is refused first, before any claim, so one spelling's swap is never left to the content guard after the claim)
    $unresolved = Get-UnresolvedSpecKeyRefusal ([string]$leg.spec)
    if ($unresolved) { if ($legPlanMode) { Stop-PlanRefused 'SPEC_KEY_UNRESOLVED' $leg.planItem ($unresolved -replace '^SPEC_KEY_UNRESOLVED ', '') } else { Stop-Usage $unresolved } }
    $unjudged = Get-UnjudgedSpecRefusal ([string]$leg.spec) ([string]$leg.specSha256) $boundSha
    if ($unjudged) { if ($legPlanMode) { Stop-PlanRefused 'SPEC_NOT_JUDGED' $leg.planItem ($unjudged -replace '^SPEC_NOT_JUDGED ', '') } else { Stop-Usage $unjudged }; }
    if ([string]$leg.specSha256 -cne $boundSha) {
        $msg = "'$($leg.spec)' cannot be run: leg $($leg.name) was judged as sha256 $($leg.specSha256) but a later preflight read of the same path judged sha256 $boundSha (planned_sha256=$($leg.specSha256)); no claim or lease is taken on bytes this leg's checks did not judge"
        if ($legPlanMode) { Stop-PlanRefused 'SPEC_CHANGED_AFTER_PREFLIGHT' $leg.planItem $msg } else { Stop-Usage "SPEC_CHANGED_AFTER_PREFLIGHT $msg" }
    }
}
# r11 (sol r10 blocker 2): every generated output name is checked HERE, before any claim, for every form: a leg name built from an accepted spec's own basename (the legId fallback) and a
# 32-character arm can pass every earlier check and then name a file the volume cannot hold, which would fail after the lease opened.
foreach ($leg in $plan) {
    $nameRefusal = Get-OutputNameRefusal $leg.name
    if ($nameRefusal) {
        if ($legPlanMode) { Stop-PlanRefused 'OUTPUT_NAME_TOO_LONG' $leg.planItem "leg $($leg.name): $nameRefusal" }
        else { Stop-Usage "OUTPUT_NAME_TOO_LONG leg $($leg.name): $nameRefusal" }
    }
}
# r11 (sol r10 blocker 3): the validated inputs, kept for the re-check once the claim is held (Get-InputOutputRefusal). A -LegSet's specs are inputs too, so they are checked now as well.
$script:guardedInputs = [System.Collections.Generic.List[object]]::new()
if ($legPlanMode) { $script:guardedInputs.Add([pscustomobject]@{ path = $planPath; kind = 'plan'; item = 0 }) }
foreach ($p in $plan) { $script:guardedInputs.Add([pscustomobject]@{ path = $p.spec; kind = 'spec'; item = $(if ($legPlanMode) { $p.planItem } else { 0 }); backend = $p.backend; specSha256 = [string]$p.specSha256 }) }   # r19 (sol r18 B1): the judged bytes' sha256; r3 (A2 class): THIS entry's own, never a path-keyed lookup
# r12 (adversary r12 A1): and each staged build manifest the plan reads (-LegPlan only; the scalar form's one build is read inside the leg job, after the lease)
if ($legPlanMode) { foreach ($b in $builds.GetEnumerator()) { $first = @($items | Where-Object { [string]::Equals([string]$_.sourceCommit, [string]$b.Key, [StringComparison]::Ordinal) })[0]; $script:guardedInputs.Add([pscustomobject]@{ path = $b.Value.path; kind = 'build'; item = $first.item; commit = $b.Key; sha256 = $first.buildManifestSha256 }) } }
# r6 pass 3 (adversary r6 pass 2 A1): each input's physical path and file identity as accepted (the preflight guard just resolved it), for Get-WriteDestinationHit
# r8 pass 2 (adversary r8 A1): an input with no accepted identity was skipped by every destination check (renamed away and re-linked, it was written through). One that will not identify
# is asked again (a save-as-rename's moment), at most three times, and one that still will not is refused here, before any claim, in its unresolved type.
foreach ($g in $script:guardedInputs) {
    $acc = $null
    for ($ask = 1; $ask -le 3 -and $null -eq $acc; $ask++) {
        $acc = $(try { [pscustomobject]@{ phys = (Get-PhysicalPath $g.path); key = (Get-FileIdentity $g.path).key } } catch { $null })
        if ($null -eq $acc -and $ask -lt 3) { Start-Sleep -Milliseconds 200 }
    }
    $g | Add-Member -NotePropertyName accepted -NotePropertyValue $acc
    if ($null -eq $acc) {
        $code = Get-InputUnresolvedCode $g.path -SkipRead:($g.kind -ceq 'build'); if (-not $code) { $code = 'INPUT_UNREADABLE' }
        $label = $(if ($g.kind -ceq 'plan') { 'the plan file' } elseif ($g.kind -ceq 'build') { 'the staged build manifest' } else { 'the leg spec' })
        Stop-InputIsOutput ([pscustomobject]@{ kind = 'unresolved'; input = $g.kind; item = $g.item; code = $code; path = $g.path; why = "$label '$($g.path)' could not be identified as it was accepted (no destination could be compared with it)" })
    }
}
if ($LegSet) { $hit = Get-InputOutputRefusal; if ($hit) { Stop-InputIsOutput $hit } }
# r5 (sol r4 B1, key3 H-B): -RunDir's physical path and file identity as the preflight found them, read ONCE here, before any claim. A guard that gave up on a location read
# (locationUnknown) may have given up on -RunDir itself, so Test-OpenOutputAlias then never reads -RunDir again unbounded (a stalled UNC or junction would hold it). r7 (sol r6 B2):
# after the open these only add a spelling refusal of TEMP there; they never stand in for where -RunDir is now (a re-read that does not answer fails the redirect closed).
$script:runDirKnown = $(try { [pscustomobject]@{ physical = (Get-PhysicalPath $RunDir); idKey = (Get-FileIdentity $RunDir).key } } catch { $null })
$script:tempSeamPlan = Get-TempReadSeamPlan   # r6: offline seam only ($null in production, no read)
# The scalar form's one build rides on every leg, so each leg is launched with its own build in either form.
if (-not $legPlanMode) { foreach ($p in $plan) { $p | Add-Member -NotePropertyName sourceCommit -NotePropertyValue $SourceCommit; $p | Add-Member -NotePropertyName buildManifestSha256 -NotePropertyValue $BuildManifestSha256 } }

function Add-PlanIdentity([object]$Row, [object]$Leg) {
    # LEASE-BATCH-MULTI-BUILD-1 (item 9c): a -LegPlan leg's batch row names its own leg, arm, backend and build. A scalar run's rows are left as they were.
    if (-not $legPlanMode) { return }
    foreach ($k in 'name', 'arm', 'backend', 'sourceCommit', 'buildManifestSha256') { $Row | Add-Member -NotePropertyName $k -NotePropertyValue $Leg.$k -Force }
}

function Format-Mean($m) { if ($null -eq $m) { 'UNKNOWN' } else { '{0:0.0}' -f $m } }

function Get-ProbeLaunchVerdict([int]$MaxWaitSec) {
    # r8 pass 3 (adversary r8 pass 2 A3): no probe without the claim. r9 (adversary r9 A2 = OPEN r8p3-A1; LEASE-BATCH-PROBE-LAUNCH-LEASE-ROOM-1): nor past the lease, as the leg's own
    # launch asks: the guards before the launch can block on a share, so the room is asked again here, and the probe's wait is cut to what is left beyond the leg's budget then.
    # A verdict object ends the probe unrun (CLAIM_LOST, LEASE_SHORT); else .maxWait is the wait to pass.
    $cl = Get-VenueClaimKeeperLoss -Keeper $claimKeeper -ClaimExpiresUtc $claim.expiresUtc
    if ($cl) { return [pscustomobject]@{ verdict = 'CLAIM_LOST'; code = 'none'; mean = $null; reason = $cl.detail; foreignFloor = $false } }
    $roomAtLaunch = [int](($leaseEnd - [DateTime]::UtcNow).TotalSeconds) - $LeaseMarginSec
    if ($roomAtLaunch -lt $legBudget) { return [pscustomobject]@{ verdict = 'LEASE_SHORT'; code = 'none'; mean = $null; reason = "roomSec=$roomAtLaunch < legBudgetSec=$legBudget (leaseMarginSec=$LeaseMarginSec)"; foreignFloor = $false } }
    [pscustomobject]@{ verdict = $null; maxWait = [int][Math]::Max(0, [Math]::Min([Math]::Min($MaxWaitSec, (Get-IdleAllowanceSec)), $roomAtLaunch - $legBudget)) }   # r3 pass 2 (adversary A1): and the idle allowance left now
}

function Invoke-QuietProbe([string]$Name, [string]$Phase, [int]$MaxWaitSec, $ThermalState = $null) {
    # One Wait-VenueQuiet run (its probe job is light: the agent runs it under the parked batch lease). verdict: QUIET | COOLDOWN_UNMET | GATE_BUSY |
    # GATE_UNREADABLE | HOST_MISMATCH | USAGE | VENUE_QUIET_UNKNOWN (not measured). The same exit-code reading as Invoke-VenueChain's probe.
    $out = Join-Path $RunDir "quiet-$Name-$Phase.out.txt"
    if (-not (Test-Path -LiteralPath $QuietScript -PathType Leaf)) { return [pscustomobject]@{ verdict = 'VENUE_QUIET_UNKNOWN'; code = 'none'; mean = $null; reason = 'PROBE_SCRIPT_MISSING'; foreignFloor = $false; heat = 'unknown'; heatText = 'no probe' } }
    $qArgs = @('-NoProfile', '-NonInteractive', '-File', $QuietScript, '-Venue', $Venue, '-WorkDir', (Join-Path $RunDir 'quiet'), '-GateLog', (Join-Path $RunDir 'gate.log'),
        '-ThresholdPercent', [string]$ThresholdPercent, '-MaxWaitSec', [string]$MaxWaitSec, '-RecheckSec', [string]$RecheckSec, '-MaxAdmissionWaitSec', '120')
    # r7: the probe writes its output here, and Wait-VenueQuiet its gate log and work folder: each is asked first (a refusal runs no probe: the batch ends in its typed stop)
    # r8 pass 3 (adversary r8 pass 2 A3): these guards can block on a share, so the claim is asked again after them, at the probe's launch itself (no probe without the claim)
    # r9 (adversary r9 A2): and the lease's room (Get-ProbeLaunchVerdict), which also cuts the probe's wait to the room left then
    # BACHELOR-THERMAL-GATE-WAIT-1 r6 (merge with #704): a thermal re-probe is a probe launch too, so it passes the same guards and the same launch-time claim and lease check
    $asked = (Test-RunDirWrite (Join-Path $RunDir 'gate.log')) -and (Test-RunDirWrite (Join-Path $RunDir 'quiet') -Directory)
    if (-not ($asked -and (Test-RunDirWrite $out))) { return [pscustomobject]@{ verdict = 'WRITE_REFUSED'; code = 'none'; mean = $null; reason = 'WRITE_REFUSED'; foreignFloor = $false; heat = 'unknown'; heatText = 'no probe' } }
    # r10 (adversary pass 13 A2, the batch sibling): the guard above asks about gate.log by NAME and the probe then appends to it by name (Wait-VenueQuiet.ps1 Write-Gate), so a
    # gate.log replaced by a link to an input between the two took the append. The name is now pinned across the probe (VenueLegSpecPreflight.psm1 Lock-VenueChainOutputName:
    # created when absent, held without delete sharing, so it cannot be deleted, renamed or replaced) and asked again under the pin, so the answer is about the file the probe
    # writes. A name that is a link or a directory, or that cannot be pinned, is not handed to the probe (it runs with no gate log; the reason goes to stderr). The pin is
    # released when the probe returns, or by the next probe when this one ended before its launch.
    if ($script:QuietGatePin) { $script:QuietGatePin.Dispose(); $script:QuietGatePin = $null }
    # (a body lifted alone by a unit harness, without the preflight module the script imports, pins nothing: NOPIN, as off Windows)
    $gatePin = $(if (Get-Command Lock-VenueChainOutputName -ErrorAction Ignore) { Lock-VenueChainOutputName -Path (Join-Path $RunDir 'gate.log') } else { [pscustomobject]@{ state = 'NOPIN'; reason = ''; pin = $null } })
    if ($gatePin.state -ceq 'REFUSED' -or $gatePin.state -ceq 'FAILED') {
        [Console]::Error.WriteLine("gate log not handed to the probe ${Name}: $($gatePin.reason -replace '\s+', ' ')")
        $gi = [Array]::IndexOf($qArgs, '-GateLog'); $qArgs = @($qArgs[0..($gi - 1)] + $qArgs[($gi + 2)..($qArgs.Count - 1)])
    } elseif ($gatePin.state -ceq 'PINNED') {
        $script:QuietGatePin = $gatePin.pin
        if (-not (Test-RunDirWrite (Join-Path $RunDir 'gate.log'))) { return [pscustomobject]@{ verdict = 'WRITE_REFUSED'; code = 'none'; mean = $null; reason = 'WRITE_REFUSED'; foreignFloor = $false; heat = 'unknown'; heatText = 'no probe' } }
    }
    # r8 (adversary-f52a32d6.json A1): the instant the wait's END is counted from (-WaitUntilUtc below) is read FIRST, before every cut of the wait (the idle allowance and
    # the lease room in Get-ProbeLaunchVerdict, the thermal cap below). Each cut then reads its own clock later, so a stall anywhere between here and the dispatch only shortens
    # the wait (spent); counted from UtcNow read at the dispatch, that stall was added on top of every bound (idle 300 - margin 60, a 90 s pause: 30 s past the agent's bound).
    # r9 (Grok G14 on #817): that instant is MONOTONIC. Read off the wall clock, a step back of this host's clock between here and the dispatch moved the end that much later
    # in the child's frame (a 60 s step: 60 s past the idle bound). The end is placed at the dispatch as the wall clock read there plus what is left of the wait.
    $dispatchTs = [Diagnostics.Stopwatch]::GetTimestamp()
    $lv = Get-ProbeLaunchVerdict $MaxWaitSec; if ($lv.verdict) { return $lv }; $wait = [int]$lv.maxWait
    # adversary r4 pass 2 A2: during a thermal wait the deadline is checked HERE, the last statement before the process starts (the Test-Path and the write guards above can stall on a
    # share): an expired wait dispatches nothing and the caller skips on the reading it already has
    # r6 (adversary r5 A1): the quiet-wait allowance is made HERE too, from the same clock reading, after every check that can stall: min(-ProbeMaxWaitSec, the lease room left
    # (Get-ProbeLaunchVerdict), the cap left). Fixed at the loop top, a stall in between dispatched a wait that outlived the cap.
    # r9 (hosted CI, idle_end_r8_adv_a1): the -DeadlineUtc bounds below (the whole-seconds cut, the hard cutoff, the last re-read) apply when the batch has a deadline, which the
    # script always sets (:387, the 6 h default). A probe called without one (its unit harness) is bounded by the cap alone, as before the deadline cut: a missing $deadline
    # was read as 63e9 s in the past (a $null minus a DateTime), so every thermal re-probe was refused as expired and none placed its wait end. Only $null is "no deadline": any
    # other value (a DateTime, a start cap's instant) keeps every bound, so a deadline of an unexpected type is never skipped.
    $hasDeadline = ($null -ne $ThermalState) -and ($null -ne $deadline); $dlLeftSec = [long]::MaxValue
    if ($null -ne $ThermalState) {
        $el = Get-ThermalElapsedSec $ThermalState -Ceiling
        $wait = [int][Math]::Max(0, [Math]::Min($wait, $ThermalWaitCapSec - $el))
        # adversary-ad551b0e.json A1: nor past -DeadlineUtc. The poll / busy sleeps are cut to the WHOLE seconds left before it, so a re-probe can start with under a second left (a 0 s sleep)
        # and its guards, its queue wait and its job then run past the deadline with the lease held. The wait is cut to the whole seconds left, read now, and less than one whole second
        # left admits no re-probe at all (the same typed skip the cap makes; the loop top then ends the batch DEADLINE).
        if ($hasDeadline) {
            $dlLeftSec = [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)
            $wait = [int][Math]::Max(0L, [Math]::Min([long]$wait, $dlLeftSec))
        }
    }
    $qArgs[$qArgs.IndexOf('-MaxWaitSec') + 1] = [string]$wait
    if ($null -ne $ThermalState -and ($dlLeftSec -lt 1 -or -not (Get-VenueThermalProbeBudget -CapSec $ThermalWaitCapSec -DispatchGraceSec $ThermalDispatchGraceSec -ElapsedSec $el -SlowestReprobeSec $ThermalState.slowProbeSec -WantSleepSec $ThermalPollSec).mayDispatchNow)) {
        return [pscustomobject]@{ expiredBeforeDispatch = $true }
    }
    # r5 pass 1 A2: the probe's output is CAPTURED, not redirected to the file: a `*>` file redirect opens (creates) the file after the admission above, and that open can stall on a share (a
    # UNC RunDir), buying a probe past the deadline. Nothing but the process start follows the admission; the file is written (still the probe's evidence) after it returns.
    # r5 pass 3 (adversary r5 pass 2 A2): the wait's END is fixed HERE, on this clock, at the dispatch: the child counts -MaxWaitSec from its own start, after the process start,
    # so the allowance passed as a duration was overrun by that startup. Wait-VenueQuiet ends every wait (the queue gate's included) by -WaitUntilUtc too.
    # r8 (adversary-f52a32d6.json A1): counted from the instant read before the cuts. r9 (Grok G14): as the wait less the MONOTONIC time spent since that instant, floored at 0,
    # added to the wall clock read here. The wall clock is read first and the Stopwatch after it (PowerShell evaluates the target before the argument), so a pause between
    # the two only ends the wait sooner.
    $qArgs += @('-WaitUntilUtc', [DateTime]::UtcNow.AddSeconds([Math]::Max(0.0, $wait - ([Diagnostics.Stopwatch]::GetTimestamp() - $dispatchTs) / [double][Diagnostics.Stopwatch]::Frequency)).ToString('o'))
    # r9b (adversary-74e14dda.json A1): and the same end on the MONOTONIC counter the child shares with this process (it runs on this host): a suspend after this point and a
    # step of the wall clock during it moved the -WaitUntilUtc instant and the child's own -MaxWaitSec, but they cannot move this one.
    $qArgs += @('-WaitUntilTs', [string]($dispatchTs + [long]($wait * [double][Diagnostics.Stopwatch]::Frequency)))
    # BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1 r6 (adversary-bc0614c0.json A1): the admission above read -DeadlineUtc once, and the argument building, the stopwatch reads and the
    # descheduling between it and the process start are not bounded by it (a 2 s stall let a re-probe start after the deadline, and Wait-VenueQuiet's first-probe exemption then submitted
    # a remote job). So the deadline is read AGAIN here, on its own clock reading, the last statement before the process start (as the cap's check reads its own clock), and the same
    # instant goes to the child as -HardCutoffUtc, which has no first-probe exemption. Under a whole second left nothing starts: the typed skip, on the reading already taken.
    # r7 (adversary-8e715b8d.json A2): and the same instant on the MONOTONIC counter the child shares (-HardCutoffTs), so a wall clock stepped back during the child's startup cannot un-expire
    # it. The counter is read BEFORE the wall clock, so a pause between the two only makes the instant earlier.
    # r9 (hosted CI, preflight_r10 lint): the counter instant is built without a [Math]::Max on an integer first operand: the clamped seconds left are a double, the ticks a long, and
    # an instant below 1 is raised to 1 by a plain comparison (the child reads 0 or less as "no counter cutoff").
    if ($hasDeadline) {
        $qArgs += @('-HardCutoffUtc', $deadline.ToString('o'))
        $hcTs = [Diagnostics.Stopwatch]::GetTimestamp(); $hcLeftSec = ($deadline - [DateTime]::UtcNow).TotalSeconds
        $hcEndTs = $hcTs + [long]([Math]::Max(-1.0, [Math]::Min(31536000.0, $hcLeftSec)) * [double][Diagnostics.Stopwatch]::Frequency); if ($hcEndTs -lt 1L) { $hcEndTs = 1L }
        $qArgs += @('-HardCutoffTs', [string]$hcEndTs)
    }
    $startTs = [Diagnostics.Stopwatch]::GetTimestamp()   # r4 pass 2 (adversary A1): the probe's dispatch, the latest instant provably before its agent jobs (the idle anchor)
    # BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-2 r2 (adversary-0ef116c9.json A3, the dispatch-time sibling of sol r1 B1): the cap admission above read the thermal clock BEFORE the argument
    # building, and a hold there (elapsed 9 on cap 10 at the admission, 12 at the launch) launched a re-probe past the cap. The admission is asked again HERE on a fresh clock read
    # (the cap, the slowest re-probe and the dispatch grace), with the deadline below, the last statements before the process start (clock reads, no file or share).
    if ($null -ne $ThermalState) { $el = Get-ThermalElapsedSec $ThermalState -Ceiling }
    if ($null -ne $ThermalState -and -not (Get-VenueThermalProbeBudget -CapSec $ThermalWaitCapSec -DispatchGraceSec $ThermalDispatchGraceSec -ElapsedSec $el -SlowestReprobeSec $ThermalState.slowProbeSec -WantSleepSec $ThermalPollSec).mayDispatchNow) { return [pscustomobject]@{ expiredBeforeDispatch = $true } }
    if ($hasDeadline -and [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds) -lt 1) { return [pscustomobject]@{ expiredBeforeDispatch = $true } }
    $captured = @(& $pwshExe @qArgs *>&1 | ForEach-Object { [string]$_ })
    # r6 (adversary r5 A2): the child's result is observed HERE: this is the instant of its reading, taken before the evidence write and the parse below (either can stall on a share,
    # and that time is part of the thermal wait, never left out of it)
    $code = $LASTEXITCODE; $endTs = [Diagnostics.Stopwatch]::GetTimestamp(); $endUtc = [DateTime]::UtcNow
    if ($script:QuietGatePin) { $script:QuietGatePin.Dispose(); $script:QuietGatePin = $null }   # (r10, pass 13 A2: the probe has returned; its gate log name is free again)
    # r6 (merge with #704 r7): the write guard is asked again right before the probe's evidence write, as before every -RunDir write
    if (Test-RunDirWrite $out) { try { Set-Content -LiteralPath $out -Value $captured -Encoding utf8 } catch { L "QUIET_OUT_UNWRITABLE path=$out reason=$($_.Exception.Message -replace '\s+', ' ')" } }
    $lines = $captured
    $v = $lines | Where-Object { $_ -match '^(QUIET|COOLDOWN_UNMET) mean=' } | Select-Object -Last 1
    $u = $lines | Where-Object { $_ -like 'VENUE_QUIET_UNKNOWN *' } | Select-Object -Last 1
    $ff = $lines | Where-Object { $_ -match '^FOREIGN_FLOOR ' } | Select-Object -Last 1
    $mean = $null; $reason = $null
    $verdict = switch ($code) {
        0 { if ($v) { ($v -split ' ')[0] } else { $reason = 'exit0-without-verdict'; 'VENUE_QUIET_UNKNOWN' } }
        2 { 'USAGE' }
        3 { 'GATE_BUSY' }
        4 { 'GATE_UNREADABLE' }
        5 { 'HOST_MISMATCH' }
        6 { $reason = $(if ($u -and $u -match '\breason=(\S+)') { $Matches[1] } else { 'exit6' }); 'VENUE_QUIET_UNKNOWN' }
        default { $reason = "undocumented-exit-$code"; 'VENUE_QUIET_UNKNOWN' }
    }
    if ($v -and $v -match '\bmean=([0-9.]+)%') { $mean = [double]$Matches[1] }
    # item 10: the probe's own reading of the agent's heavy-slot feed (its "tele heat" line): the reading the thermal gate polls
    $ht = ConvertFrom-VenueProbeHeatLine -Lines $lines
    [pscustomobject]@{ verdict = $verdict; code = $code; mean = $mean; reason = $reason; foreignFloor = [bool]$ff; foreignFloorLine = [string]$ff; heat = $ht.heat; heatText = $ht.text
        thresholdsSource = $ht.thresholdsSource; heatReason = $ht.reason
        heatMeanC = $(if ($ht.PSObject.Properties['meanC']) { $ht.meanC } else { $null }); heatThrottled = $(if ($ht.PSObject.Properties['throttled']) { $ht.throttled } else { $null })   # item 11: the numbers the unpaced-CPU start-heat ceiling is judged on
        endTs = $endTs; endUtc = $endUtc; startTs = $startTs; maxWaitSec = $wait }
}

function Get-OpenDispatchRefusal([string]$NotAfterUtc) {
    # r8 (Dot residual B2 on 9bbfaf75): THE one predicate the open's dispatch consults, at the dispatch site (Submit-AgentJob -Open: before its job file is written and again right
    # before um-run is called). $null = the open may be sent; else @{ reason; code; detail }, the batch's typed stop (the batch catch), and nothing is sent.
    # (a) a write refused ANYWHERE before it (the claim guard, a log line, leg-plan.json, the open's own job folder, asked here) turned the suppression on and stopped the claim
    #     keeper: no open follows it, whichever writer found it first.
    if (-not $script:RunOutputAliased) { $null = Test-RunDirWrite $jobDir -Directory }
    if ($script:RunOutputAliased) { $hr = Get-HitRefusal $script:suppressionHit; return [pscustomobject]@{ reason = $hr[0]; code = 2; detail = "a write into -RunDir was refused before the open was sent: $($hr[2])" } }
    # (b) the claim bounds the admission: the agent may admit the open until its notAfterUtc. An admission that could come after the claim's last good expiry is refused unless the
    #     keeper is renewing it on schedule (live, not lost, no renewal failed: none due yet, or the last one RENEWED; -ClaimRenewSec is at most half the TTL, so one is due first).
    #     Get-VenueClaimKeeperLoss asked AT the open's notAfterUtc: $null = the claim's last good expiry is later than any admission.
    #     r8 pass 2 (adversary r8 A2): on schedule also means the last good expiry is more than one -ClaimRenewSec away NOW, so a claim already expired (a first renewal stalled, a
    #     RENEWED long ago) or about to (an overdue keeper) never vouches for the open.
    $s = $claimKeeper.state
    $atLatest = Get-VenueClaimKeeperLoss -Keeper $claimKeeper -ClaimExpiresUtc $claim.expiresUtc -NowUtc $NotAfterUtc
    if ($null -eq $atLatest) { return $null }
    $now = [DateTime]::UtcNow
    $withinRenew = Get-VenueClaimKeeperLoss -Keeper $claimKeeper -ClaimExpiresUtc $claim.expiresUtc -NowUtc $now.AddSeconds($ClaimRenewSec)
    $renewing = $script:keeperLive -and -not $s.lost -and [int]$s.errors -eq 0 -and ([int]$s.runs -eq 0 -or [string]$s.last -ceq 'RENEWED') -and $null -eq $withinRenew
    if ($renewing) { return $null }
    $lostNow = Get-VenueClaimKeeperLoss -Keeper $claimKeeper -ClaimExpiresUtc $claim.expiresUtc -NowUtc $now
    [pscustomobject]@{ reason = $(if ($lostNow) { 'CLAIM_LOST' } else { 'OPEN_OUTLIVES_CLAIM' }); code = 9; detail = "the open may be admitted until its notAfterUtc=$NotAfterUtc, when the claim is lost unless renewed ($($atLatest.detail)), and the keeper is not renewing it on schedule (live=$([bool]$script:keeperLive) runs=$($s.runs) renewSec=$ClaimRenewSec$(if ($lostNow) { "; lost now: $($lostNow.detail)" } elseif ($withinRenew) { '; the last good expiry is within one renewal interval' }))" }
}

function Submit-AgentJob([string]$JobId, [string]$Body, [int]$TimeoutSec, [int]$WaitSec, [string]$NotAfterUtc = '', [switch]$Open) {
    # r8 (Dot residual B2): the open asks Get-OpenDispatchRefusal before its job file is written (r7 pass 3: its job folder refused) and again right before um-run (below). A refusal
    # sends nothing: the batch ends in its typed stop (the batch catch), the claim is released, and no cancel or close follows (um-run was never called for it).
    if ($Open) { $script:openRefusal = Get-OpenDispatchRefusal $NotAfterUtc; if ($script:openRefusal) { throw "the open was refused at its dispatch: $($script:openRefusal.detail)" } }
    # One job through um-run.ps1 (the only writer to a venue share). RECEIPT | RETRACTED | UNRESOLVED | ERROR; a thrown RETRACTED / UNRESOLVED is data here.
    # r4: -NotAfterUtc (the open only) goes to um-run.ps1 -NotAfterUtc, meta.json notAfterUtc: the agent takes no lease for the job past it.
    # r16 (sol r15 B1): JOB_WRITE_FAILED = the job file was never complete here (no job folder, the create or the write failed), so um-run.ps1 was never called and
    # nothing reached the agent. Every other outcome follows the call, which $script:umRunCalled records first.
    $bound = @{}
    if ($NotAfterUtc) { $bound.NotAfterUtc = $NotAfterUtc }
    try {
        # r7: the job folder under -RunDir is asked about like every other destination (a refusal makes the TEMP redirect in a batch); with the writes suppressed only the redirect is used
        if (-not $script:RunOutputAliased) { $null = Test-RunDirWrite $jobDir -Directory }
        if ($script:RunOutputAliased -and -not ($script:outputRedirect -and $script:outputRedirect.state -ceq 'MADE' -and $jobDir -ceq $script:outputRedirect.path)) { $script:jobDir = $null }
        if (-not $jobDir) { throw 'no job folder: the output redirect could not be made' }
        $f = Join-Path $jobDir "$JobId.job.ps1"
        # adversary r14 A1, A2: the job file is created NEW (a file already at its name, a link prepared there included, is refused, never truncated), and a write that fails is
        # this job's outcome, not a throw out of the finally's close (which would skip the keeper stop, the claim release and the receipt)
        $fs = [IO.File]::Open($f, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
        try { $jb = [Text.Encoding]::ASCII.GetBytes($Body + "`r`n"); $fs.Write($jb, 0, $jb.Length) } finally { $fs.Dispose() }
    } catch {
        return [pscustomobject]@{ outcome = 'JOB_WRITE_FAILED'; result = $null; message = "the job file for $JobId could not be written ($($_.Exception.Message -replace '\s+', ' ')): um-run was not called" }
    }
    # r8: the dispatch itself. A refusal found since the ask above (by nothing on this thread today) still sends nothing; the job file stays here, never handed to um-run.
    if ($Open) { $script:openRefusal = Get-OpenDispatchRefusal $NotAfterUtc; if ($script:openRefusal) { throw "the open was refused at its dispatch: $($script:openRefusal.detail)" } }
    try {
        $script:umRunCalled[$JobId] = $true
        $o = @(& $UmRunScript -ScriptPath $f -JobId $JobId -AgentShare $AgentShare -TimeoutSec $TimeoutSec -MaxQueueWaitSec $WaitSec -MaxClaimedWaitSec 300 -MaxAdmissionWaitSec $WaitSec @bound 6>$null)
        [pscustomobject]@{ outcome = 'RECEIPT'; result = $(if ($o.Count -gt 0) { $o[-1] } else { $null }); message = $null }
    } catch {
        $m = [string]$_.Exception.Message
        [pscustomobject]@{ outcome = $(if ($m -match '^RETRACTED:') { 'RETRACTED' } elseif ($m -match '^UNRESOLVED:') { 'UNRESOLVED' } else { 'ERROR' }); result = $null; message = ($m -replace '\s+', ' ') }
    }
}

function Get-LeaseEndUtc($Result) {
    # When the batch lease ends, on THIS clock: the agent's own until= minus its own endedUtc (one clock, no skew), added to now (when the result was read,
    # which is no earlier than when the job ended). $null when the result carries no batch lease.
    try {
        $lb = (Get-AdmissionLeaseBatch $Result).value   # r5 (adversary r4 pass 3 A1): one object or none, never an array's enumerated until=
        if ($null -eq $lb -or $null -eq $lb.untilEpoch -or -not $Result.endedUtc) { return $null }
        # PowerShell 7 ConvertFrom-Json hands a "...Z" string back as a DateTime of Kind Utc; [string] drops the Kind and Parse then assumes THIS host's offset
        # (a Central host put every lease end 5 h early). A DateTime converts by its Kind (Unspecified is read as UTC, like the string with no zone); a string
        # is read as UTC unless it names an offset.
        $er = $Result.endedUtc
        $edt = $null
        if ($er -is [DateTime]) { $edt = $(if ($er.Kind -eq [DateTimeKind]::Unspecified) { [DateTime]::SpecifyKind($er, [DateTimeKind]::Utc) } else { $er.ToUniversalTime() }) }
        elseif ($er -is [DateTimeOffset]) { $edt = $er.UtcDateTime }
        else {
            $o = [DateTimeOffset]::MinValue
            if ([DateTimeOffset]::TryParse([string]$er, [Globalization.CultureInfo]::InvariantCulture, ([Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal), [ref]$o)) { $edt = $o.UtcDateTime }
        }
        if ($null -eq $edt) { return $null }
        $ended = [DateTimeOffset]::new($edt).ToUnixTimeMilliseconds() / 1000.0
        [DateTime]::UtcNow.AddSeconds([double]$lb.untilEpoch - $ended)
    } catch { $null }
}

function ConvertTo-AgentUtc($Value) {
    # LEASE-BATCH-IDLE-END-UNSEEN-1 r2 (adversary r2 A2): an agent stamp as a UTC DateTime, read by what ConvertFrom-Json handed back (Get-LeaseEndUtc's rule): a DateTime by its
    # Kind (Unspecified read as UTC, like a zone-less string), a DateTimeOffset by its offset, a string as UTC unless it names an offset. $null when it is none of these or unreadable.
    if ($Value -is [DateTime]) { if ($Value.Kind -eq [DateTimeKind]::Unspecified) { return [DateTime]::SpecifyKind($Value, [DateTimeKind]::Utc) }; return $Value.ToUniversalTime() }
    if ($Value -is [DateTimeOffset]) { return $Value.UtcDateTime }
    if ($Value -isnot [string]) { return $null }
    $o = [DateTimeOffset]::MinValue
    if ([DateTimeOffset]::TryParse($Value, [Globalization.CultureInfo]::InvariantCulture, ([Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal), [ref]$o)) { return $o.UtcDateTime }
    $null
}

function Get-AgentLeaseBatchIdleSec([string]$AgentScript) {
    # r3 (Grok G1 on #817): the agent's idle bound for a parked batch lease, LeaseBatchIdleSec, as the agent script's own param block declares it (AST; the same script the open's
    # liveness read-back lifts its functions from). $null when the script, the parameter or a positive integer default cannot be read: the caller then runs nothing on the lease.
    try {
        $ast = [System.Management.Automation.Language.Parser]::ParseFile($AgentScript, [ref]$null, [ref]$null)
        if ($null -eq $ast.ParamBlock) { return $null }
        $p = @($ast.ParamBlock.Parameters | Where-Object { [string]::Equals($_.Name.VariablePath.UserPath, 'LeaseBatchIdleSec', [StringComparison]::OrdinalIgnoreCase) })
        if ($p.Count -ne 1 -or $p[0].DefaultValue -isnot [System.Management.Automation.Language.ConstantExpressionAst]) { return $null }
        $v = $p[0].DefaultValue.Value
        if ($v -is [int] -and $v -gt 0) { return [int]$v }
    } catch { }
    $null
}

function Get-IdleAllowanceSec {
    # r3 pass 2 (adversary A1): what is left of the no-job time the agent allows ($probeIdleCap: its idle bound less -ProbeIdleMarginSec) since the last agent job this runner saw
    # end under the lease ($idleAnchorTs, monotonic: the open, a leg, a probe that measured). A busy-gate probe ran no job and moves nothing, so its retries share one allowance.
    if ($null -eq $idleAnchorTs) { return [int]::MaxValue }
    [int][Math]::Floor($probeIdleCap - ([Diagnostics.Stopwatch]::GetTimestamp() - $idleAnchorTs) / [double][Diagnostics.Stopwatch]::Frequency)
}

function Get-LeaseAgentEnd([string]$Token, [string]$LeaseId) {
    # LEASE-BATCH-IDLE-END-UNSEEN-1: the agent releases a parked batch lease after LeaseBatchIdleSec (300 s) with no job (ultra-magnus-agent.ps1 Update-LeaseBatchHold) and writes its
    # receipt line (endReason=idle) at once. A quiet probe that waits in Wait-VenueQuiet's queue gate submits no job for that long, so the lease can end under the wait while the runner
    # keeps counting its room. Read BY NAME (logs\lease-batch-<token>.jsonl).
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1: the agent ends a parked lease for other reasons too, and writes the same line at once (Close-LeaseBatch): a GATED job of another batch
    # reached its inbox (endReason other-job, Sync-LeaseBatchForJob), or demoted, lease-ended, remaining-short, superseded, close-queued, mode-*, job-not-completed, agent-exit.
    # Only idle was read, so an other-job end went unseen: the foreign job's running\ marker read GATE_BUSY, the idle allowance was spent, and the batch re-probed every ~2 s until
    # LEASE_REMAINING_SHORT (batch 1 of CPU-GOAL-WATCH-BENCH 2026-12-15: 410 retries, charged 2391 s for a 130 s agent hold). Returns the agent's record for THIS token and leaseId
    # when it is FOUND and its endReason is a non-empty scalar string, else $null (absent, unreadable, or an endReason that is not one string: an unreadable share is no evidence,
    # so nothing ends, and the leg's own admission still types a lost lease after it runs). Get-LeaseAgentEndClass names the end.
    # r4 (sol r3b A3): every line for this token and lease (-All), in file order: the FIRST one Test-LeaseAgentEndUsable accepts answers, so a line it rejects never hides a
    # later genuine release
    if ([string]::IsNullOrWhiteSpace($LeaseId)) { return $null }
    $ar = Read-VenueLeaseBatchReceipt -AgentShare $AgentShare -Token $Token -LeaseId $LeaseId -All
    # adversary-3bfddea5.json A6: the instant this runner READ the receipt (the clamp's upper bound). adversary-dbbb696e.json A3: the reader's own stamp, taken when the share
    # read returned and before any line was parsed; now only when the reader gave none
    $script:agentEndReadUtc = $(if ($ar.readUtc -is [DateTime]) { $ar.readUtc } else { [DateTime]::UtcNow })
    if ($ar.state -cne 'FOUND') { return $null }
    foreach ($c in @($ar.records)) { $u = Test-LeaseAgentEndUsable $c.record ([string]$c.line) $Token; if ($null -ne $u) { return $u } }
    $null
}

function Get-JsonRawStringMember([string]$Line, [string]$Name) {
    # r4 (sol r3b A1): one top-level member of a JSON object line exactly as its text holds it, when it is a JSON string: ConvertFrom-Json turns a date-shaped string into a
    # DateTime ("2026-12-15T08:45:00+00:99" and "/Date(1797318360000)/" both became 07:06Z), so an agent stamp is read from the text, never from that coercion. The name is
    # matched ignoring case, as PowerShell's member access is (a line naming a member twice in any case is already no record: Test-VenueJsonMemberNamedTwice). $null when the
    # line is not one JSON object, has no such member, or the member is not a string.
    $doc = $null
    try {
        $opt = [System.Text.Json.JsonDocumentOptions]::new()
        $opt.MaxDepth = 1024; $opt.AllowTrailingCommas = $true; $opt.CommentHandling = [System.Text.Json.JsonCommentHandling]::Skip
        $doc = [System.Text.Json.JsonDocument]::Parse($Line, $opt)
        if ($doc.RootElement.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { return $null }
        foreach ($p in $doc.RootElement.EnumerateObject()) {
            if ([string]::Equals($p.Name, $Name, [StringComparison]::OrdinalIgnoreCase)) { if ($p.Value.ValueKind -eq [System.Text.Json.JsonValueKind]::String) { return $p.Value.GetString() }; return $null }
        }
        $null
    } catch { $null } finally { if ($null -ne $doc) { $doc.Dispose() } }
}

function Test-LeaseAgentEndUsable($Rec, [string]$Line, [string]$Token) {
    # r4 (sol r3b A3): Get-LeaseAgentEnd's checks of ONE receipt line, applied inside its scan. Returns the record (its endedUtc replaced by the raw string of the line, sol r3b
    # A1: Get-JsonRawStringMember) when it is evidence of an agent end, else $null.
    # exact scalar only (adversary A2: a one-element array casts to 'idle'); the line is one JSON object for this token and lease id, both ordinal (Read-VenueLeaseBatchReceipt)
    if ($Rec.endReason -isnot [string] -or [string]::IsNullOrWhiteSpace([string]$Rec.endReason)) { return $null }
    $Rec | Add-Member -NotePropertyName endedUtc -NotePropertyValue (Get-JsonRawStringMember $Line 'endedUtc') -Force
    # r16 (adversary-282ba562.json A6): an idle line is judged as the writer writes it, never returned ahead of the checks below. The scan (-All) returned "idle" with why
    # "job=foreign-a", releaseRc "not-needed" beside "still-running" and held "1:0" before any check, so it hid the genuine line after it and fed the idle churn stop. The
    # agent writes idle from Update-LeaseBatchHold alone, through the same Write-LeaseBatchReceipt as every other reason (schema, opener, holder, stop fields), with why
    # "no job for <[int] idle>s > <LeaseBatchIdleSec>s". Only a bare line with neither schema nor why (no agent field to judge: read as before this card) skips the why
    $idleEnd = [string]::Equals([string]$Rec.endReason, 'idle', [StringComparison]::Ordinal)
    $hasSchema = $null -ne $Rec.PSObject.Properties['schema']
    # r2 (adversary-410115c1.json A2): any other end is the agent's own receipt only, the schema its Write-LeaseBatchReceipt writes (ultra-magnus-agent.ps1), an exact scalar
    # r16 A6: and an idle line that names a schema names that one
    # r17 (adversary-c40b4f9e.json A2): Write-LeaseBatchReceipt has written the schema in every line since the receipt's first commit (14516205f), so only a BARE idle line
    # (no why, no whyB64 or published field, no opener, label or stop text: nothing the writer adds) is read without one. An idle line that keeps the writer's why, opener,
    # label and stop fields and drops only the schema is no writer's line, and never outranks the genuine line after it (nor feeds the idle churn stop)
    $p17 = $Rec.PSObject.Properties
    $idleBare = $idleEnd -and -not $hasSchema -and -not (Test-AgentWhyExact $Rec) -and $null -eq $p17['why'] -and $null -eq $p17['openedBy'] -and $null -eq $p17['label'] -and
        $null -eq $p17['releaseRc'] -and $null -eq $p17['wrapperRc']
    # r17 pass 35 (adversary-543f86fd.json A2): and BARE is a closed set, not a list of what it lacks: every member is one of token, leaseId, endReason, endedUtc and
    # heldSec (the earliest reader's lines). slot, held, renews or any other member the writer adds makes it a writer's line, which names the schema
    if ($idleBare) { foreach ($q17 in $p17) { if (@('token', 'leaseId', 'endReason', 'endedUtc', 'heldSec') -notcontains $q17.Name) { $idleBare = $false } } }
    if (-not $idleBare -and -not ($Rec.schema -is [string] -and [string]::Equals([string]$Rec.schema, 'mlv-agent-lease-batch.v1', [StringComparison]::Ordinal))) { return $null }
    # r13 (adversary-d7eb13ed.json A3): the lease id and its opener agree as the writer makes them, for every reason below. Start-QuietLeaseRequest names the lease
    # "<job id>.<12 lower-case hex>" ($JobId and a guid's 'N' text) for the job that requested it, and Open-LeaseBatch records that same job as the batch's openedBy, a job
    # of THIS batch (Get-LeaseBatchToken of it is the batch's token). Write-LeaseBatchReceipt prints both through the same '?' rule, so the line's two texts agree as the
    # agent's did. An openedBy that is not one JSON string, is no inbox job id (Get-AgentReceiptJobId), names a job of another batch or of none, or is not the job the
    # line's leaseId names, is no writer's line. A line with no openedBy names no opener to contradict (the lease id itself is the runner's: Read-VenueLeaseBatchReceipt)
    if ($null -ne $Rec.PSObject.Properties['openedBy']) {
        $ob = Get-JsonRawStringMember $Line 'openedBy'
        $lid = Get-JsonRawStringMember $Line 'leaseId'
        if ($null -eq $ob -or $null -eq $lid -or $null -eq (Get-AgentReceiptJobId ('job=' + $ob) '' $false) -or -not (Test-AgentOwnBatchJobId $ob $Token) -or
            $lid -cnotmatch ('\A' + [regex]::Escape($ob) + '\.[0-9a-f]{12}\z')) { return $null }
    }
    # r14 (adversary-54846d56.json A2): and its paired stop fields agree as the writer pairs them, for every reason below (slot with held, releaseRc with wrapperRc:
    # Test-AgentReceiptStopFieldsPaired). "slot=1 held=0:123" or "not-needed" beside "still-running" typed the lease ahead of the genuine line after it, and the slot
    # variant also recorded a confirmed release that moved the lease's end
    if (-not (Test-AgentReceiptStopFieldsPaired $Rec $Line)) { return $null }
    # r4 (sol r3b A2/A4): the agent's reasons are short tokens (other-job, closed, demoted, mode-<mode>, ...); one with a space, a line break or another character none of
    # them has is no evidence
    # r9 (adversary-80378a1c.json A1): but a mode end keeps the mode's spelling, which may hold the writer's '?' or a control character (Test-AgentModeEndReason)
    if ($Rec.endReason -cnotmatch '\A[A-Za-z0-9][A-Za-z0-9._-]*\z' -and -not (Test-AgentModeEndReason $Rec.endReason)) { return $null }
    # r10 (adversary-a4e9ab76.json A2): the writer publishes its exact why, its job patterns, their culture and its regex runtime TOGETHER (Write-LeaseBatchReceipt), and
    # an agent that predates them publishes none: a line with some of them and not the others is no agent's (Test-AgentReceiptFieldsWhole)
    # r10 (adversary-eadb2531.json A3): and each of them is a value the writer writes (strings it can produce), whatever the reason: a present field with null, [], false
    # or an object is no writer's line even for a reason whose why names no job
    if (-not (Test-AgentReceiptFieldsWhole $Rec $Line)) { return $null }
    # r16 (adversary-282ba562.json A5): Write-LeaseBatchReceipt has written openedBy in every line since the receipt's first commit (14516205f), so a line of today's agent
    # (the published fields, whole: Test-AgentWhyExact) with no openedBy member is no writer's line. Deleting it skipped the opener rule above and the opened batch's holder
    # rule (Test-AgentReceiptStopFieldsPaired), and slot and held null with releaseRc "0" read as a confirmed release that lowered the lease's end
    if ((Test-AgentWhyExact $Rec) -and $null -eq $Rec.PSObject.Properties['openedBy']) { return $null }
    # r16 (adversary-282ba562.json A1): and the line's label is the lease's, which is the agent's one constant label ($script:QuietLeaseLabel, Get-AgentQuietLeaseLabel):
    # Write-LeaseBatchReceipt prints $l.label, and Start-QuietLeaseRequest gives every lease that label. A line naming another label (or null) is no writer's line
    if ($null -ne $Rec.PSObject.Properties['label'] -and -not [string]::Equals((Get-JsonRawStringMember $Line 'label'), (Get-AgentQuietLeaseLabel), [StringComparison]::Ordinal)) { return $null }
    # r16 pass 33 (adversary-09c35318.json A2): a line of today's agent carries its label and both Stop-QuietLease texts: Write-LeaseBatchReceipt writes label and the
    # releaseRc / wrapperRc pair in every line, and every Close-LeaseBatch and Close-LeaseBatchAfterRelease passes it a stop. A current line with no label, or with both
    # stop fields absent or null, is no writer's line (an older agent's line, with none of the published fields, is read as before)
    if ((Test-AgentWhyExact $Rec) -and ($null -eq $Rec.PSObject.Properties['label'] -or $null -eq (Get-JsonRawStringMember $Line 'releaseRc') -or $null -eq (Get-JsonRawStringMember $Line 'wrapperRc'))) { return $null }
    # r16 pass 33 (adversary-09c35318.json A3): and its opener is a GATED job of the writing agent (Test-AgentGatedJobId: the patterns this line publishes, else the agent's
    # defaults): only a gated job reaches Open-LeaseBatch; a light or stage job takes the exempt branch and opens no batch
    # r17 (adversary-c40b4f9e.json A1): a CONTRADICTION refuses, never an unknown. The opener is a consistency check on a line whose reason is judged below, so it refuses
    # only an opener the writing agent provably did not gate: a close job, or one Test-AgentLightJobId classes light ($true). When that class cannot be read here ($null: a
    # writer on another regex runtime with a non-ASCII pattern, a culture whose ASCII casing differs), the opener names no contradiction and the line's own reason answers
    # (a genuine idle, closed or agent-exit line of such an agent is evidence). A reason that names a job still needs that job classified gated (Test-AgentGatedJobId)
    if ($null -ne $Rec.PSObject.Properties['openedBy']) {
        $ob17 = Get-JsonRawStringMember $Line 'openedBy'
        if ((Test-AgentCloseJobId $ob17) -or $true -eq (Test-AgentLightJobId $ob17 $Rec $Line)) { return $null }
    }
    # r6 pass 13 (adversary-bd83d992.json A1, A2): the why every check below reads, exact (Get-AgentReceiptWhy: the agent's lossless whyB64 when it wrote one, else the line's
    # why string as its text holds it); a why that is not one JSON string, or a whyB64 that does not decode to it, is no evidence
    $wr = Get-AgentReceiptWhy $Rec $Line
    if (-not $wr.ok) { return $null }
    if ($idleEnd) {
        # r16 A6: the idle why Update-LeaseBatchHold writes: the [int] of an idle time ABOVE the bound (so at least the bound once rounded) and the bound, the agent's
        # -LeaseBatchIdleSec in its ValidateRange(10, 1800) (Test-AgentWhyText). A bare legacy line (no schema, no why) is read as before this card
        if (-not $hasSchema -and $null -eq $Rec.PSObject.Properties['why']) { return $Rec }
        if (-not (Test-AgentWhyText $wr.why 'no job for (?<int_idle>[0-9]+)s > (?<int_bound>[0-9]+)s')) { return $null }
        # r16 pass 33 (adversary-09c35318.json A4): and the bound is the one this lease's agent published (admission.leaseBatch.idleSec, the same LeaseBatchIdleSec the
        # why prints), which the runner records at the open ($script:leaseIdleBoundSec, per batch). Unknown (no published bound read): the range above only
        if ($null -ne $script:leaseIdleBoundSec -and -not [string]::Equals(([regex]::Match([string]$wr.why, 's > ([0-9]+)s\z')).Groups[1].Value, ([int]$script:leaseIdleBoundSec).ToString([Globalization.CultureInfo]::InvariantCulture), [StringComparison]::Ordinal)) { return $null }
        return $Rec
    }
    if ([string]::Equals([string]$Rec.endReason, 'other-job', [StringComparison]::Ordinal)) {
        # r3 (adversary-96f443ea.json A5) and r4 (sol r3b A2): the agent writes other-job with why exactly "job=<inbox job id>" (Sync-LeaseBatchForJob; Write-LeaseBatchReceipt
        # turns any byte outside printable ASCII into '?', and a job id is a file name, so it has no space), only for a GATED job whose batch token is NOT this one (Get-LeaseBatchToken
        # -cne: the id's "-lb<12 hex>" ending) and never for any batch's close job (Test-LeaseBatchCloseJobId returns before it). A why that is not that one string (padded, null,
        # an array, empty, spaced), names a job of THIS batch, or names a close job is a contradiction the writer cannot produce: no evidence, nothing ends
        # adversary-2db2556b.json A1, adversary-dbbb696e.json A1/A9: the id is an inbox file's base name, so it may hold spaces anywhere ("mix42 ba", "mix42 "), but never a
        # character no file name has (\ / : * " < > |; '?' stays: the writer prints any non-ASCII byte as '?').
        # r5 (adversary-1af4fe24.json A1-A3): the id is judged by the AGENT's own rules on the LITERAL id, never a trimmed one. The agent's id is $Job.BaseName less '.job'
        # (Invoke-QueuedJob), untrimmed, and Get-LeaseBatchToken / Test-LeaseBatchCloseJobId read it as it is, so "leg-lb<this token> " (a space before .job.ps1) and
        # " lease-batch-close-c-lb<other>" are ordinary gated jobs of no batch and end the lease as other-job (A1). Its characters are any a file name may hold: the writer's
        # ConvertTo-Json escapes U+0085, U+2028 and U+2029 (and a control character) as ASCII \u text, so its '?' replacement leaves them and the JSON read hands them back;
        # only C0 controls and \ / : * " < > | are refused (A2). It is never empty (Sync-LeaseBatchForJob's -JobId is Mandatory: an empty id fails at binding; an id of spaces
        # binds), and "<id>.job.ps1" fits one file name component (255 UTF-16 units on NTFS, as Get-MaxNameComponent reads it: the id is at most 247; the writer's '?' for a
        # non-ASCII unit keeps the length) (A3): Get-AgentReceiptJobId. r5 (adversary-dcf55b69.json A2): nor a light or stage job (Test-AgentLightJobId)
        $jid = Get-AgentReceiptJobId $wr.why '' ([bool]$wr.exact)   # r6 pass 13: the exact why (r7 pass 15 A5: a '?' in an exact id is no file name)
        # r6 (adversary-18da6038.json A2): gated as the WRITING agent classifies it (Test-AgentGatedJobId: the patterns it published in this line, else its defaults)
        if ($null -eq $jid -or (Test-AgentOwnBatchJobId $jid $Token) -or -not (Test-AgentGatedJobId $jid $Rec $Line)) { return $null }
        return $Rec
    }
    # r5 (adversary-dcf55b69.json A2 and its class): every reason the agent writes for ONE job it classified agrees with that classification (Sync-LeaseBatchForJob,
    # Use-LeaseBatchForJob), or the line is no evidence and the scan goes on to the next one. closed: only the close job of THIS batch (a close job of another token
    # returns without ending anything). mode-<mode>: "job=<id>" of a gated job (a close, light or stage job returns before the mode check). close-queued: "job=<id> found
    # its batch's close job queued; not reused" for a job of THIS batch (Use-LeaseBatchForJob runs it after the token check). other-job (above): a gated job of no batch,
    # another batch, never a light or stage job (Get-GateExemptClass returns first).
    # r6 (adversary-18da6038.json A3, A4 and their class): the agent's reasons are a CLOSED set, the ones its Close-LeaseBatch and Close-LeaseBatchAfterRelease calls pass
    # (ultra-magnus-agent.ps1), and a why that names a job names the job the agent names there. A reason outside the set (mode-lease, mode-exclusive, MODE-STATUS,
    # job-stopped-idle, DEMOTED, ...) or a why the writer cannot produce for it is no evidence:
    #   closed           "job=<this batch's close job>" (Sync-LeaseBatchForJob)
    #   mode-<status>    "job=<gated job>" (Sync-LeaseBatchForJob writes mode-<mode> only for a mode -ne "lease", and Resolve-HeavySlotMode returns lease or status; the
    #                    -HeavySlotMode ValidateSet takes status in any case, so the word's case is the agent's; the "mode-" prefix is its literal)
    #   close-queued     "job=<gated job of THIS batch> found its batch's close job queued; not reused" (Use-LeaseBatchForJob runs only in a gated job's lease wait, after
    #                    its token check: never a close, light or stage job)
    #   lease-ended, demoted, remaining-short    "job=<gated job of THIS batch> found ..." (Use-LeaseBatchForJob), or the hold's own text, which never begins "job="
    #                    (Update-LeaseBatchHold; Exit-HeavySlot's lease-ended)
    #   job-stopped-lease-lost, job-stopped-lease-end, job-stopped-demoted    "job=<gated job of THIS batch> <stop why>" (Invoke-QueuedJob stops only a job admitted on
    #                    this batch's lease: Get-LeaseBatchJobStop's three reasons)
    #   superseded       "job=<gated batch job> took a fresh lease" (Open-LeaseBatch)
    #   job-not-completed, agent-exit    their own text, no job named
    # r6 pass 13 (adversary-bd83d992.json A2, A3): every why is the agent's OWN text for its reason, whole: the job part as above and the rest as the call site writes it
    # (a number is the agent's own [int] or [double] text). A why that is not one JSON string (null, false, an array, an object) is no evidence for any reason.
    #   lease-ended      "<state>: <why>" (Update-LeaseBatchHold; Update-QuietLeaseRequest's states other than active: exited, owner-mismatch, pending), Exit-HeavySlot's
    #                    "the batch job left without a normal end, or the wrapper exited", or "job=<id> found it <state>: <why>" (Use-LeaseBatchForJob)
    #   demoted          "<gap>s between successful renews > <stale>s", or "job=<id> found a <gap>s gap between successful renews > <stale>s"
    #   remaining-short  "<rem>s left < <min>s", or "job=<id> found <rem>s left < <min>s" (rem may be negative: Get-QuietLeaseRemainingSec floors)
    #   job-stopped-*    "job=<id> <Get-LeaseBatchJobStop why>": lease-lost "no active batch lease" or "lease wrapper pid=<pid> exited rc=<rc>"; lease-end "<rem>s left
    #                    before until=<until> (guard <n>s)"; demoted "<gap>s between successful renews > <stale>s"
    #   job-not-completed  Close-LeaseBatchAfterRelease's callers (cancel, close queued, not-after, queue expired, pre-launch) and Exit-HeavySlot's text
    #   agent-exit       "the agent is stopping"
    # r7 (adversary-453e83b8.json A2, A3 and their class): and every value in it is the agent's own: the close job's token is THIS batch's (Invoke-QueuedJob names the
    # admitted job's own batch, and only that batch's lease ends there), each number is the agent's [int], [long] or [double] text with the relation it was written under
    # (Test-AgentWhyText), and the not-after and pre-launch texts are the agent's closed set ($notAfterAdmitted's two phases; Confirm-HeavySlotHeldForLaunch's two reasons)
    $r = [string]$Rec.endReason
    $why = $wr.why
    # r7 pass 15 (adversary-12aebb2e.json A4): and each number is one the writer can produce: the renew gap is ConvertTo-RenewGapCeilingSec's (whole tenths of a second:
    # at most one decimal), the stale bound and the job guard are the agent's constants ($script:LeaseRenewStaleSec = 120, $script:LeaseBatchJobGuardSec = 10; pinned equal
    # to the agent's by test_venue_lease_batch.py); the remaining-time minimum is the launch parameter -LeaseBatchMinRemainingSec, within its ValidateRange(30, 2700)
    # (r7 pass 16 A1: Test-AgentWhyText).
    # adversary-12aebb2e.json A2: a free-text part (a stderr line, the owner check's text, the pre-launch why) is any text, line breaks included ([\s\S]*)
    $gapTail = '(?<double_gap>[0-9]+(?:\.[0-9])?)s between successful renews > (?<int_stale>120)s'
    $shortTail = '(?<int_rem>-?[0-9]+)s left < (?<int_min>-?[0-9]+)s'
    $ok = $false
    $ex = [bool]$wr.exact
    # r10 (adversary-a4e9ab76.json A1 and its siblings): a why that says the lease's WRAPPER had exited (lease-ended's and the pre-launch refusal's "exited: lease request
    # exited rc=...", job-stopped-lease-lost's "lease wrapper pid=<pid> exited rc=<rc>") is written only after Update-QuietLeaseRequest or Get-LeaseBatchJobStop saw
    # $Lease.proc.HasExited, which never turns back, and every release of a batch lease is Stop-QuietLease, which then makes no release call: its releaseRc is
    # "not-needed". The same why with any other releaseRc ("0" above all, which would read as a confirmed release) is no line the writer can produce
    $relNotNeeded = [string]::Equals((Get-JsonRawStringMember $Line 'releaseRc'), 'not-needed', [StringComparison]::Ordinal)
    # r10 (adversary-eadb2531.json A2): and the exit code such a why prints is the one this line publishes as wrapperRc: both are the same exited Process's ExitCode
    # (Update-QuietLeaseRequest's "rc=$($p.ExitCode)" or Get-LeaseBatchJobStop's, and Stop-QuietLease's [string]$p.ExitCode). The rc group of an exited why matches only
    # the line's own wrapperRc text ($wrcRx; nothing when wrapperRc is not one whole-number string), so "rc=5" beside wrapperRc "2" is no writer's line
    # r12 (adversary-aec1ca1c.json A1): and only the text the writer prints for an Int32 ExitCode ([string] of an [int]: Test-AgentNumberText int), never a lexical number:
    # "2147483648" (no Int32), "000" and "-0" (no [int] prints them) are no writer's wrapperRc, so the fixed lease-ended text, which has no rc group of its own, refuses them too
    $wrcText = Get-JsonRawStringMember $Line 'wrapperRc'
    $wrcRx = $(if ($null -ne $wrcText -and $wrcText -cmatch '\A-?[0-9]{1,10}\z' -and (Test-AgentNumberText $wrcText 'int')) { [regex]::Escape($wrcText) } else { '(?!)' })
    # r15 pass 31 (adversary-15247618.json A3 sibling): a renew start failure names the lease's own label (Start-HeavySlotCli prints its arguments, "lease renew --label
    # <$Lease.label>"), the label this line publishes (Write-LeaseBatchReceipt's label, the same '?' rule): "--label x" is no writer's text. No label, no such why
    # r16 (adversary-282ba562.json A1): and that label is the agent's one constant, never the line's own text taken on trust (Get-AgentLeaseLabelRx)
    $lblRx = Get-AgentLeaseLabelRx $Line
    if ($why -isnot [string]) { $ok = $false }
    elseif ([string]::Equals($r, 'closed', [StringComparison]::Ordinal)) {
        $jid = Get-AgentReceiptJobId $why '' $ex
        $ok = ($null -ne $jid -and (Test-AgentCloseJobId $jid) -and (Test-AgentOwnBatchJobId $jid $Token))
    } elseif (Test-AgentModeEndReason $r) {
        # r10 (adversary-eadb2531.json A4): a line with the published fields is an agent of r10, which writes the mode end literally ("mode-status": Resolve-HeavySlotMode
        # returns the literal mode for the mode file, and an explicit -HeavySlotMode in another spelling takes the status admission path and never parks a batch lease);
        # the file-driven spellings Test-AgentModeEndReason admits are an older agent's, which publishes none of the fields
        $jid = Get-AgentReceiptJobId $why '' $ex
        $ok = ($null -ne $jid -and (Test-AgentGatedJobId $jid $Rec $Line) -and (-not $ex -or [string]::Equals($r, 'mode-status', [StringComparison]::Ordinal)))
    } elseif ([string]::Equals($r, 'close-queued', [StringComparison]::Ordinal)) {
        $jid = Get-AgentReceiptJobId $why " found its batch's close job queued; not reused" $ex
        $ok = ($null -ne $jid -and (Test-AgentOwnBatchJobId $jid $Token) -and (Test-AgentGatedJobId $jid $Rec $Line))
    } elseif ([string]::Equals($r, 'lease-ended', [StringComparison]::Ordinal)) {
        # r7 (A3 sibling): each state's why as Update-QuietLeaseRequest writes it ("lease request exited rc=<int>[ after it was active]: <stderr line>", the owner check's
        # own text, "pending <int>s")
        # r8 (adversary-35b95289.json A3): only the states a BATCH lease can reach. A batch opens on an active lease (Open-LeaseBatch), and Update-QuietLeaseRequest sets
        # $Lease.active once and never clears it, so on a batch lease it answers active or exited, never pending; the owner check ran when the active line was read, before
        # admission, and a lease whose check failed is never admitted, so owner-mismatch cannot follow either. The exited why always carries " after it was active", and its
        # tail is the last non-blank stderr line ("`r?`n" split: no line feed in it; empty when stderr had none)
        $endedTail = "exited: lease request exited rc=(?<int_rc>$wrcRx) after it was active: [^\n]*"
        # r10 (adversary-a4e9ab76.json A1): an exited why only with releaseRc "not-needed" ($relNotNeeded)
        # r10 (adversary-eadb2531.json A2): Exit-HeavySlot's "the batch job left without a normal end, or the wrapper exited" is lease-ended only on its keep path, and
        # there only when $l.proc.HasExited (a live wrapper parks the lease instead): an exited wrapper too, so "not-needed" as well (job-not-completed's same text is the
        # no-keep path, where the wrapper may be alive: no such rule there)
        # r11 (adversary-e1b95135.json A4): and that fixed text, written only once HasExited held, carries the exited Process's numeric ExitCode as wrapperRc
        # (Stop-QuietLease): with "still-running" or no number it is no writer's line ($wrcRx is '(?!)' then, as the rc group of every other exited why)
        $ok = ($relNotNeeded -and (Test-AgentWhyText $why $endedTail)) -or
            ($relNotNeeded -and -not [string]::Equals($wrcRx, '(?!)', [StringComparison]::Ordinal) -and (Test-AgentWhyText $why 'the batch job left without a normal end, or the wrapper exited')) -or
            ($relNotNeeded -and (Test-AgentWhyOwnGatedJob $why ' found ' "it $endedTail" $Token $Rec $Line))
    } elseif ([string]::Equals($r, 'demoted', [StringComparison]::Ordinal)) {
        $ok = (Test-AgentWhyText $why $gapTail) -or (Test-AgentWhyOwnGatedJob $why ' found ' 'a (?<double_gap>[0-9]+(?:\.[0-9])?)s gap between successful renews > (?<int_stale>120)s' $Token $Rec $Line)
    } elseif ([string]::Equals($r, 'remaining-short', [StringComparison]::Ordinal)) {
        $ok = (Test-AgentWhyText $why $shortTail) -or (Test-AgentWhyOwnGatedJob $why ' found ' $shortTail $Token $Rec $Line)
    } elseif ([string]::Equals($r, 'job-stopped-lease-lost', [StringComparison]::Ordinal)) {
        # r10 (adversary-a4e9ab76.json A1 sibling): the wrapper-exited stop only with releaseRc "not-needed"
        $ok = (Test-AgentWhyOwnGatedJob $why ' ' 'no active batch lease' $Token $Rec $Line) -or
            ($relNotNeeded -and (Test-AgentWhyOwnGatedJob $why ' ' "lease wrapper pid=(?<int_pid>-?[0-9]+) exited rc=(?<int_rc>$wrcRx)" $Token $Rec $Line))
    } elseif ([string]::Equals($r, 'job-stopped-lease-end', [StringComparison]::Ordinal)) {
        # r8 (adversary-35b95289.json A4): the until= in the stop why is the lease's own until, the one this receipt line publishes as untilEpoch (Get-LeaseBatchJobStop and
        # Write-LeaseBatchReceipt both read $Lease.active.until of the batch's lease): the agent's [long] text of it (Get-AgentReceiptUntilText), else no evidence
        $ut = Get-AgentReceiptUntilText $Rec $Line
        $ok = ($null -ne $ut) -and (Test-AgentWhyOwnGatedJob $why ' ' ('(?<int_rem>-?[0-9]+)s left before until=(?<long_until>' + [regex]::Escape($ut) + ') \(guard (?<int_guard>10)s\)') $Token $Rec $Line)
    } elseif ([string]::Equals($r, 'job-stopped-demoted', [StringComparison]::Ordinal)) {
        $ok = Test-AgentWhyOwnGatedJob $why ' ' $gapTail $Token $Rec $Line
    } elseif ([string]::Equals($r, 'superseded', [StringComparison]::Ordinal)) {
        $jid = Get-AgentReceiptJobId $why ' took a fresh lease' $ex
        # r12 (adversary-a5272365.json A5): a job of THIS batch. The agent supersedes a parked lease only for a job that passed Sync-LeaseBatchForJob, which releases the
        # lease as other-job for a gated job of any other token (or none) before that job can request one, so "job=leg-lb<another token> took a fresh lease" is no writer's line
        $ok = ($null -ne $jid -and (Test-AgentOwnBatchJobId $jid $Token) -and (Test-AgentGatedJobId $jid $Rec $Line))
    } elseif ([string]::Equals($r, 'job-not-completed', [StringComparison]::Ordinal)) {
        # r8 (adversary-35b95289.json A3): the pre-launch why is one a BATCH lease's refusal writes. A batch lease is a quiet lease, so Confirm-HeavySlotHeldForLaunch hands
        # off to Confirm-QuietLeaseHeldForLaunch, whose only reason is holder-lost (busy is the unleased holder's), and the receipt is written only while $script:QuietLease
        # is the batch's lease, so "no admitted quiet lease" cannot reach it. Its whys: the wrapper's Update-QuietLeaseRequest state (exited only, as for lease-ended above),
        # "lease held=..." (unreachable: the admission's heavySlotHeld IS the lease's active.held, read from the same object), the renew call that did not complete
        # (Complete-HeavySlotCli: a timeout, or Start-HeavySlotCli's python / script / start failure) and the renew that did not return this lease's flag
        # r10 (adversary-a4e9ab76.json A1 sibling): the wrapper-exited refusal ($preExited) only with releaseRc "not-needed" (Invoke-QueuedJob's Stop-QuietLease of an
        # exited wrapper)
        $preExited = "pre-launch holder-lost: quiet lease wrapper pid=(?<int_pid>-?[0-9]+) exited: lease request exited rc=(?<int_rc>$wrcRx) after it was active: [^\n]*"
        $preTail = 'pre-launch holder-lost: (?:pre-launch lease renew: (?:did not return within (?<int_timeout>-?[0-9]+) s|python not found \([\s\S]*\)|heavy-slot\.py not found \([\s\S]*\)' +
            "|heavy-slot\.py lease renew --label $lblRx failed to start: [\s\S]*)" +
            "|pre-launch lease renew rc=(?<int_rc>-?[0-9]+) did not return this lease's active flag \(slot (?<int_slot>-?[0-9]+), pid (?<int_pid>-?[0-9]+)\): out=\[[\s\S]*\] err=\[[\s\S]*\])"
        $ok = $Token -cmatch '\A[0-9a-f]{12}\z' -and ((Test-AgentWhyText $why ('cancel file present after admission, before launch|the close job of lease batch ' + $Token +
            ' is queued after admission, before launch|not-after passed (?:after admission, before launch|at the last check before launch)' +
            '|queue expired after admission, before launch|' + $preTail + '|the batch job left without a normal end, or the wrapper exited')) -or
            ($relNotNeeded -and (Test-AgentWhyText $why $preExited)))
        # r10 (adversary-a4e9ab76.json A5): the flag refusal names the lease's own active slot and owner pid (Confirm-QuietLeaseHeldForLaunch prints $l.active.slot and
        # $l.active.ownerPid), the same object this line publishes as slot (its [int]) and held ("<slot>:<ownerPid>", ConvertFrom-QuietLeaseActiveLine). A line whose why
        # names another slot or pid than its own slot and held is no line the writer can produce
        $fm = [regex]::Match([string]$why, "\Apre-launch holder-lost: pre-launch lease renew rc=-?[0-9]+ did not return this lease's active flag \(slot (-?[0-9]+), pid (-?[0-9]+)\): out=\[")
        if ($ok -and $fm.Success) {
            # r16 (adversary-282ba562.json A2): held keeps heavy-slot.py's own digits ("1:04240": ConvertFrom-QuietLeaseActiveLine keeps leading zeros), while the why prints
            # $l.active.slot and $l.active.ownerPid, both [int]: each held part is compared by its [int] text, never as written. The slot is the line's slot as before
            $inv16 = [Globalization.CultureInfo]::InvariantCulture
            $hm16 = [regex]::Match([string](Get-JsonRawStringMember $Line 'held'), '\A([0-9]+):([0-9]+)\z', [Text.RegularExpressions.RegexOptions]::CultureInvariant)
            $hs16 = 0; $hp16 = 0
            $ok = [string]::Equals((Get-JsonRawNumberMember $Line 'slot'), $fm.Groups[1].Value, [StringComparison]::Ordinal) -and $hm16.Success -and
                [int]::TryParse($hm16.Groups[1].Value, [Globalization.NumberStyles]::None, $inv16, [ref]$hs16) -and [int]::TryParse($hm16.Groups[2].Value, [Globalization.NumberStyles]::None, $inv16, [ref]$hp16) -and
                [string]::Equals($hs16.ToString($inv16), $fm.Groups[1].Value, [StringComparison]::Ordinal) -and [string]::Equals($hp16.ToString($inv16), $fm.Groups[2].Value, [StringComparison]::Ordinal)
            # r16 (adversary-282ba562.json A3): and it is a refusal the writer's own renew test makes on the out it prints (Test-AgentPreLaunchFlagRefused): rc 0 with this
            # lease's active flag (state, label, pid, slot) passes that test, so the agent never writes this why for it
            if ($ok) { $ok = Test-AgentPreLaunchFlagRefused $why $hp16 $hs16 }
        }
        # r17 (adversary-c40b4f9e.json A4): and the renew record on the same line counts that refusal. Confirm-QuietLeaseHeldForLaunch runs $l.renewStarts++ before its
        # renew call, then $l.renewSlow++ immediately before "pre-launch lease renew: <why>" (the call did not complete) and $l.renewFailures++ immediately before the flag
        # refusal ("pre-launch lease renew rc=..."), on the batch's own lease, whose counters Write-LeaseBatchReceipt serializes in this line's renews (since the receipt's
        # first commit). So the line names renews as ONE object whose counter for that refusal is a JSON whole number of at least 1, and whose starts is a whole number at
        # least that counter (every failure and every slow call followed its own start). "failures": 0 beside the flag refusal is no writer's line; only a line of an
        # agent that predates the published fields (no whyB64) may lack renews entirely
        if ($ok -and [string]$why -cmatch '\Apre-launch holder-lost: pre-launch lease renew(?<form>: | rc=)') {
            $cn17 = $(if ([string]::Equals($Matches['form'], ': ', [StringComparison]::Ordinal)) { 'slow' } else { 'failures' })
            # (read by the record's own properties, so a renews published as an array is no object and is never member-enumerated)
            $rp17 = $Rec.PSObject.Properties['renews']
            if ($null -eq $rp17) { $ok = -not (Test-AgentWhyExact $Rec) }
            elseif ($rp17.Value -isnot [System.Management.Automation.PSCustomObject]) { $ok = $false }
            else {
                $cp17 = $rp17.Value.PSObject.Properties[$cn17]; $sp17 = $rp17.Value.PSObject.Properties['starts']
                # r17 pass 35 (adversary-543f86fd.json A1): assigned directly, never through $(...), which unrolled [1] into 1 (a scalar JSON whole number only)
                $cv17 = $null; $sv17 = $null
                if ($null -ne $cp17) { $cv17 = $cp17.Value }
                if ($null -ne $sp17) { $sv17 = $sp17.Value }
                $ok = ($cv17 -is [int] -or $cv17 -is [long]) -and ($sv17 -is [int] -or $sv17 -is [long]) -and $cv17 -ge 1 -and $sv17 -ge $cv17
            }
        }
    } elseif ([string]::Equals($r, 'agent-exit', [StringComparison]::Ordinal)) {
        $ok = [string]::Equals($why, 'the agent is stopping', [StringComparison]::Ordinal)
    }
    if (-not $ok) { return $null }
    $Rec
}

function Get-AgentQuietLeaseLabel {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r16 (adversary-282ba562.json A1): the agent's one lease label, its $script:QuietLeaseLabel (ultra-magnus-agent.ps1; pinned equal by
    # test_venue_lease_batch.py). Start-QuietLeaseRequest gives every lease it, and its request, renew and release calls all name it ("--label quiet-lease mlv")
$script:AgentQuietLeaseLabel = 'quiet-lease mlv'
    $script:AgentQuietLeaseLabel
}

function Get-AgentLeaseLabelRx([string]$Line) {
    # r16 (adversary-282ba562.json A1): the label a start failure on this receipt line may name ("heavy-slot.py lease release --label <label> failed to start", the
    # pre-launch renew's "lease renew --label <label>"), as a regex: the agent's constant (Get-AgentQuietLeaseLabel), and only when the line publishes that same label. The
    # line's own label is never the source: "x" beside "--label x" read the expectation from the text it was meant to check. '(?!)' (matches nothing) otherwise
    $lbl = Get-AgentQuietLeaseLabel
    if ([string]::Equals((Get-JsonRawStringMember $Line 'label'), $lbl, [StringComparison]::Ordinal)) { return [regex]::Escape($lbl) }
    '(?!)'
}

function Test-AgentPreLaunchFlagRefused([string]$Why, [int]$OwnerPid, [int]$Slot) {
    # r16 (adversary-282ba562.json A3): is <Why> ("pre-launch holder-lost: pre-launch lease renew rc=<rc> did not return this lease's active flag (slot <s>, pid <p>):
    # out=[<stdout>] err=[<stderr>]") a refusal the agent's Confirm-QuietLeaseHeldForLaunch makes. The agent writes it only when its own test of the renew result fails:
    # rc -ne 0, or the last non-blank stdout line is no JSON, or its state is not "active", its label is not the lease's, its pid or slot is not the lease's active
    # owner pid and slot. That test is run here on the printed stdout, the same expression the agent runs. A stdout holding "] err=[" splits the text more than one way,
    # so the why is the writer's when ANY split is a refusal. $false (no writer's why) when every reading passes the agent's test, or the text is not that why
    $m = [regex]::Match($Why, "\Apre-launch holder-lost: pre-launch lease renew rc=(-?[0-9]+) did not return this lease's active flag \(slot -?[0-9]+, pid -?[0-9]+\): (out=\[[\s\S]*\] err=\[[\s\S]*\])\z")
    if (-not $m.Success) { return $false }
    $rc = 0
    if (-not [int]::TryParse($m.Groups[1].Value, [Globalization.NumberStyles]::AllowLeadingSign, [Globalization.CultureInfo]::InvariantCulture, [ref]$rc)) { return $false }
    $tail = $m.Groups[2].Value
    $lbl = Get-AgentQuietLeaseLabel
    $i = $tail.IndexOf('] err=[', [StringComparison]::Ordinal)
    while ($i -ge 5) {
        $out = $tail.Substring(5, $i - 5)
        $err = $tail.Substring($i + 7, $tail.Length - $i - 8)
        # r16 pass 33 (adversary-09c35318.json A1): Receive-HeavySlotCli hands back stdout.Trim() and stderr.Trim(), so a split whose out or err begins or ends with white
        # space is no text the writer prints (whatever the rc)
        if ([string]::Equals($out, $out.Trim(), [StringComparison]::Ordinal) -and [string]::Equals($err, $err.Trim(), [StringComparison]::Ordinal)) {
            if ($rc -ne 0) { return $true }
            $flag = $null
            try { $flag = (@($out -split "`r?`n" | Where-Object { $_.Trim() }) | Select-Object -Last 1) | ConvertFrom-Json -ErrorAction Stop } catch { $flag = $null }
            if ($null -eq $flag -or [string]$flag.state -cne "active" -or [string]$flag.label -cne $lbl -or [string]$flag.pid -ne [string]$OwnerPid -or [string]$flag.slot -ne [string]$Slot) { return $true }
        }
        $i = $tail.IndexOf('] err=[', $i + 1, [StringComparison]::Ordinal)
    }
    $false
}

function Test-AgentReceiptStopFieldsPaired($Rec, [string]$Line) {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r14 (adversary-54846d56.json A2): do a receipt line's paired stop fields agree as the agent's Write-LeaseBatchReceipt pairs
    # them (ultra-magnus-agent.ps1). A line that breaks either pair is no line the writer can produce, whatever its reason: $false, no evidence.
    #   slot, held             both from the lease's ONE active object (ConvertFrom-QuietLeaseActiveLine refuses a held= slot that is not slot=): both null (no active
    #                          line), or held "<slot>:<owner pid>" as heavy-slot.py printed it (ASCII digits, leading zeros kept, each an Int32 in value: the agent casts
    #                          both with [int]) and slot the [int] of its slot part, printed as a JSON whole number
    #   releaseRc, wrapperRc   both from ONE Stop-QuietLease result: both null (no stop) or both strings; releaseRc "not-needed" is written only when the wrapper had
    #                          ALREADY exited (no release call), and HasExited never turns back, so wrapperRc is then its Int32 exit code text, never "still-running"
    if ($null -eq $Rec -or $null -eq $Rec.PSObject) { return $false }
    $p = $Rec.PSObject.Properties
    $slotSet = $null -ne $p['slot'] -and $null -ne $Rec.slot
    $heldSet = $null -ne $p['held'] -and $null -ne $Rec.held
    # r15 pass 31 (adversary-15247618.json A4): a line naming its opener (openedBy) is an OPENED batch's, and the agent opens a batch only on an active lease (Open-LeaseBatch)
    # whose active object is never cleared, so its slot and held are both set: two nulls there are no writer's line (and never a confirmed release)
    if (-not $slotSet -and -not $heldSet -and $null -ne $p['openedBy']) { return $false }
    if ($slotSet -or $heldSet) {
        $st = Get-JsonRawNumberMember $Line 'slot'
        $ht = Get-JsonRawStringMember $Line 'held'
        if ($null -eq $st -or $null -eq $ht -or $st -cnotmatch '\A(?:0|[1-9][0-9]{0,9})\z') { return $false }
        $hm = [regex]::Match($ht, '\A([0-9]+):([0-9]+)\z', [Text.RegularExpressions.RegexOptions]::CultureInvariant)
        if (-not $hm.Success) { return $false }
        $inv = [Globalization.CultureInfo]::InvariantCulture; $none = [Globalization.NumberStyles]::None
        $hs = 0; $hp = 0; $sv = 0
        # r15 (adversary-f3ceeda6.json A3): and the holder pid is a live process's: the agent keeps an active line only for its wrapper or a live child of it
        # (Test-QuietLeaseOwnerPid; a lease that fails the check is never admitted), so pid 0 (the idle process, "0" or "00") is no writer's holder
        if (-not [int]::TryParse($hm.Groups[1].Value, $none, $inv, [ref]$hs) -or -not [int]::TryParse($hm.Groups[2].Value, $none, $inv, [ref]$hp) -or
            -not [int]::TryParse($st, $none, $inv, [ref]$sv) -or $hs -ne $sv -or $hp -lt 1) { return $false }
    }
    $rrSet = $null -ne $p['releaseRc'] -and $null -ne $Rec.releaseRc
    $wrSet = $null -ne $p['wrapperRc'] -and $null -ne $Rec.wrapperRc
    if ($rrSet -ne $wrSet) { return $false }
    if ($rrSet) {
        $rr = Get-JsonRawStringMember $Line 'releaseRc'
        $wr = Get-JsonRawStringMember $Line 'wrapperRc'
        if ($null -eq $rr -or $null -eq $wr) { return $false }
        # r14 pass 28 (adversary-587b9786.json A1): and each one a text Stop-QuietLease writes: wrapperRc the [string] of the wrapper's Int32 ExitCode or "still-running";
        # releaseRc "not-needed", the [string] of the release call's Int32 exit code (Receive-HeavySlotCli's $p.ExitCode), or "not-done (<why>)". "" beside "" is neither
        $wrOk = [string]::Equals($wr, 'still-running', [StringComparison]::Ordinal) -or ($wr -cmatch '\A-?[0-9]{1,10}\z' -and (Test-AgentNumberText $wr 'int'))
        # r15 (adversary-f3ceeda6.json A1): and "not-done (<why>)" only with a why its release call can give: Stop-QuietLease starts it with Start-HeavySlotCli (no -Python,
        # no -Script) and waits with Complete-HeavySlotCli -TimeoutSec 30, so the why is "did not return within 30 s" or one of that start's failures ("python not found
        # (...)", "heavy-slot.py not found (...)", "heavy-slot.py lease release --label <label> failed to start: <message>"). "within 31 s" or "(timeout)" is no writer's
        # r15 pass 31 (adversary-15247618.json A3): and a start failure names the lease's own label, the one this line publishes ("--label x" is no writer's text)
        # r16 (adversary-282ba562.json A1): the agent's one constant label, and only when this line publishes that label (Get-AgentLeaseLabelRx)
        $lblRx = Get-AgentLeaseLabelRx $Line
        $notDone = '\Anot-done \((?:did not return within 30 s|python not found \([\s\S]*\)|heavy-slot\.py not found \([\s\S]*\)|heavy-slot\.py lease release --label ' + $lblRx + ' failed to start: [\s\S]*)\)\z'
        $rrOk = [string]::Equals($rr, 'not-needed', [StringComparison]::Ordinal) -or $rr -cmatch $notDone -or
            ($rr -cmatch '\A-?[0-9]{1,10}\z' -and (Test-AgentNumberText $rr 'int'))
        if (-not $wrOk -or -not $rrOk) { return $false }
        if ([string]::Equals($rr, 'not-needed', [StringComparison]::Ordinal) -and -not ($wr -cmatch '\A-?[0-9]{1,10}\z' -and (Test-AgentNumberText $wr 'int'))) { return $false }
    }
    $true
}

function Get-AgentReceiptWhy($Rec, [string]$Line) {
    # r6 pass 13 (adversary-bd83d992.json A1): the why of an agent receipt line, exact. The writer prints every byte outside printable ASCII as '?', so a why naming a job id
    # with a non-ASCII character reads back with '?' in its place; the agent now also writes whyB64 (base64 of the why's UTF-16 code units). When the line has whyB64 it must
    # be one JSON string that decodes, and its printable form (the writer's '?' rule) must be the line's why: ok, why = the decoded text. Without it (an agent that predates
    # it) the why is the line's why member as its text holds it (Get-JsonRawStringMember; $null when it is not one JSON string). ok=$false: the line is no evidence.
    # r7 pass 15 (adversary-12aebb2e.json A5): exact = the why is the decoded whyB64, so a '?' in it is the agent's own character (never the writer's replacement)
    $wl = Get-JsonRawStringMember $Line 'why'
    if (-not (Test-AgentWhyExact $Rec)) { return [pscustomobject]@{ ok = $true; why = $wl; exact = $false } }
    $dec = ConvertFrom-AgentB64Text (Get-JsonRawStringMember $Line 'whyB64')
    if ($null -eq $dec -or $null -eq $wl -or -not [string]::Equals((ConvertTo-AgentReceiptPrintable $dec), $wl, [StringComparison]::Ordinal)) { return [pscustomobject]@{ ok = $false; why = $null; exact = $false } }
    [pscustomobject]@{ ok = $true; why = $dec; exact = $true }
}

function Test-AgentReceiptFieldsWhole($Rec, [string]$Line = '') {
    # r10 (adversary-a4e9ab76.json A2): does this line carry ALL of the fields the agent's Write-LeaseBatchReceipt publishes for an exact reading (whyB64,
    # gateExemptJobPatternB64, gateStageJobPatternB64, cultureName, regexRuntime) or NONE of them (an agent that predates them). A partial set is no writer's line: with
    # patterns and no whyB64 the '?' of "job=caf?" was judged as a literal id by the published patterns, and with whyB64 and no patterns the exact id was read as a
    # legacy line, where every id is gated. Only presence is checked here; each field's own reader refuses a value that is not the writer's.
    if ($null -eq $Rec -or $null -eq $Rec.PSObject) { return $false }
    $n = 0
    foreach ($k in 'whyB64', 'gateExemptJobPatternB64', 'gateStageJobPatternB64', 'cultureName', 'regexRuntime') { if ($null -ne $Rec.PSObject.Properties[$k]) { $n++ } }
    if ($n -eq 0) { return $true }
    if ($n -ne 5) { return $false }
    # r10 (adversary-eadb2531.json A3): each one a value the writer writes (Write-LeaseBatchReceipt: ConvertTo-LeaseBatchReceiptB64 strings, the CurrentCulture name,
    # [Environment]::Version's text), read from the line's own text: base64 that decodes to whole code units, a culture this runtime builds under that name, a version
    foreach ($k in 'whyB64', 'gateExemptJobPatternB64', 'gateStageJobPatternB64') { if ($null -eq (ConvertFrom-AgentB64Text (Get-JsonRawStringMember $Line $k))) { return $false } }
    $cul = Get-AgentReceiptCulture $Rec $Line
    if ($null -eq $cul) { return $false }
    # r12 (adversary-aec1ca1c.json A3): and each published pattern is one the agent can RUN with, whatever the reason (a reason that names no job never reads them): the light
    # pattern is the regex its Get-GateExemptClass builds ignoring case, and -GateStageJobPattern's validator refuses a blank pattern and one that does not compile. A
    # pattern that does not compile under the published culture (the stage "(" never compiled when the id was outside the stage grammar) is no writer's line
    # r12 pass 25 (adversary-a5272365.json A3): and the stage pattern is one the agent's -GateStageJobPattern validator admits (Test-AgentStagePatternAdmitted), not only one
    # that compiles: "^render$" compiles, yet the agent refuses it at binding (no staging stem), so no line of it publishes it
    try { [void](Test-AgentRegexMatch (ConvertFrom-AgentB64Text (Get-JsonRawStringMember $Line 'gateExemptJobPatternB64')) '' ([Text.RegularExpressions.RegexOptions]::IgnoreCase) $cul) } catch { return $false }
    # r13 (adversary-d7eb13ed.json A1): replayed under the WRITER's culture ($cul), the one the agent's validator ran under at binding: an inline "(?i:TIny)" group is built
    # for the current culture, so under tr-TR it never matches the Tiny near-miss and the agent runs with the pattern, while the reader's own en-US or invariant culture saw
    # the near-miss match and discarded the agent's genuine lines
    if (-not (Test-AgentStagePatternAdmitted (ConvertFrom-AgentB64Text (Get-JsonRawStringMember $Line 'gateStageJobPatternB64')) $cul)) { return $false }
    # r11 (adversary-e1b95135.json A5): and the version text exactly as [Version]::ToString writes it: each part a whole number with no leading zero ("00.00" is no writer's)
    (Get-JsonRawStringMember $Line 'regexRuntime') -cmatch '\A(?:0|[1-9][0-9]{0,8})(?:\.(?:0|[1-9][0-9]{0,8})){1,3}\z'
}

function Test-AgentStagePatternAdmitted($Pattern, [Globalization.CultureInfo]$Culture) {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r12 (adversary-a5272365.json A3): is <Pattern> a -GateStageJobPattern the agent can RUN with. Its parameter validator
    # (ultra-magnus-agent.ps1, the ValidateScript on -GateStageJobPattern) refuses, at binding, a blank pattern, one that does not compile, one whose alternatives do not open
    # with a staging stem, one that matches a measured id and one that matches a near-miss of a staging id, so the agent never runs with such a pattern and no line of it
    # publishes one. The validator's body runs below VERBATIM (pinned equal by test_venue_lease_batch.py) with $_ the pattern; it throws for a refused one. The default is
    # never bound, so never validated: the agent's default (Test-AgentLightJobId's copy) is admitted as it is. $false for anything that is not one string
    # r13 (adversary-d7eb13ed.json A1): and under <Culture>, the culture the writing agent runs (its published cultureName, Get-AgentReceiptCulture): the validator ran at
    # binding under that culture, and a regex is built for the CURRENT culture, so an inline ignore-case group ("(?i:TIny)") admits under tr-TR what en-US refuses. The
    # reader's own culture is set for the replay only and restored after it. $false without a culture (no line publishes a pattern without one)
    # r14 (adversary-54846d56.json A1): the agent's validator calls no command by name now (foreach statements, not Select-Object / Where-Object), so a caller's
    # $PSDefaultParameterValues at the agent's binding never decides what it admits; this copy follows it verbatim
    if ($Pattern -isnot [string] -or $null -eq $Culture) { return $false }
    if ([string]::Equals($Pattern, '^(playback-attr-3-cuda-stage-[0-9a-f]{12}(-[A-Za-z0-9-]{1,32})?|attr3-stage-smoke-runner-[0-9a-f]{12}-[0-9a-f]{12}|attr3-stage-fixture-(tiny|large)_dual_iso-[0-9a-f]{12})\z', [StringComparison]::Ordinal)) { return $true }
    $oldCulture = [Globalization.CultureInfo]::CurrentCulture
    try {
        [Globalization.CultureInfo]::CurrentCulture = $Culture
        $null = $Pattern | ForEach-Object {
            $gatedProbeIds = @('job-1', 'x-stage-1', 'playback-attr-3-cuda-0123456789ab-M16-1243-20261024T051948Z',
                'playback-attr-3-cuda-0123456789ab-stage-20261024T051948Z', 'playback-attr-3-cuda-build-0123456789ab',
                'attr3-footage-stage-M16-1243-0123456789ab-n1', 'reference-frame-0123456789ab-M16-1243-0123456789ab',
                'playback-attr-3-cuda-dllpair-0123456789ab', 'lease-batch-open-20261025T051948Z-lb0123', 'lease-batch-close-20261025T051948Z-lb0123')
            $stems = @('playback-attr-3-cuda-stage-', 'attr3-stage-smoke-runner-', 'attr3-stage-fixture-')
            $stageGrammar = '^(playback-attr-3-cuda-stage-[0-9a-f]{12}(-[A-Za-z0-9-]{1,32})?|attr3-stage-smoke-runner-[0-9a-f]{12}-[0-9a-f]{12}|attr3-stage-fixture-(tiny|large)_dual_iso-[0-9a-f]{12})\z'
            $checkArms = $null
            $checkArms = {
                param([string]$Text, [bool]$Top)
                $arms = [System.Collections.Generic.List[string]]::new()
                $depth = 0; $inClass = $false; $start = 0
                for ($i = 0; $i -lt $Text.Length; $i++) {
                    $c = $Text[$i]
                    if ($c -eq '\') { $i++; continue }
                    if ($inClass) { if ($c -eq ']') { $inClass = $false }; continue }
                    if ($c -eq '[') { $inClass = $true }
                    elseif ($c -eq '(') { $depth++ }
                    elseif ($c -eq ')') { $depth--; if ($depth -lt 0) { return 'its parentheses do not balance' } }
                    elseif ($c -eq '|' -and $depth -eq 0) { $arms.Add($Text.Substring($start, $i - $start)); $start = $i + 1 }
                }
                $arms.Add($Text.Substring($start))
                foreach ($arm in $arms) {
                    $a = $arm
                    if ($Top) {
                        if (-not $a.StartsWith('^', [StringComparison]::Ordinal)) { return "an alternative does not start with ^ ('$arm')" }
                        $a = $a.Substring(1)
                    }
                    if ($a.StartsWith('(', [StringComparison]::Ordinal)) {
                        if ($a.StartsWith('(?', [StringComparison]::Ordinal) -and -not $a.StartsWith('(?:', [StringComparison]::Ordinal)) { return "a lookaround or option group opens an alternative ('$arm')" }
                        $open = $(if ($a.StartsWith('(?:', [StringComparison]::Ordinal)) { 3 } else { 1 })
                        $d = 0; $cls = $false; $close = -1
                        for ($j = 0; $j -lt $a.Length; $j++) {
                            $c = $a[$j]
                            if ($c -eq '\') { $j++; continue }
                            if ($cls) { if ($c -eq ']') { $cls = $false }; continue }
                            if ($c -eq '[') { $cls = $true }
                            elseif ($c -eq '(') { $d++ }
                            elseif ($c -eq ')') { $d--; if ($d -eq 0) { $close = $j; break } }
                        }
                        if ($close -lt 0) { return 'its parentheses do not balance' }
                        if ($a.Substring($close + 1) -match '^(\?|\*|\{0)') { return "a group of staging stems is made optional ('$arm')" }
                        $inner = & $checkArms $a.Substring($open, $close - $open) $false
                        if ($inner) { return $inner }
                        continue
                    }
                    $stemOk = $false
                    foreach ($stem in $stems) { if ($a.StartsWith($stem, [StringComparison]::Ordinal)) { $stemOk = $true; break } }
                    if (-not $stemOk) { return "an alternative does not open with a staging stem ($($stems -join ', ')): '$arm'" }
                }
                return $null
            }
            $why = $null
            if ([string]::IsNullOrWhiteSpace($_)) { $why = 'it is empty or blank (an empty pattern matches every id)' }
            else {
                try {
                    $re = [regex]::new($_, [System.Text.RegularExpressions.RegexOptions]::None, [TimeSpan]::FromSeconds(1))
                    $why = & $checkArms ([string]$_) $true
                    if (-not $why) {
                        $hit = [System.Collections.Generic.List[string]]::new()
                        foreach ($probeId in $gatedProbeIds) { if ($re.IsMatch($probeId)) { $hit.Add($probeId) } }
                        if ($hit.Count -gt 0) { $why = "it matches measured job id(s) $($hit -join ', ')" }
                    }
                    if (-not $why) {
                        $exemplars = @('playback-attr-3-cuda-stage-0123456789ab', 'playback-attr-3-cuda-stage-0123456789ab-n1',
                            'attr3-stage-smoke-runner-0123456789ab-0123456789ab', 'attr3-stage-fixture-tiny_dual_iso-0123456789ab')
                        $near = foreach ($e in $exemplars) {
                            'x-' + $e; $e + '-x'; $e + '_x'; $e + '.x'; $e + "`n"; $e.ToUpperInvariant(); $e + '-' + ('a' * 33); $e + '-n_1'; $e + '-0123456789ab'
                            $e -replace '0123456789ab', '0123456789a'; $e -replace '0123456789ab', '0123456789abc'; $e -replace '0123456789ab', '0123456789ag'
                            $e -replace 'stage-', 'build-'; $e -replace 'stage-', 'dllpair-'; $e -replace 'tiny_dual_iso', 'M16-1243'; $e -replace 'tiny_dual_iso', 'huge_dual_iso'
                            $e -replace 'attr3-stage-', 'attr3-footage-stage-'; $e -replace 'cuda-stage-', 'cuda-'
                            $e -replace '0123456789ab', '0123456789AB'
                        }
                        # r2 (sol/opus/fable/Dot on b8faccf1): a fixture stem the default does not list. Stems outside (tiny|large) are the likeliest widening.
                        $near = @($near) + @(foreach ($stem in @('medium', 'med', 'unlisted', 'small', 'huge', 'xl', 'tiny2', 'large2', 'Tiny', 'x', 'M16-1243', '')) {
                            "attr3-stage-fixture-${stem}_dual_iso-0123456789ab"; "attr3-stage-fixture-${stem}-0123456789ab"
                        })
                        $loose = [System.Collections.Generic.List[string]]::new()
                        foreach ($nearId in $near) { if ($nearId -cnotmatch $stageGrammar -and $re.IsMatch($nearId) -and -not $loose.Contains($nearId)) { $loose.Add($nearId) } }
                        if ($loose.Count -gt 0) { $why = "it matches id(s) the staging grammar cannot produce, e.g. $($loose.GetRange(0, [Math]::Min(3, $loose.Count)) -join ', ')" }
                    }
                }
                catch { $why = "it does not compile or match within 1 s ($($_.Exception.Message))" }
            }
            if ($why) { throw "HEAVY_SLOT_OVERRIDE_OUT_OF_BOUNDS: -GateStageJobPattern '$_' refused: $why" }
            $true
        }
        return $true
    } catch { return $false } finally { [Globalization.CultureInfo]::CurrentCulture = $oldCulture }
}

function Test-AgentCultureAsciiCaseInvariant([Globalization.CultureInfo]$Culture) {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r11 (adversary-e4237b5d.json A2): is <Culture>'s casing of every ASCII character the invariant culture's (both ways, as this
    # runtime builds the culture), and is it none of the languages .NET 7+ regex special-cases for ignore-case (tr, az). Only under such a culture does an ASCII id and
    # pattern classify alike on Windows PowerShell 5.1 and PowerShell 7 (tr-TR: 'I' lowers to U+0131 and 'i' uppers to U+0130). $false for no culture
    if ($null -eq $Culture) { return $false }
    if ($Culture.TwoLetterISOLanguageName -cin 'tr', 'az') { return $false }
    $ti = $Culture.TextInfo; $inv = [Globalization.CultureInfo]::InvariantCulture.TextInfo
    for ($i = 0; $i -lt 128; $i++) {
        $c = [char]$i
        if ([int]$ti.ToLower($c) -ne [int]$inv.ToLower($c) -or [int]$ti.ToUpper($c) -ne [int]$inv.ToUpper($c)) { return $false }
    }
    $true
}

function Get-AgentRegexRuntime {
    # r10 (adversary-da922c67.json A1): the runtime whose regex engine and Unicode tables THIS process matches with, as the agent publishes its own (regexRuntime:
    # [Environment]::Version, the CLR version: 4.0.30319.42000 for Windows PowerShell 5.1, 8.0.x / 9.0.x / 10.0.x for PowerShell 7)
    [Environment]::Version.ToString()
}

function Test-AgentWhyExact($Rec) {
    # r7 pass 15 (adversary-12aebb2e.json A5): does this receipt line carry whyB64 (Get-AgentReceiptWhy then reads the why exact, or the line is no evidence)
    $null -ne $Rec -and $null -ne $Rec.PSObject -and $null -ne $Rec.PSObject.Properties['whyB64']
}

function Format-AgentEndedUtcText($Value) {
    # r7 (pass 10 A8): an agent record's endedUtc as a log or detail prints it: the text as published; for $null (Test-LeaseAgentEndUsable's value for an endedUtc that is
    # not one JSON string: a number, null, an array, absent) a name for that, never an empty field
    # r7 pass 15 (adversary-12aebb2e.json A3): one physical line (a control or line-separator character becomes '?'), as every other agent field these lines print
    if ($null -eq $Value) { return '(not one JSON string)' }
    ([string]$Value) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?'
}

function ConvertTo-AgentReceiptPrintable([string]$Text) {
    # r7 (adversary-453e83b8.json A1): a text field as the agent's receipt line hands it back (Write-LeaseBatchReceipt: ConvertTo-Json, then every character outside printable
    # ASCII becomes '?'). ConvertTo-Json writes a C0 control, U+0085, U+2028 and U+2029 as ASCII \uXXXX escapes (pwsh 7 and Windows PowerShell 5.1 alike), so those pass the
    # '?' rule and the JSON read returns them as they were; every other character outside U+0020-U+007E (DEL, Latin-1, a surrogate half, ...) reads back as '?'.
    # r7 pass 15 (adversary-12aebb2e.json A1): U+2028 and U+2029 are built from their code points, so this script stays ASCII
    # r9: -creplace, never -replace: -replace ignores case under the runner's culture, so a character that case-folds into the kept range (U+0130 to 'i' under en-US, U+0131
    # to 'I' under tr-TR, the Kelvin sign U+212A to 'k') was kept, and the line's why ("job=M?X-render") never equalled the printable form of its whyB64 ("job=M<U+0130>X-render").
    # The writer's line holds '?' for each such character (its ASCII encoding writes one for any code unit its -replace kept), whatever its culture.
    $Text -creplace ('[^\x00-\x7E\x85' + [char]0x2028 + [char]0x2029 + ']'), '?'
}

function Test-AgentModeEndReason($Reason) {
    # r9 (adversary-80378a1c.json A1): is <Reason> an endReason the agent writes for a mode end: "mode-$Mode" (Sync-LeaseBatchForJob, for a mode -ne "lease"). The mode
    # is the -HeavySlotMode word as its ValidateSet took it (status in any ASCII case), or, from an agent that predates r9, heavy-slot-mode.txt's text trimmed and lowercased
    # that -ceq "status" under the agent's culture: PowerShell's -ceq compares by culture, so the C0 controls other than TAB-CR, DEL and the non-ASCII characters that
    # comparison ignores (U+00AD, U+200B, U+200D, U+FE0F, U+FEFF, ...) may stand anywhere in it, and the agent kept that spelling. The writer prints DEL and every
    # non-ASCII character as '?' and hands a C0 control back through its \u escape, so "mode-sta?tus" and "mode-sta<U+0001>tus" are genuine. A '?' there is never the
    # file's own '?' (-ceq does not ignore it). Compared ordinally (never -ceq, which would ignore those characters itself). An agent of r9 writes the literal word.
    if ($Reason -isnot [string] -or -not $Reason.StartsWith('mode-', [StringComparison]::Ordinal)) { return $false }
    $m = $Reason.Substring(5)
    if ($m -cmatch '\A[Ss][Tt][Aa][Tt][Uu][Ss]\z') { return $true }
    ($m -cmatch '\A[stau?\x00-\x08\x0E-\x1F]*\z') -and [string]::Equals(($m -creplace '[?\x00-\x08\x0E-\x1F]', ''), 'status', [StringComparison]::Ordinal)
}

function Test-AgentNumberText([string]$Text, [string]$Kind) {
    # r7 (adversary-453e83b8.json A3): is <Text> the agent's own text for a number of <Kind>, as its why interpolates it ("${rem}s", "rc=$($p.ExitCode)"): int ([int]: the
    # remaining seconds Get-QuietLeaseRemainingSec floors, the -LeaseBatchMinRemainingSec parameter, $script:LeaseRenewStaleSec / LeaseBatchJobGuardSec, a process id or exit
    # code), long (until=$([long]...)) or double (the renew gap ConvertTo-RenewGapCeilingSec returns). The text must parse as that type, invariant, and be exactly what
    # PowerShell's expansion prints for the value it parses to, so "1..2", "0131", "+5", "131.0", "1,5", an overflow ("2147483648" as an int) and an empty text are no number.
    if ([string]::IsNullOrEmpty($Text) -or $Text -cnotmatch '\A-?[0-9][0-9.E+-]*\z') { return $false }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    switch -CaseSensitive ($Kind) {
        'int' { $v = 0; if (-not [int]::TryParse($Text, [Globalization.NumberStyles]::AllowLeadingSign, $inv, [ref]$v)) { return $false } }
        'long' { $v = [long]0; if (-not [long]::TryParse($Text, [Globalization.NumberStyles]::AllowLeadingSign, $inv, [ref]$v)) { return $false } }
        'double' { $v = [double]0; if (-not [double]::TryParse($Text, [Globalization.NumberStyles]::Float, $inv, [ref]$v) -or [double]::IsNaN($v) -or [double]::IsInfinity($v)) { return $false } }
        default { return $false }
    }
    [string]::Equals("$v", $Text, [StringComparison]::Ordinal)
}

function Test-AgentWhyText($Text, [string]$Pattern) {
    # r7 (adversary-453e83b8.json A3 and its class): is <Text> whole the agent's own text for <Pattern> (-cmatch "\A(?:<Pattern>)\z"). Each named group is one number the
    # agent interpolates, typed by its name's prefix (int_, long_, double_: Test-AgentNumberText), and the values hold the relation the agent wrote the reason under:
    #   double_gap > int_stale              demoted (Update-LeaseBatchHold, Use-LeaseBatchForJob, Get-LeaseBatchJobStop: "$gap -gt $script:LeaseRenewStaleSec")
    #   int_rem < int_min                   remaining-short ("$rem -lt $LeaseBatchMinRemainingSec")
    #   int_rem <= int_guard                job-stopped-lease-end ("$rem -le $script:LeaseBatchJobGuardSec")
    #   int_pid > 0, long_until > 0         a live wrapper's process id (pid 0 is the idle process); heavy-slot.py's until= epoch (r7 pass 15 A4: never 0)
    if ($Text -isnot [string]) { return $false }
    $m = [regex]::Match($Text, "\A(?:$Pattern)\z")
    if (-not $m.Success) { return $false }
    $val = @{}
    foreach ($g in $m.Groups) {
        $gn = [regex]::Match($g.Name, '\A(int|long|double)_([a-z]+)\z')
        if (-not $g.Success -or -not $gn.Success) { continue }
        $kind = $gn.Groups[1].Value; $name = $gn.Groups[2].Value
        if (-not (Test-AgentNumberText $g.Value $kind)) { return $false }
        $val[$name] = $(if ($kind -ceq 'double') { [double]::Parse($g.Value, [Globalization.CultureInfo]::InvariantCulture) } else { [long]::Parse($g.Value, [Globalization.CultureInfo]::InvariantCulture) })
    }
    if ($val.ContainsKey('gap') -and $val.ContainsKey('stale') -and -not ($val['gap'] -gt $val['stale'])) { return $false }
    if ($val.ContainsKey('rem') -and $val.ContainsKey('min') -and -not ($val['rem'] -lt $val['min'])) { return $false }
    # r7 pass 16 (adversary-043d91ec.json A1): the minimum is the agent's -LeaseBatchMinRemainingSec, [ValidateRange(30, 2700)] (pinned equal by test_venue_lease_batch.py)
    if ($val.ContainsKey('min') -and ($val['min'] -lt 30 -or $val['min'] -gt 2700)) { return $false }
    if ($val.ContainsKey('rem') -and $val.ContainsKey('guard') -and -not ($val['rem'] -le $val['guard'])) { return $false }
    if (($val.ContainsKey('pid') -and $val['pid'] -le 0) -or ($val.ContainsKey('until') -and $val['until'] -le 0)) { return $false }
    # r9 (adversary-da922c67.json A2): the pre-launch renew's timeout is the agent's -LeaseRenewTimeoutSec, [ValidateRange(1, 30)], and the active flag's slot is the
    # digits heavy-slot.py's active line carries (never negative)
    if (($val.ContainsKey('timeout') -and ($val['timeout'] -lt 1 -or $val['timeout'] -gt 30)) -or ($val.ContainsKey('slot') -and $val['slot'] -lt 0)) { return $false }
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r16 (adversary-282ba562.json A6): idle (Update-LeaseBatchHold: "$idle -gt $LeaseBatchIdleSec", printed as [int]$idle, which
    # rounds, so the idle text is at least the bound), the bound the agent's -LeaseBatchIdleSec in its ValidateRange(10, 1800) (pinned equal by test_venue_lease_batch.py)
    if ($val.ContainsKey('idle') -and $val.ContainsKey('bound') -and -not ($val['idle'] -ge $val['bound'])) { return $false }
    if ($val.ContainsKey('bound') -and ($val['bound'] -lt 10 -or $val['bound'] -gt 1800)) { return $false }
    $true
}

function Get-AgentReceiptUntilText($Rec, [string]$Line) {
    # r8 (adversary-35b95289.json A4): the receipt line's untilEpoch as the agent's job stop prints the same value. Write-LeaseBatchReceipt publishes $l.active.until, the
    # [double] ConvertFrom-QuietLeaseActiveLine parsed from heavy-slot.py's until=, and Get-LeaseBatchJobStop prints $([long]$Lease.active.until): PowerShell's [long] of that
    # double (to nearest, ties to even; an overflow throws, so the agent writes no such why). $null when the line's untilEpoch is not one JSON number (read from the line's
    # text, never ConvertFrom-Json's coercion), is not finite and above 0, or its [long] overflows (9.2233720368547758E18 is 2^63: Int64.MaxValue has no double of its own)
    $raw = Get-JsonRawNumberMember $Line 'untilEpoch'
    if ($null -eq $raw) { return $null }
    $d = [double]0
    if (-not [double]::TryParse($raw, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$d) -or [double]::IsNaN($d) -or [double]::IsInfinity($d) -or $d -le 0) { return $null }
    try { $l = [long]$d } catch { return $null }
    [string]$l
}

function Get-JsonRawNumberMember([string]$Line, [string]$Name) {
    # r8 (adversary-35b95289.json A4): one top-level member of a JSON object line as its text holds it, when it is a JSON number (Get-JsonRawStringMember's rules otherwise)
    $doc = $null
    try {
        $opt = [System.Text.Json.JsonDocumentOptions]::new()
        $opt.MaxDepth = 1024; $opt.AllowTrailingCommas = $true; $opt.CommentHandling = [System.Text.Json.JsonCommentHandling]::Skip
        $doc = [System.Text.Json.JsonDocument]::Parse($Line, $opt)
        if ($doc.RootElement.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { return $null }
        foreach ($p in $doc.RootElement.EnumerateObject()) {
            if ([string]::Equals($p.Name, $Name, [StringComparison]::OrdinalIgnoreCase)) { if ($p.Value.ValueKind -eq [System.Text.Json.JsonValueKind]::Number) { return $p.Value.GetRawText() }; return $null }
        }
        $null
    } catch { $null } finally { if ($null -ne $doc) { $doc.Dispose() } }
}

function Get-AgentReceiptCulture($Rec, [string]$Line) {
    # r8 (adversary-35b95289.json A1): the culture the writing agent matched its job patterns under (Write-LeaseBatchReceipt's cultureName: its CurrentCulture name). The
    # agent's -match ignores case, and .NET builds an ignore-case regex for the CURRENT culture (tr-TR and az: 'i' and 'I' are not one letter there), so '\Amix-' is light
    # for MIX-render under en-US and gated under tr-TR. $null when the line has no cultureName, it is not one JSON string, or it names no culture .NET knows ("" is the
    # invariant culture)
    if ($null -eq $Rec -or $null -eq $Rec.PSObject -or $null -eq $Rec.PSObject.Properties['cultureName']) { return $null }
    $n = Get-JsonRawStringMember $Line 'cultureName'
    # r10 (adversary-a4e9ab76.json A4): any name the writer's runtime can hold as its CurrentCulture, a custom one too ([CultureInfo]::new('en-XX') builds one under ICU,
    # and an alternate sort such as de-DE_phoneb carries '_'): never only a predefined culture, which discarded a genuine end of an agent running under en-XX. The culture
    # is built here as the writer's runtime built it, and it must name itself exactly as the line does (its Name is what the writer printed), else it is not that culture
    if ($null -eq $n -or $n -cnotmatch '\A[A-Za-z0-9_-]{0,85}\z') { return $null }
    $c = $null
    try { $c = [Globalization.CultureInfo]::new($n) } catch { return $null }
    if (-not [string]::Equals($c.Name, $n, [StringComparison]::Ordinal)) { return $null }
    $c
}

function Test-AgentRegexMatch([string]$Pattern, [string]$Text, [Text.RegularExpressions.RegexOptions]$Options, [Globalization.CultureInfo]$Culture) {
    # r8 (adversary-35b95289.json A1): <Pattern> matched as the writing agent matched it: built under ITS culture (a .NET regex takes the current culture when it is
    # constructed), with a 250 ms match bound. Never through PowerShell's -match, whose regex cache keeps the culture of the first use. Throws for a pattern that does not
    # compile or a match past the bound (the caller reads that as an unknown class)
    $old = [Globalization.CultureInfo]::CurrentCulture
    try {
        [Globalization.CultureInfo]::CurrentCulture = $Culture
        return [regex]::new($Pattern, $Options, [TimeSpan]::FromMilliseconds(250)).IsMatch($Text)
    } finally { [Globalization.CultureInfo]::CurrentCulture = $old }
}

function ConvertFrom-AgentB64Text($Text) {
    # r6 pass 13: the agent's lossless text field (base64 of UTF-16LE code units, [Text.Encoding]::Unicode), decoded; $null when it is not one string of whole code units
    # r8 (adversary-35b95289.json A5): and only the text [Convert]::ToBase64String writes (the base64 alphabet in groups of four, '=' padding): FromBase64String skips white
    # space, so "agBvAGIA<TAB>PQ..." decoded while the copy the event prints (only the alphabet kept) could not be read back
    if ($Text -isnot [string] -or $Text -cnotmatch '\A(?:[A-Za-z0-9+/]{4})*(?:[A-Za-z0-9+/]{2}==|[A-Za-z0-9+/]{3}=)?\z') { return $null }
    try { $b = [Convert]::FromBase64String($Text) } catch { return $null }
    if ($b.Length % 2 -ne 0) { return $null }
    # r9 (adversary-da922c67.json A3): and the ONE spelling [Convert]::ToBase64String writes for those bytes: the decoder drops the unused bits of the last group, so
    # "...6QAB==" decoded as "...6QAA==" does; a text the writer cannot produce is no evidence
    if (-not [string]::Equals([Convert]::ToBase64String($b), $Text, [StringComparison]::Ordinal)) { return $null }
    # r10 (adversary-a4e9ab76.json A3): the code units themselves, never [Text.Encoding]::Unicode.GetString, which turns an unpaired surrogate into U+FFFD (a text the
    # writer never meant). The writer (ConvertTo-LeaseBatchReceiptB64) now writes the code units themselves too, so an unpaired surrogate in a job id or a pattern
    # round-trips exactly both ways
    $ch = [char[]]::new($b.Length / 2)
    [Buffer]::BlockCopy($b, 0, $ch, 0, $b.Length)
    [string]::new($ch)
}

function Test-AgentWhyOwnGatedJob($Why, [string]$Sep, [string]$Tail, [string]$Token, $Rec, [string]$Line) {
    # r6 (adversary-18da6038.json A3): a why "job=<id><Sep><rest>" whose id is a GATED job of THIS batch (Test-AgentOwnBatchJobId, Test-AgentGatedJobId). The id ends
    # "-lb<token>", so each place it can end is an occurrence of "-lb<token><Sep>"; it may hold spaces (and Sep), so every occurrence is tried. $false for any other why.
    # r6 pass 13 (adversary-bd83d992.json A3): and <rest> is the agent's own text for the reason, whole (-cmatch "\A(?:<Tail>)\z"), so another batch's job, an empty stop
    # why or a second "found" after a first own-token prefix is no evidence
    if ($Why -isnot [string] -or -not $Why.StartsWith('job=', [StringComparison]::Ordinal) -or $Token -cnotmatch '\A[0-9a-f]{12}\z') { return $false }
    $needle = "-lb$Token$Sep"
    $i = $Why.IndexOf($needle, 4, [StringComparison]::Ordinal)
    while ($i -ge 0) {
        $jid = Get-AgentReceiptJobId $Why.Substring(0, $i + 15) '' (Test-AgentWhyExact $Rec)
        $rest = $Why.Substring($i + $needle.Length)
        # r7 (adversary-453e83b8.json A3): whole, with each number the agent's own text (Test-AgentWhyText)
        if ($null -ne $jid -and (Test-AgentWhyText $rest $Tail) -and (Test-AgentOwnBatchJobId $jid $Token) -and (Test-AgentGatedJobId $jid $Rec $Line)) { return $true }
        $i = $Why.IndexOf($needle, $i + 1, [StringComparison]::Ordinal)
    }
    $false
}

function Test-AgentGatedJobId([string]$JobId, $Rec, [string]$Line) {
    # r6 (adversary-18da6038.json A2): is <JobId> a GATED job for the agent that wrote this receipt line: not a close job (Test-LeaseBatchCloseJobId: the agent makes it light
    # whatever its patterns) and neither light nor stage by Get-GateExemptClass with the WRITER's patterns (Test-AgentLightJobId). $false too when that class cannot be read.
    if (Test-AgentCloseJobId $JobId) { return $false }
    $light = Test-AgentLightJobId $JobId $Rec $Line
    ($null -ne $light) -and -not $light
}

function Get-AgentPublishedPattern($Rec, [string]$Line, [string]$Name) {
    # r6 (adversary-18da6038.json A2): one job pattern the writing agent published in its receipt line (Write-LeaseBatchReceipt: gateExemptJobPattern, gateStageJobPattern).
    # ABSENT (no such member: an agent that predates them), PUBLISHED (text: the pattern), or INVALID (the member is there but is not one JSON string that decodes). The text
    # is read from the line (Get-JsonRawStringMember), never through ConvertFrom-Json's coercion. A line names a member once (Test-VenueJsonMemberNamedTwice), so the
    # record's member is the line's.
    # r8 (adversary-35b95289.json A1): the text only; Test-AgentLightJobId builds the regex under the writer's culture (Test-AgentRegexMatch), and one that does not compile
    # is an unknown class there
    $present = ($null -ne $Rec -and $null -ne $Rec.PSObject -and $null -ne $Rec.PSObject.Properties[$Name])
    if (-not $present) { return [pscustomobject]@{ state = 'ABSENT'; text = $null } }
    # r6 pass 13 (adversary-bd83d992.json A1): published as base64 of the pattern's UTF-16 code units (<name>B64), so the writer's '?' for a non-ASCII byte never changes it
    $p = ConvertFrom-AgentB64Text (Get-JsonRawStringMember $Line $Name)
    if ($null -eq $p) { return [pscustomobject]@{ state = 'INVALID'; text = $null } }
    [pscustomobject]@{ state = 'PUBLISHED'; text = $p }
}

function Get-AgentReceiptJobId($Why, [string]$Tail, [bool]$Exact = $false) {
    # r5 (adversary-1af4fe24.json A1-A3): the job id of an agent receipt's why, which the agent writes as "job=<id><Tail>" (Sync-LeaseBatchForJob, Use-LeaseBatchForJob),
    # LITERAL (never trimmed: the agent's id is $Job.BaseName less '.job', untrimmed). $null when the why is not one string of that shape, or the id is no inbox file's base
    # name: empty (the agent's -JobId is Mandatory), a C0 control or \ / : * " < > | in it ('?' stays: the writer prints a non-ASCII byte as '?'; U+0085, U+2028, U+2029 come
    # back from its ConvertTo-Json \u escapes), or "<id>.job.ps1" longer than one NTFS name component (255 UTF-16 units: the id is at most 247).
    if ($Why -isnot [string] -or -not $Why.StartsWith('job=', [StringComparison]::Ordinal) -or -not $Why.EndsWith($Tail, [StringComparison]::Ordinal) -or $Why.Length -lt 4 + $Tail.Length) { return $null }
    $jid = $Why.Substring(4, $Why.Length - 4 - $Tail.Length)
    if ($jid.Length -lt 1 -or $jid.Length -gt (255 - '.job.ps1'.Length) -or $jid -cmatch '[\x00-\x1F\\/:*"<>|]') { return $null }
    # r7 pass 15 (adversary-12aebb2e.json A5): an EXACT why (the decoded whyB64, Get-AgentReceiptWhy) holds the id's own characters, so a '?' in it is one no file name has
    if ($Exact -and $jid.Contains('?')) { return $null }
    $jid
}

# r5: the agent's own classification of a job id, its regexes VERBATIM (ultra-magnus-agent.ps1; pinned equal by test_venue_lease_batch.py). '$' there also matches before a
# final newline, which Get-AgentReceiptJobId's control-character rule has already refused.
function Test-AgentOwnBatchJobId([string]$JobId, [string]$Token) {
    # Get-LeaseBatchToken -ceq the batch's token
    ($JobId -cmatch '-lb([0-9a-f]{12})$') -and [string]::Equals($Matches[1], $Token, [StringComparison]::Ordinal)
}
function Test-AgentCloseJobId([string]$JobId) {
    # Test-LeaseBatchCloseJobId
    $JobId -cmatch '^lease-batch-close-[A-Za-z0-9._-]*-lb[0-9a-f]{12}$'
}
function Test-AgentLightJobId([string]$JobId, $Rec = $null, [string]$Line = '') {
    # Get-GateExemptClass: light (-GateExemptJobPattern, matched ignoring case as the agent's -match is) or stage ($script:StageGrammarDefault AND -GateStageJobPattern, so an
    # override only narrows). r6 (adversary-18da6038.json A2): with the patterns the WRITING agent published in its receipt line (Get-AgentPublishedPattern), each one it
    # published; the agent's DEFAULTS (below, verbatim) for one it did not (an agent that predates the fields). $null (the class is unknown: the line is no evidence) when a
    # published pattern is unusable or a match runs past its bound. A published pattern is the agent's text after its writer's '?' for a byte outside printable ASCII.
    # r8 (adversary-35b95289.json A2): a line with NEITHER pattern is an agent that predates them, and it may run any override (-GateExemptJobPattern, -GateStageJobPattern),
    # so its defaults say nothing of how it classified a job: an empty light pattern and a stage pattern that matches nothing make every id gated. The agent writes a
    # job-naming reason only for a job it classified gated, so for such a line any id is one it can have written: not light ($false; Test-AgentGatedJobId still refuses a close
    # job). One pattern without the other, or patterns without the culture they were matched under, is no line any agent writes: unknown ($null).
    # r8 (adversary-35b95289.json A1): each pattern is matched under the writer's culture (Get-AgentReceiptCulture, Test-AgentRegexMatch)
    $ex = Get-AgentPublishedPattern $Rec $Line 'gateExemptJobPatternB64'
    $st = Get-AgentPublishedPattern $Rec $Line 'gateStageJobPatternB64'
    if ($ex.state -ceq 'ABSENT' -and $st.state -ceq 'ABSENT') { return $false }
    if ($ex.state -cne 'PUBLISHED' -or $st.state -cne 'PUBLISHED') { return $null }
    $cul = Get-AgentReceiptCulture $Rec $Line
    if ($null -eq $cul) { return $null }
    # r10 (adversary-da922c67.json A1): and under the writer's regex ENGINE. Windows PowerShell 5.1 (.NET Framework) and PowerShell 7 (.NET 8+) classify non-ASCII text
    # differently (\w and U+1C89, the Unicode version; ignore-case equivalences), so a non-ASCII id or pattern is judged only when the line's regexRuntime (the agent's
    # [Environment]::Version) is this process's own (Get-AgentRegexRuntime); on another engine its class is unknown. ASCII text classifies alike on both.
    $rt = Get-JsonRawStringMember $Line 'regexRuntime'
    if ($null -eq $rt -or $rt -cnotmatch '\A(?:0|[1-9][0-9]{0,8})(?:\.(?:0|[1-9][0-9]{0,8})){1,3}\z') { return $null }   # r11 (adversary-e1b95135.json A5): no leading zero
    if (-not [string]::Equals($rt, (Get-AgentRegexRuntime), [StringComparison]::Ordinal) -and (($JobId + $ex.text + $st.text) -cmatch '[^\x00-\x7F]')) { return $null }
    # r11 (adversary-e4237b5d.json A2): and ASCII classifies alike on both engines only under a culture whose ASCII casing is the invariant one. .NET Framework folds case
    # through the culture's own casing and .NET 7+ through an invariant table with tr and az special-cased, so under tr-TR a Windows PowerShell 5.1 agent judged I-render
    # gated where PowerShell 7 reads it light. On another engine a culture that is not ASCII-case-invariant (Test-AgentCultureAsciiCaseInvariant) leaves the class unknown
    if (-not [string]::Equals($rt, (Get-AgentRegexRuntime), [StringComparison]::Ordinal) -and -not (Test-AgentCultureAsciiCaseInvariant $cul)) { return $null }
    try {
        if (Test-AgentRegexMatch $ex.text $JobId ([Text.RegularExpressions.RegexOptions]::IgnoreCase) $cul) { return $true }
        if (-not ($JobId -cmatch '^(playback-attr-3-cuda-stage-[0-9a-f]{12}(-[A-Za-z0-9-]{1,32})?|attr3-stage-smoke-runner-[0-9a-f]{12}-[0-9a-f]{12}|attr3-stage-fixture-(tiny|large)_dual_iso-[0-9a-f]{12})\z')) { return $false }
        return (Test-AgentRegexMatch $st.text $JobId ([Text.RegularExpressions.RegexOptions]::None) $cul)
    } catch { return $null }
}

function ConvertFrom-AgentIsoInstant($Value) {
    # r4 (sol r3b A1): an agent endedUtc as a UTC DateTime, ONLY from the string the agent writes ((Get-Date).ToUniversalTime().ToString("o")): an ISO 8601 date-time with
    # seconds, 0..7 fraction digits and a zone (Z, or +-hh:mm of at most 14:00), every field in range (TryParseExact). Anything else (a DateTime ConvertFrom-Json made, a
    # zone-less stamp, a bare date, an offset such as +00:99, a /Date(ms)/ form) is no instant: $null.
    if ($Value -isnot [string] -or $Value -cnotmatch '\A[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(\.[0-9]{1,7})?(Z|[+-](0[0-9]|1[0-3]):[0-5][0-9]|[+-]14:00)\z') { return $null }
    $o = [DateTimeOffset]::MinValue
    if ([DateTimeOffset]::TryParseExact($Value, "yyyy-MM-dd'T'HH:mm:ss.FFFFFFFK", [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::None, [ref]$o)) { return $o.UtcDateTime }
    $null
}

function Get-LeaseAgentEndClass($Ae) {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1: the batch's end for an agent record from Get-LeaseAgentEnd, compared ordinally: idle -> LEASE_IDLE_ENDED (Set-BatchLeaseIdleEnded,
    # unchanged), other-job -> FOREIGN_JOB_IN_LEASE, any other agent reason -> LEASE_AGENT_ENDED (both through Set-BatchLeaseAgentEnded).
    $r = [string]$Ae.endReason
    if ([string]::Equals($r, 'idle', [StringComparison]::Ordinal)) { return 'LEASE_IDLE_ENDED' }
    if ([string]::Equals($r, 'other-job', [StringComparison]::Ordinal)) { return 'FOREIGN_JOB_IN_LEASE' }
    'LEASE_AGENT_ENDED'
}

function Test-JsonObject($Value) {
    # r5 (adversary r4 pass 3 A1): ONE JSON object, as ConvertFrom-Json (a PSCustomObject) or an in-process um-run (a dictionary) hands it back. Never a collection: PowerShell's
    # member access ENUMERATES one, so `.token` on [{token:..}] answers from inside it.
    $Value -is [System.Collections.IDictionary] -or $Value -is [System.Management.Automation.PSCustomObject]
}

function Get-JsonObjectMember($Object, [string]$Name) {
    # r8 (adversary-cc9275e3.json A2): ONE member of ONE JSON object, exactly as it was published: $null when $Object is not one object (Test-JsonObject) or has no such member.
    # Returned with the unary comma, so an array-valued member stays an array for the caller's assignment (a `$(...)` around the read unrolled ["<instant>"] into the instant).
    if (-not (Test-JsonObject $Object)) { return $null }
    if ($Object -is [System.Collections.IDictionary]) { if ($Object.Contains($Name)) { return , $Object[$Name] }; return $null }
    $p = $Object.PSObject.Properties[$Name]
    if ($null -eq $p) { return $null }
    , $p.Value
}

function Test-JsonObjectHasMember($Object, [string]$Name) {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r11 (adversary-e4237b5d.json A3): does ONE JSON object (Test-JsonObject) carry the member <Name>, whatever its value. Member
    # access answers $null alike for "<Name>": null and for no such member, so a present null was read as absence; presence is read here from the object's own keys
    # (a dictionary's Contains, a PSCustomObject's property, ignoring case as member access does)
    if (-not (Test-JsonObject $Object)) { return $false }
    if ($Object -is [System.Collections.IDictionary]) { return [bool]$Object.Contains($Name) }
    $null -ne $Object.PSObject.Properties[$Name]
}

function Test-LegLeaseStopWritten {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r15 (adversary-f3ceeda6.json A4): is <Stop> (a leg result's admission.leaseStop, ONE object) a stop the agent writes, in a result
    # it writes beside it. Invoke-QueuedJob adds leaseStop only when Get-LeaseBatchJobStop stopped the job: the result's exitCode is then 124, and the stop is { reason; why;
    # stoppedUtc; guardSec = $script:LeaseBatchJobGuardSec (10, pinned by test_venue_lease_batch.py) } with the why Get-LeaseBatchJobStop prints for that reason:
    #   lease-lost  "no active batch lease" or "lease wrapper pid=<pid> exited rc=<rc>"
    #   lease-end   "<rem>s left before until=<until> (guard 10s)" with rem <= 10
    #   demoted     "<gap>s between successful renews > 120s" with gap > 120
    # Each number is the agent's own text with the relation it was written under (Test-AgentWhyText). "0s between successful renews > 120s", a guardSec of 0 or an exit 0
    # is no writer's stop: $false, and the caller treats it as an unusable stop (this lease's own receipt, else LEASE_LOST), never as a stop that outranks the receipt
    # r15 pass 31 (adversary-15247618.json A1, A2): and the stop agrees with the admission it was written beside, and its stamp is the agent's own text:
    #   slotContinuity  "lost" (Invoke-QueuedJob sets it with every stop)
    #   lease-end       the why's until= is the [long] of admission.leaseBatch.untilEpoch (both are the lease's one active until: Get-LeaseBatchAdmission, Get-LeaseBatchJobStop)
    #   lease-lost      the why's wrapper pid is admission.holderPid (the lease's wrapper pid, $l.pid, as Get-LeaseBatchJobStop prints $Lease.pid)
    #   stoppedUtc      read from the result's TEXT (<Text>, Get-VenueJobResult's text) as one JSON string, ISO with a zone (ConvertFrom-AgentIsoInstant): a DateTime
    #                   ConvertFrom-Json made of a zone-less, "+00:99" or "/Date(ms)/" stamp is no evidence. No text, no usable stop
    param($Result, $Stop, [AllowNull()][string]$Text)
    if (-not (Test-JsonObject $Stop)) { return $false }
    $ex = Get-JsonObjectMember $Result 'exitCode'
    if (-not (($ex -is [int] -or $ex -is [long]) -and $ex -eq 124)) { return $false }
    # r16 (adversary-282ba562.json A4): and the result's own flags are the ones Invoke-QueuedJob publishes beside a stop. The stop is written only on its lease-bound branch,
    # after the cancel branch and before the timeout one, and that result carries timedOut, cancelled, queueExpired, orphaned and adopted, each the JSON false. A stop beside
    # cancelled=true or timedOut=true (or with one of them missing or not a boolean) is no stop the agent writes: the caller reads this lease's receipt instead
    foreach ($fl in 'timedOut', 'cancelled', 'queueExpired', 'orphaned', 'adopted') {
        if (-not (Test-JsonObjectHasMember $Result $fl)) { return $false }
        $fv = Get-JsonObjectMember $Result $fl
        if (-not ($fv -is [bool] -and -not $fv)) { return $false }
    }
    $g = Get-JsonObjectMember $Stop 'guardSec'
    if (-not (($g -is [int] -or $g -is [long]) -and $g -eq 10)) { return $false }
    $adm = Get-JsonObjectMember $Result 'admission'
    $sc = Get-JsonObjectMember $adm 'slotContinuity'
    if (-not ($sc -is [string] -and [string]::Equals($sc, 'lost', [StringComparison]::Ordinal))) { return $false }
    # r16 pass 33 (adversary-09c35318.json A5): and the admission is a batch lease's: the agent stops a job at its batch lease's bound only for a job admitted on that lease,
    # and every batch admission, fresh (Open-LeaseBatch's caller) or reused, is mode "lease", label "clear". A stop beside label "exempt-light" or mode "status" is not one
    $am = Get-JsonObjectMember $adm 'mode'
    $al = Get-JsonObjectMember $adm 'label'
    if (-not ($am -is [string] -and [string]::Equals($am, 'lease', [StringComparison]::Ordinal) -and $al -is [string] -and [string]::Equals($al, 'clear', [StringComparison]::Ordinal))) { return $false }
    # r17 (adversary-c40b4f9e.json A3): and the rest of that admission as the writer builds it. Both batch admissions (the reuse in Get-LeaseBatchAdmission and the fresh
    # lease in the gate's lease branch, ultra-magnus-agent.ps1) are state "clear" and exclusive the JSON true, and the stop branch keeps that admission as it was. A stop
    # beside exclusive false (or missing, or not a boolean) or a state other than "clear" sits beside no real batch-lease admission: the caller reads this lease's receipt
    $as17 = Get-JsonObjectMember $adm 'state'
    $ax17 = Get-JsonObjectMember $adm 'exclusive'
    if (-not ($as17 -is [string] -and [string]::Equals($as17, 'clear', [StringComparison]::Ordinal) -and $ax17 -is [bool] -and $ax17)) { return $false }
    # r17 pass 35 (adversary-543f86fd.json A3): and its leaseUntil is its leaseBatch.untilEpoch. Both batch admissions write leaseUntil = $a.until and the leaseBatch's
    # untilEpoch from the same $l.active.until in one expression, so the two agree as one [long] whatever the stop's reason; a stop beside two different untils sits beside
    # no admission the agent writes (the lease-end why's until= is checked against untilEpoch below)
    $lb17 = (Get-AdmissionLeaseBatch $Result).value
    $ue17 = $(if ($null -ne $lb17) { Get-JsonObjectMember $lb17 'untilEpoch' } else { $null })
    $lu17 = Get-JsonObjectMember $adm 'leaseUntil'
    $ut17 = @()
    foreach ($n17 in @($ue17, $lu17)) {
        if (-not ($n17 -is [int] -or $n17 -is [long] -or $n17 -is [double] -or $n17 -is [decimal])) { return $false }
        $d17 = [double]$n17
        if ([double]::IsNaN($d17) -or [double]::IsInfinity($d17) -or $d17 -le 0) { return $false }
        try { $ut17 += [string][long]$d17 } catch { return $false }
    }
    if (-not [string]::Equals($ut17[0], $ut17[1], [StringComparison]::Ordinal)) { return $false }
    if ([string]::IsNullOrEmpty($Text)) { return $false }
    $su = $null
    $doc = $null
    try {
        $opt = [System.Text.Json.JsonDocumentOptions]::new()
        $opt.MaxDepth = 1024; $opt.AllowTrailingCommas = $true; $opt.CommentHandling = [System.Text.Json.JsonCommentHandling]::Skip
        $doc = [System.Text.Json.JsonDocument]::Parse($Text, $opt)
        $e = $doc.RootElement; $okPath = $true
        foreach ($n in 'admission', 'leaseStop', 'stoppedUtc') {
            if ($e.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { $okPath = $false; break }
            $hit = $false
            foreach ($p in $e.EnumerateObject()) { if ([string]::Equals($p.Name, $n, [StringComparison]::OrdinalIgnoreCase)) { $e = $p.Value; $hit = $true; break } }
            if (-not $hit) { $okPath = $false; break }
        }
        if ($okPath -and $e.ValueKind -eq [System.Text.Json.JsonValueKind]::String) { $su = $e.GetString() }
    } catch { $su = $null } finally { if ($null -ne $doc) { $doc.Dispose() } }
    if ($null -eq $su -or $null -eq (ConvertFrom-AgentIsoInstant $su)) { return $false }
    $r = Get-JsonObjectMember $Stop 'reason'
    $why = Get-JsonObjectMember $Stop 'why'
    if ($r -isnot [string] -or $why -isnot [string]) { return $false }
    switch -CaseSensitive ($r) {
        'lease-lost' {
            if ([string]::Equals($why, 'no active batch lease', [StringComparison]::Ordinal)) { return $true }
            $hp = Get-JsonObjectMember $adm 'holderPid'
            if (-not (($hp -is [int] -or $hp -is [long]) -and $hp -gt 0)) { return $false }
            return (Test-AgentWhyText $why ('lease wrapper pid=(?<int_pid>' + [regex]::Escape([string]$hp) + ') exited rc=(?<int_rc>-?[0-9]+)'))
        }
        'lease-end' {
            $lb = (Get-AdmissionLeaseBatch $Result).value
            $ue = $(if ($null -ne $lb) { Get-JsonObjectMember $lb 'untilEpoch' } else { $null })
            if (-not ($ue -is [int] -or $ue -is [long] -or $ue -is [double] -or $ue -is [decimal])) { return $false }
            $ud = [double]$ue
            if ([double]::IsNaN($ud) -or [double]::IsInfinity($ud) -or $ud -le 0) { return $false }
            $ut = $null; try { $ut = [string][long]$ud } catch { return $false }
            return (Test-AgentWhyText $why ('(?<int_rem>-?[0-9]+)s left before until=(?<long_until>' + [regex]::Escape($ut) + ') \(guard (?<int_guard>10)s\)'))
        }
        'demoted' { return (Test-AgentWhyText $why '(?<double_gap>[0-9]+(?:\.[0-9])?)s between successful renews > (?<int_stale>120)s') }
    }
    $false
}

function Get-AdmissionLeaseBatch($Result) {
    # r5 pass 3 (adversary r5 pass 2 A1): from the agent RESULT, never from an admission a caller already read: `$(...)` and a function's return UNROLL a one-element array, so
    # [{label:..,leaseBatch:..}] reached the old reader as the object inside it. The admission is read here by property, which keeps an array an array (MALFORMED below).
    $Admission = $null
    if ($null -ne $Result) {
        if (-not (Test-JsonObject $Result)) { return [pscustomobject]@{ state = 'MALFORMED'; value = $null; type = "result $($Result.GetType().Name)" } }
        if ($Result -is [System.Collections.IDictionary]) { if ($Result.Contains('admission')) { $Admission = $Result['admission'] } }
        else { $ap = $Result.PSObject.Properties['admission']; if ($null -ne $ap) { $Admission = $ap.Value } }
    }
    # r5 (adversary r4 pass 3 A1): admission.leaseBatch read as ONE object or not at all, for every reader in this runner (the open's capability check, its idle bound, the lease
    # end, a leg's lease, the open's cancel reconcile). A leaseBatch published as an array ([{..}], [null, {..}], [[{..}]]) passed the capability check through member enumeration
    # while its own idleSec read ABSENT, so the run fell back to the script default. state: OBJECT (value is it), ABSENT (no admission, no leaseBatch, or JSON null), or MALFORMED
    # (a leaseBatch that is there but is not one object, or an admission that is not one object: value $null, type names what was there). VenueThermalGate.psm1 reads it the same way.
    if ($null -eq $Admission) { return [pscustomobject]@{ state = 'ABSENT'; value = $null; type = $null } }
    if (-not (Test-JsonObject $Admission)) { return [pscustomobject]@{ state = 'MALFORMED'; value = $null; type = "admission $($Admission.GetType().Name)" } }
    $lb = $null
    if ($Admission -is [System.Collections.IDictionary]) { if ($Admission.Contains('leaseBatch')) { $lb = $Admission['leaseBatch'] } }
    else { $p = $Admission.PSObject.Properties['leaseBatch']; if ($null -ne $p) { $lb = $p.Value } }
    if ($null -eq $lb) { return [pscustomobject]@{ state = 'ABSENT'; value = $null; type = $null } }
    if (Test-JsonObject $lb) { return [pscustomobject]@{ state = 'OBJECT'; value = $lb; type = $null } }
    [pscustomobject]@{ state = 'MALFORMED'; value = $null; type = "leaseBatch $($lb.GetType().Name)" }
}

function Get-PublishedIdleBound($LeaseBatch) {
    # r4 (Grok G7 on #817): admission.leaseBatch.idleSec as the running agent published it. ABSENT (an agent that predates the field) is the only case the caller may answer from
    # the agent script's default; a key that is THERE but is not a whole number of seconds in 10..1800 (r17: the agent's range; 0, negative, too large, a string, a double, null) is INVALID: the running
    # agent's bound is then unknown, and the caller fails closed (AGENT_IDLE_BOUND_UNKNOWN), never the repo copy's default.
    # r5 (adversary r4 pass 3 A1): a leaseBatch that is not ONE object (an array whose own properties hold no idleSec) is INVALID too, never ABSENT (Get-AdmissionLeaseBatch).
    $present = $false; $v = $null
    if ($null -ne $LeaseBatch -and -not (Test-JsonObject $LeaseBatch)) { return [pscustomobject]@{ state = 'INVALID'; sec = $null; text = "leaseBatch $($LeaseBatch.GetType().Name)" } }
    if ($LeaseBatch -is [System.Collections.IDictionary]) { if ($LeaseBatch.Contains('idleSec')) { $present = $true; $v = $LeaseBatch['idleSec'] } }
    elseif ($null -ne $LeaseBatch -and $null -ne $LeaseBatch.PSObject.Properties['idleSec']) { $present = $true; $v = $LeaseBatch.idleSec }
    if (-not $present) { return [pscustomobject]@{ state = 'ABSENT'; sec = $null; text = 'absent' } }
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r17 (adversary-c40b4f9e.json A5): the bound's value domain is the agent's own, -LeaseBatchIdleSec's ValidateRange(10, 1800)
    # (ultra-magnus-agent.ps1; pinned equal by test_venue_lease_batch.py), which Get-LeaseBatchAdmission publishes and Update-LeaseBatchHold prints in the idle why. 86400
    # planned parked waits past any idle the agent can run with, and its idle why (bound at most 1800) could then never equal it: outside that range the bound is unknown
    if (($v -is [int] -or $v -is [long]) -and $v -ge 10 -and $v -le 1800) { return [pscustomobject]@{ state = 'VALID'; sec = [int]$v; text = [string]$v } }
    [pscustomobject]@{ state = 'INVALID'; sec = $null; text = $(if ($null -eq $v) { 'null' } else { "$($v.GetType().Name) '$v'" }) }
}

function Get-IdleBoundConfigRefusal([int]$IdleSec, [string]$Source) {
    # r4 (Grok G6 on #817): the in-lease waits this run's own parameters force on a parked lease, against the agent's idle bound. -ProbeIdleMarginSec at or above the bound leaves
    # every in-lease probe no wait at all; a -CooldownSec at or above the bound less that margin sleeps inside the lease with no job past what the agent allows, so the agent
    # releases the lease under every cooldown (one leg a lease, each a fresh lease and a ledger charge, and no churn guard fires: a leg was attempted). Refused, never run.
    if ($ProbeIdleMarginSec -ge $IdleSec) { return "-ProbeIdleMarginSec $ProbeIdleMarginSec is at or above the agent's idle bound ${IdleSec} s ($Source): no in-lease probe could wait at all" }
    if ($CooldownSec -ge $IdleSec - $ProbeIdleMarginSec) { return "-CooldownSec $CooldownSec is at or above the agent's idle bound ${IdleSec} s less -ProbeIdleMarginSec $ProbeIdleMarginSec ($Source): the agent would release the lease as idle during an in-lease cooldown" }
    $null
}

function Get-AgentJobEndTs([long]$ObservedTs, [long]$FloorTs) {
    # r4 (adversary r4 A1): the agent's idle clock restarts when ITS job ended, which is before this runner saw the result (um-run's return, the leg child's own receipt work, the
    # open's liveness cleanup), so the anchor is never the observed instant.
    # r10 (sol r9b 9a56fa7a-A1; supersedes the r4/r6/r7/r8 placement from endedUtc and endedUtc - startedUtc): the agent times its idle release on ITS wall clock and starts it
    # AFTER the job ends (ultra-magnus-agent.ps1: `lastActivity = Get-Date` after Invoke-QueuedJob and at the park, `(Get-Date) - $b.lastActivity` in Update-LeaseBatchHold),
    # so a step of that clock DURING the job leaves the release at the job's real end plus idleSec, while every agent stamp the runner can read moves with the step: a +90 s
    # correction during a 100 s job placed the end 80 s late and the next wait 20 s past the release. No agent wall-clock difference is evidence of when the job ended. The
    # earliest end this host's monotonic clock can prove is the job's send ($FloorTs, never after the observation), so that is the anchor: the job's queue, runtime and the
    # child's own work after it are all spent from the allowance. Giving back a long job's runtime needs an agent-published monotonic runtime (successor
    # BACHELOR-AGENT-REDEPLOY-IDLESEC-1).
    [long][Math]::Min($ObservedTs, $FloorTs)
}

function Set-BatchLeaseIdleEnded($B, $Ie, [string]$LegName, [string]$DetailTail, [string]$LogWhy, [switch]$AppendDetail) {
    # r4 (Grok G9 on #817; adversary r4 A2): the ONE place a batch is typed LEASE_IDLE_ENDED, whichever site found the agent's idle release (the probe's receipt read, the batch end
    # after a room-short loop top, a leg that ran off the lease). Every site gets the same three things: the lease's end clamped to the agent's endedUtc (read through
    # ConvertTo-AgentUtc, never [string]), the reason and detail, and the LEASE_IDLE_ENDED log line (best effort: a log failure cannot turn the typed end into BATCH_ERROR).
    $ieAt = ConvertTo-AgentUtc $Ie.endedUtc
    if ($null -ne $ieAt -and $null -ne $script:leaseEnd -and $ieAt -lt $script:leaseEnd) { $script:leaseEnd = $ieAt; $B.leaseEndUtc = $ieAt.ToString('o') }
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r4 (adversary-dbbb696e.json A4 sibling): the recorded end never precedes the recorded start, as Set-BatchLeaseAgentEnded's
    if ($null -ne $script:leaseEnd -and $null -ne $script:leaseStartUtc -and $script:leaseEnd -lt $script:leaseStartUtc) { $script:leaseEnd = $script:leaseStartUtc; $B.leaseEndUtc = $script:leaseEnd.ToString('o') }
    # r7 (pass 10 A8 sibling): an endedUtc that is not one JSON string is named as such (Format-AgentEndedUtcText), never printed empty
    $ieText = Format-AgentEndedUtcText $Ie.endedUtc
    $what = "the agent released lease $($B.leaseId) as idle (endedUtc=$ieText heldSec=$($Ie.heldSec) why=$($Ie.why)) $DetailTail"
    $B.endReason = 'LEASE_IDLE_ENDED'
    $script:agentEndTyped = $Ie   # r5 (adversary-1af4fe24.json A4): the record this end was typed from, attached at the close as it is
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r4 (sol r3b A4 sibling): the agent's text stays on one physical line, in the detail and the line, as Set-BatchLeaseAgentEnded's
    $B.endDetail = $(if ($AppendDetail -and $B.endDetail) { "$($B.endDetail); $what" } else { $what }) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?'
    $g = @{ endedUtc = $ieText -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?'; heldSec = ([string]$Ie.heldSec) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?' }
    LogBest "LEASE_IDLE_ENDED batch=$($B.batch) leg=$($LegName -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?') lease=$($B.leaseId -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?') endedUtc=$($g.endedUtc) heldSec=$($g.heldSec) ($LogWhy)"
}

function Set-BatchLeaseAgentEnded($B, $Ae, [string]$LegName, [string]$DetailTail, [string]$LogWhy, [switch]$AppendDetail) {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1: the ONE place a batch is typed FOREIGN_JOB_IN_LEASE or LEASE_AGENT_ENDED (an agent end that is not idle), shaped like
    # Set-BatchLeaseIdleEnded: the lease's end clamped to the agent's endedUtc (ConvertTo-AgentUtc, never [string]), the reason and detail (the agent's endReason, endedUtc, heldSec
    # and why: for other-job the foreign job), and one best-effort log line. No exit code and no stop: the run goes on to the next batch, as a room-short end does.
    # adversary-3e8ec199.json A3: the end is a COMPLETED release only when the agent's Stop-QuietLease saw the wrapper exit (wrapperRc, a [string] exit code; 'still-running'
    # or absent is not). Unconfirmed, the batch still ends (the agent holds the lease for this batch no longer: Close-LeaseBatch cleared it), but the lease's end is not moved,
    # the detail and the line say so, and the close job is still sent.
    # adversary-3e8ec199.json A4: the agent's endedUtc is on the AGENT's clock, so the clamp never moves the end past this runner's own READ of the receipt ($agentEndReadUtc,
    # taken in Get-LeaseAgentEnd at the read; adversary-3bfddea5.json A6) nor, applied LAST so it wins over a clock stepped back, before this lease's recorded start
    # ($leaseStartUtc, the ledger's start): the clamp only ever LOWERS the end (as Set-BatchLeaseIdleEnded's does), to a point inside the interval this runner recorded.
    # The batch's close job is sent as for every other end (the base close: Set-BatchLeaseIdleEnded and LEASE_LOST send it too).
    # r2 (adversary-410115c1.json A5): the agent writes endedUtc as an ISO 8601 round-trip stamp ((Get-Date).ToUniversalTime().ToString("o")), which ConvertFrom-Json hands back
    # as a DateTime. Only that, or a string with a date, a time and a zone, is an instant: a bare date ("12/15/2026") parses as midnight, so it is no instant (nothing is moved,
    # and the text shows what the agent published).
    # r3 (adversary-96f443ea.json A3): a zone-less "2026-12-15T07:06:00" is no instant either.
    # r4 (sol r3b A1): ConvertFrom-Json also made zoned DateTimes of "+00:99" and "/Date(ms)/" stamps, so a DateTime is never trusted: endedUtc is the raw string of the
    # receipt line (Test-LeaseAgentEndUsable), read strictly (ConvertFrom-AgentIsoInstant)
    $aeAt = ConvertFrom-AgentIsoInstant $Ae.endedUtc
    $cls = Get-LeaseAgentEndClass $Ae
    # r2 (adversary-410115c1.json A3): every agent-written field this helper prints is one physical line (a control character, a newline among them, becomes '?'), so each log
    # event stays one line with its UTC prefix, in the detail too
    $f = @{}; foreach ($k in 'endReason', 'why', 'heldSec', 'wrapperRc', 'releaseRc', 'endedUtc') { $f[$k] = ([string]$Ae.$k) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?' }
    # r7 pass 15 (adversary-12aebb2e.json A7): the why printed is the line's, where the writer's '?' stands for any non-ASCII character, so "caf?" names cafe-acute and
    # cafe-grave alike; when the agent wrote its exact why (whyB64, the text the record was judged by) that is printed too, so the event names the one job it decoded
    # r9: -creplace (an ignore-case class keeps U+212A, the Kelvin sign, as 'k'), so only the base64 alphabet is printed
    if ((Test-AgentWhyExact $Ae) -and $Ae.whyB64 -is [string]) { $f['why'] = "$($f['why']) (whyB64=$(([string]$Ae.whyB64) -creplace '[^A-Za-z0-9+/=]', '?'))" }
    # adversary-3bfddea5.json A8: a whole Int32 exit code, as Stop-QuietLease's $p.ExitCode writes it (\z: no trailing newline; TryParse: no 2147483648)
    $wrc = 0
    # r7 pass 15 (adversary-12aebb2e.json A4): and the writer's own text for it ([string]$Stop.rc: no "000", "-0" or "+0"), Test-AgentNumberText
    # r9 (adversary-80378a1c.json A2): and the agent's own release call answered 0 (releaseRc "0": Stop-QuietLease's [string] of `lease release`'s rc). A wrapper that
    # had exited BEFORE Stop-QuietLease ran gets no release call and no process-tree stop (releaseRc "not-needed", wrapperRc its exit code), and the lease's holder may
    # be a live child of that wrapper (Test-QuietLeaseOwnerPid admits one), so its exit code is no evidence the slot was given back; neither is a release call that did
    # not complete ("not-done (...)") or failed. Unconfirmed: the lease's end is not moved and the event says so
    $released = ($Ae.wrapperRc -is [string] -and $Ae.wrapperRc -cmatch '\A-?[0-9]{1,10}\z' -and [int]::TryParse($Ae.wrapperRc, [Globalization.NumberStyles]::AllowLeadingSign, [Globalization.CultureInfo]::InvariantCulture, [ref]$wrc) -and
        (Test-AgentNumberText $Ae.wrapperRc 'int') -and $Ae.releaseRc -is [string] -and [string]::Equals($Ae.releaseRc, '0', [StringComparison]::Ordinal))
    # r4 (sol r3b, pass 3 A5): the start floor applies to the RESULTING end, not to the candidate: an end an earlier on-lease result already set before the start (a host clock
    # stepped back) is raised to the start, so the recorded end never precedes the recorded start
    if ($released -and $null -ne $aeAt -and $null -ne $script:leaseEnd) {
        $clampAt = $aeAt
        if ($null -ne $script:agentEndReadUtc -and $clampAt -gt $script:agentEndReadUtc) { $clampAt = $script:agentEndReadUtc }
        $newEnd = $(if ($clampAt -lt $script:leaseEnd) { $clampAt } else { $script:leaseEnd })
        if ($null -ne $script:leaseStartUtc -and $newEnd -lt $script:leaseStartUtc) { $newEnd = $script:leaseStartUtc }
        if ($newEnd -ne $script:leaseEnd) { $script:leaseEnd = $newEnd; $B.leaseEndUtc = $newEnd.ToString('o') }
    }
    # adversary-dbbb696e.json A4: the floor holds on EVERY agent end, an unconfirmed release too (that one never lowers the end, but an earlier on-lease result may have)
    if ($null -ne $script:leaseEnd -and $null -ne $script:leaseStartUtc -and $script:leaseEnd -lt $script:leaseStartUtc) { $script:leaseEnd = $script:leaseStartUtc; $B.leaseEndUtc = $script:leaseEnd.ToString('o') }
    # the agent's instant as ISO UTC (ConvertFrom-Json hands a DateTime back, which interpolates in a culture format with no zone and no fraction); as published when unreadable
    # r7 (pass 10 A8): an endedUtc that is not one JSON string (Test-LeaseAgentEndUsable leaves $null for it) is named as such, never printed empty
    $aeText = $(if ($null -ne $aeAt) { $aeAt.ToString('o') } else { Format-AgentEndedUtcText $Ae.endedUtc })
    $rel = $(if ($released) { "release=confirmed wrapperRc=$($f.wrapperRc) releaseRc=$($f.releaseRc)" } else { "release UNCONFIRMED (wrapperRc=$($f.wrapperRc) releaseRc=$($f.releaseRc)): the venue may still be held, the agent's endedUtc does not move the lease's end" })
    $what = "the agent ended lease $($B.leaseId) (endReason=$($f.endReason) endedUtc=$aeText heldSec=$($f.heldSec) why=$($f.why); $rel) $DetailTail"
    $B.endReason = $cls
    $script:agentEndTyped = $Ae   # r5 (adversary-1af4fe24.json A4): the record this end was typed from, attached at the close as it is
    # r4 (sol r3b A4): the WHOLE detail is one physical line, the text it is appended to too (an off-lease leg's $leaseWhy carries the leg result's raw leaseId, slotContinuity
    # and error ahead of the sanitized tail)
    $B.endDetail = $(if ($AppendDetail -and $B.endDetail) { "$($B.endDetail); $what" } else { $what }) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?'
    $tag = $(if ($cls -ceq 'FOREIGN_JOB_IN_LEASE') { "foreignJob=$($f.why)" } else { "agentReason=$($f.endReason)" })
    LogBest "$cls batch=$($B.batch) leg=$($LegName -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?') lease=$(([string]$B.leaseId) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?') endedUtc=$aeText heldSec=$($f.heldSec) $tag release=$(if ($released) { 'confirmed' } else { 'unconfirmed' }) ($LogWhy)"
}

# r4 (Grok G6 on #817): the run's own in-lease waits are checked against the agent's idle bound BEFORE any lease is asked for (the agent script's default here: the running
# agent's published bound is read once a lease is in hand and checked again there). Nothing is submitted, claimed or written on a refusal.
$preIdleSec = Get-AgentLeaseBatchIdleSec (Join-Path $here '..\bachelor\ultra-magnus-agent.ps1')
if ($null -ne $preIdleSec) {
    $preIdleRefusal = Get-IdleBoundConfigRefusal $preIdleSec 'the agent script default'
    if ($preIdleRefusal) { [Console]::Error.WriteLine("BATCH_REFUSED IDLE_BOUND_CONFIG_REFUSED $preIdleRefusal (before any lease: nothing submitted)"); try { Complete-VenueProcess -ExitCode 15 } catch { }; exit 15 }
}

$pending = [System.Collections.Generic.List[object]]::new()
foreach ($p in $plan) { $pending.Add($p) }
# r5 (V-01, Invoke-VenueChain's r4 rule): leg name -> the first FOREIGN_FLOOR line any probe of that leg printed, in any attempt or batch. Sticky: a leg
# once seen contended is COOLDOWN_UNMET (uncounted) whatever a later QUIET probe reads; it never carries into the next leg.
$legForeign = @{}
# item 10: leg name -> its thermal gate state (first heat read, first hot reading in this batch, the wait, skips so far)
$legThermal = @{}
# item 11: is this leg an UNPACED CPU leg? Its backend as planned, and the preflight's judged spec bytes (never a second read here); a leg the preflight did not record is not unpaced
function Test-LegUnpacedCpu($Leg) {
    $k = Get-SpecDigestKey ([string]$Leg.spec)
    # the backend the leg RUNS: the planned one, else (a scalar call with no -Backend) the first its spec lists, as Invoke-VenueLeg resolves it
    $be = $(if (-not [string]::IsNullOrWhiteSpace([string]$Leg.backend)) { [string]$Leg.backend } elseif ($script:SpecFirstBackend.ContainsKey($k)) { $script:SpecFirstBackend[$k] } else { '' })
    # adversary-b51c2634.json A1: the runner's own backend checks (ValidateSet, -notin the spec's backends) compare with PowerShell's culture-aware -eq, so a spelling with an ignorable
    # character ('c' + U+00AD + 'pu') runs as CPU; the class is decided on the canonical name that comparison resolves to, so the leg that RUNS on cpu is the leg that is gated
    $beCanon = @('cuda', 'cpu') | Where-Object { $_ -eq $be } | Select-Object -First 1
    if ($null -ne $beCanon) { $be = [string]$beCanon }
    Test-VenueUnpacedCpuLeg -Backend $be -Unpaced $(if ($script:SpecUnpaced.ContainsKey($k)) { $script:SpecUnpaced[$k] } else { $null })
}
# r4: whole seconds since the leg's first hot reading in this batch, on the monotonic clock, read NOW (so a site that logs or sleeps reads it again afterwards)
function Get-ThermalElapsedSec($Th, [switch]$Ceiling) {
    if ($null -eq $Th.firstHotUtc) { return 0 }
    Get-VenueThermalElapsedSec -FirstHotTimestamp $Th.firstHotTs -NowTimestamp ([Diagnostics.Stopwatch]::GetTimestamp()) -Ceiling:$Ceiling
}
$results =[System.Collections.Generic.List[object]]::new()
$batches = [System.Collections.Generic.List[object]]::new()
$exitCode = 0
$stopReason = $null
$legBudget = $LegBudgetSec
$agentIdleSec = $null      # r3 (Grok G1): the agent's LeaseBatchIdleSec, read once a lease is in hand (Get-AgentLeaseBatchIdleSec)
$idleZeroLegRun = 0        # r3 (Grok G1): consecutive batches that ended LEASE_IDLE_ENDED with no leg launched
$idleAnchorTs = $null      # r3 pass 2 (adversary A1): monotonic instant of the last agent job seen to end under the batch lease (Get-IdleAllowanceSec)
$probeIdleCap = 0
$script:guardBudget = $null   # r3: the content guard's bound while one is in force (New-GuardBudget)
$batchNo = 0
# LEASE-BATCH-RECEIPT-PERSIST-FAILURE-REPORTING-1 (Dot B6 on #684): a receipt file the run cannot write (batches.jsonl or batch-NN.json occupied by a directory, a held or full disk) is a
# RESULT, not a throw. Each write is tried on its own; a failure keeps the in-memory row ($batches) and its error here, is logged once as RECEIPT_PERSIST_FAILED file=<path> reason=<msg>,
# and reaches the summary (receiptPersistFailures) and the exit code (13 when nothing worse was selected), so the summary is never skipped and a lost receipt is never exit 0.
$script:receiptPersistFailures = [System.Collections.Generic.List[object]]::new()
# adversary r4 A1/A2 (the class of the rewrite alias): an accepted input (the next leg's spec, the plan) can become a link to a receipt file in the window between the last alias guard and ANY receipt
# write, most easily inside the diagnostic of the write before it. So every receipt write asks first (this is the one function they all go through), a location hit skips the write and turns the
# suppression on (Test-OpenOutputAlias's rule: nothing more goes into -RunDir), and the hit is STICKY ($script:receiptGuardHit): the next batch's claim guard re-reports it even if the link
# is gone by then, so no probe, leg or write follows an alias that was seen. A content hit is no alias: the write goes on. Writes to stderr only (never the output stream).
# r5 (opus r4b B1 = sol r4b B1; folds LEASE-BATCH-FINAL-RECEIPT-ALIAS-EXIT-1): a skipped write recorded nothing, and only the next batch's claim guard read the saved hit, so on the final
# batch (or a deadline path's) the run ended exit 0 with no receipt on disk. Every suppressed receipt write is now a typed receiptPersistFailures entry (Add-SuppressedReceipt), and a hit
# no claim guard consumed is the run's typed stop in Write-RunSummary. An input that cannot be opened (INPUT_VANISHED / INPUT_UNREADABLE) is no alias: the receipts are written, and the
# hit is still kept, so the run ends on it, never exit 0.
$script:receiptGuardHit = $null; $script:receiptGuardActive = $false
function Add-SuppressedReceipt([int]$Batch, [string]$Path, $Hit = $script:suppressionHit, [string]$Detail = '') {
    $hr = $(if ($Hit) { Get-HitRefusal $Hit } else { 'RUN_OUTPUT_ALIASED', 0, 'an accepted input is a runner output' })
    $reason = "WRITE_SUPPRESSED $($hr[0])$(if ($hr[1] -gt 0) { " item=$($hr[1])" }): $($hr[2] -replace '\s+', ' ') $(if ($Detail) { "($($Detail -replace '\s+', ' '); this receipt file only)" } else { '(nothing more is written into -RunDir)' })"
    $script:receiptPersistFailures.Add([ordered]@{ batch = $Batch; file = $Path; reason = $reason; suppressedBy = $hr[0] })
    [Console]::Error.WriteLine("BATCH_RECEIPT_WRITE_SKIPPED batch=$Batch file=$Path reason=$reason")
}
function Test-ReceiptWriteSuppressed([int]$Batch, [string]$Path) {
    if (-not $script:RunOutputAliased) {
        # r12 (#704 merge): locations and manifests only, no artifact hash (Get-InputContentRefusal reads $script:receiptGuardActive)
        $script:receiptGuardActive = $true
        try { $guardHit = Get-InputOutputRefusal } finally { $script:receiptGuardActive = $false }
        if (-not (Test-AliasHit $guardHit)) {
            # r5b pass 2 (adversary A1): a content hit is kept too (a staged manifest gone after the final leg is BUILD_NOT_STAGED there), so no hit seen here is dropped
            if ($guardHit -and -not $script:receiptGuardHit) {
                $script:receiptGuardHit = $guardHit
                [Console]::Error.WriteLine("BATCH_RECEIPT_$(if ($guardHit.kind -ceq 'output') { 'OUTPUT_UNRESOLVED' } elseif ($guardHit.kind -ceq 'unresolved') { 'INPUT_UNRESOLVED' } else { 'INPUT_CHANGED' }) batch=$Batch reason=$($guardHit.code) item=$($guardHit.item) $($guardHit.why) (no alias: the receipt is still written$(if ($guardHit.kind -ceq 'output') { ' when its own file reaches no accepted input' }); the run ends on it)")
            }
            # r6 (sol r5b B1 = Dot A1; RPF-06): an output that could not be inspected says no input is a runner output, so the receipts are not all suppressed: each write is asked about its
            # own file, and batch.log too (every diagnostic below appends there). batch.log reaching an input, or not resolving, turns the suppression on as an alias would.
            # r6 pass 3 (adversary r6 pass 2 A1, sibling): an input that did not resolve was never compared with the outputs either, so its hit is asked file by file the same way
            # r9 (sol r8 B1; RPF-10): batch.log's OWN typed hit is the refusal (Register-WriteRefusal: the suppression's hit, and the stop's when it is an alias), never the earlier overall
            # hit with batch.log's sentence attached: a batch.log that IS the accepted spec, plan or manifest is LEG_SPEC / LEG_PLAN / BUILD_MANIFEST_IS_RUN_OUTPUT, not OUTPUT_ZONE_UNRESOLVED
            if ($guardHit -and ($guardHit.kind -ceq 'output' -or $guardHit.kind -ceq 'unresolved') -and $script:batchLog) {
                $lh = Get-WriteDestinationHit $script:batchLog
                if ($lh) {
                    [Console]::Error.WriteLine("BATCH_OUTPUT_UNVOUCHED batch=$Batch reason=$((Get-HitRefusal $lh)[0]) $($lh.why) (batch.log: nothing more is written into -RunDir; overall guard hit $($guardHit.code))")
                    Register-WriteRefusal $script:batchLog $lh; Add-SuppressedReceipt $Batch $Path
                    return $true
                }
            }
            # r7 pass 2 (adversary r7 A1): only a receipt file that will not resolve itself is this file's alone; one that IS an accepted input (or may be, an input that is there will not
            # resolve) is an alias found by a writer: the suppression turns on for every write and the hit is kept (Register-WriteRefusal, the write guard's own path).
            # r9 (sol r8 B2; RPF-11): whatever the overall hit (none, content, output or unresolved): a destination that will not resolve says nothing about any input or any other file, so
            # only its own write is suppressed, typed by its own hit; the sibling receipt and the summary line are still written. It is no stop of its own: the lost receipt is exit 13.
            $dh = Get-WriteDestinationHit $Path
            if ($dh -and $dh.kind -ceq 'output') { Add-SuppressedReceipt $Batch $Path $dh 'its own destination'; return $true }
            if ($dh) { Register-WriteRefusal $Path $dh; Add-SuppressedReceipt $Batch $Path; return $true }
            return $false
        }
        $script:receiptGuardHit = $guardHit; $script:suppressionHit = $guardHit
        $script:RunOutputAliased = $true; $script:batchLog = $null
    }
    Add-SuppressedReceipt $Batch $Path
    $true
}
function Write-ReceiptFile([int]$Batch, [string]$Path, [scriptblock]$Write) {
    $script:receiptFileWritten = $false   # not a return value: L writes its line to the output stream, which a captured return would swallow
    if (Test-ReceiptWriteSuppressed $Batch $Path) { return }
    try { & $Write; $script:receiptFileWritten = $true } catch {
        $why = ($_.Exception.Message -replace '\s+', ' ')
        $script:receiptPersistFailures.Add([ordered]@{ batch = $Batch; file = $Path; reason = $why })
        LogBest "RECEIPT_PERSIST_FAILED file=$Path reason=$why"
    }
}
function Write-BatchReceipt([System.Collections.IDictionary]$B) {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r11 (adversary-e4237b5d.json A4 sibling): batch-NN.json and each batches.jsonl line are ONE object whatever the caller's
    # $PSDefaultParameterValues says (ConvertTo-Json:AsArray wrapped them in an array): empty in this scope, which the write blocks below run under
    $PSDefaultParameterValues = @{}
    $B.endedUtc = [DateTime]::UtcNow.ToString('o')
    $rec = [pscustomobject]$B
    $perBatch = Join-Path $RunDir ('batch-{0:00}.json' -f $B.batch); $jsonl = Join-Path $RunDir 'batches.jsonl'
    if ($script:RunOutputAliased) {
        [Console]::Error.WriteLine("BATCH_RECEIPT_NOT_WRITTEN batch=$($B.batch) (an accepted input is a runner output; nothing more is written into -RunDir) $($rec | ConvertTo-Json -Compress -Depth 8)"); $batches.Add($rec)
        foreach ($f in $perBatch, $jsonl) { Add-SuppressedReceipt $B.batch $f }   # r5: both lost receipts are named in the summary
        return
    }
    $batches.Add($rec)   # the in-memory row first: the summary reports it whatever the files do
    # adversary r1 A1: the diagnostic of one failed write is itself a log line that can fail and bump logWriteFailures, so every serialization takes the live count (the callers snapshot it
    # before this function), and the overwritable batch-NN.json is written once more when a later diagnostic bumped it (the append-only jsonl line is the only one that cannot be).
    $snap = @{ perBatch = -1 }
    $putPerBatch = { $rec.logWriteFailures = $script:logWriteFailures; $snap.perBatch = $script:logWriteFailures; [IO.File]::WriteAllText($perBatch, ($rec | ConvertTo-Json -Depth 8) + "`n", [Text.UTF8Encoding]::new($false)) }
    Write-ReceiptFile $B.batch $perBatch $putPerBatch
    $perBatchOk = $script:receiptFileWritten
    Write-ReceiptFile $B.batch $jsonl { $rec.logWriteFailures = $script:logWriteFailures; Add-Content -LiteralPath $jsonl -Value ($rec | ConvertTo-Json -Compress -Depth 8) -ErrorAction Stop }
    if ($perBatchOk -and $snap.perBatch -ne $script:logWriteFailures) { Write-ReceiptFile $B.batch $perBatch $putPerBatch }   # guarded like every receipt write, right before the write
}
# BACHELOR-DEDICATED-CAPS-RUNNER-1: the caps are Bachelor's heavy-slot.lease.json (the owner moves them), so they are READ, not mirrored: one light exempt job
# (GateExemptJobPattern ^venue-quiet-probe-: no lease, no slot, no venue claim) prints the file; anything unreadable or invalid is the old constants (the tightest ever
# set), typed capsSource=fallback.
$capsProbeId = New-VenueCapsProbeId
$capsProbe = Submit-AgentJob $capsProbeId ("`$p = 'C:\Users\layib\.claude\ops\heavy-slot.lease.json'`r`nif (Test-Path -LiteralPath `$p -PathType Leaf) { [IO.File]::ReadAllText(`$p) } else { 'HEAVY_SLOT_LEASE_JSON_MISSING' }") 60 180
$capsText = ''; $capsWhy = $null
if ($capsProbe.outcome -cne 'RECEIPT' -or $null -eq $capsProbe.result) { $capsWhy = "probe-$($capsProbe.outcome)" }
elseif ($capsProbe.result.exitCode -ne 0) { $capsWhy = "probe-exit-$($capsProbe.result.exitCode)" }
else { $capsText = (@($capsProbe.result.stdout) -join "`n").Trim() }
$caps = Get-VenueLeaseCaps -Text $capsText -WindowSec $LeaseBudgetWindowSec
if ($capsWhy) { $caps = [pscustomobject]@{ source = 'fallback'; reason = $capsWhy; cooldownSec = 1800; budgetSec = 5400; capSec = 2700 } }
$eff = Resolve-VenueLeaseCaps -Caps $caps -CooldownSec $LeaseCooldownSec -CooldownExplicit $cooldownExplicit -BudgetSec $LeaseBudgetSec -BudgetExplicit $budgetExplicit -CapSec $LeaseCapSec -AllowRelax (-not $umRunIsReal)
if (-not $eff.ok) { Stop-Usage $eff.error }
if ($eff.capSec -lt 60) { Stop-Usage "the lease cap is $($eff.capSec) s (caps source=$($caps.source)): no leg fits in a lease" }
if ($eff.budgetSec -lt $eff.capSec) { Stop-Usage "the lease budget $($eff.budgetSec) s is under the lease cap $($eff.capSec) s: no lease could ever open (caps source=$($caps.source))" }
$LeaseCooldownSec = $eff.cooldownSec; $LeaseBudgetSec = $eff.budgetSec; $LeaseCapSec = $eff.capSec
$capsReceipt = [ordered]@{ capsSource = $caps.source; capsCooldownSec = $LeaseCooldownSec; capsBudgetSec = $LeaseBudgetSec; capsCapSec = $LeaseCapSec; capsFallbackReason = $caps.reason; capsProbeJobId = $capsProbeId }
L "CAPS source=$($caps.source) cooldownSec=$LeaseCooldownSec budgetSec=$LeaseBudgetSec capSec=$LeaseCapSec windowSec=$LeaseBudgetWindowSec probeJob=$capsProbeId$(if ($caps.reason) { " fallbackReason=$($caps.reason)" }) (Bachelor's heavy-slot.lease.json$(if ($caps.source -ceq 'fallback') { ' unread: the old constants apply' }))"
# Every lease a lease-batch run on this host took on this venue in the last budget window plus cooldown, read once at the run's start (CAPS b and c).
$leases = [System.Collections.Generic.List[object]]::new()
foreach ($l in @(Read-VenueLeaseLedger -Venue $Venue -ClaimDir $ClaimDir -SinceUtc $t0.AddSeconds(-($LeaseBudgetWindowSec + $LeaseCooldownSec)))) { $leases.Add($l) }
function Set-Stop([string]$Reason, [int]$Code) { $script:stopReason = $Reason; if ($script:exitCode -eq 0 -or $script:exitCode -eq 7) { $script:exitCode = $Code } }
function Add-Result([object]$Leg, [string]$Status, [hashtable]$Extra) {
    $r = [ordered]@{ name = $Leg.name; spec = $Leg.spec; backend = $Leg.backend; status = $Status }
    if ($legPlanMode) { $r.arm = $Leg.arm; $r.sourceCommit = $Leg.sourceCommit; $r.buildManifestSha256 = $Leg.buildManifestSha256 }
    foreach ($k in $Extra.Keys) { $r[$k] = $Extra[$k] }
    $results.Add([pscustomobject]$r)
}
# r3 (opus r2b H3): the end of a run in ONE place, so no stop can skip a part of it: the legs never started are NOT_RUN, a receipt that could not be written is never an exit 0, and
# LEASE_BATCH_RESULT is printed (and tried on batch.log). The normal end and an input-is-output refusal once a batch receipt exists both call it.
function Write-RunSummary {
    # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r11 (adversary-e4237b5d.json A4 class sweep): the LEASE_BATCH_RESULT=<json> line is ONE object whatever a caller's
    # $PSDefaultParameterValues says (ConvertTo-Json:AsArray wrapped it in an array; EscapeHandling changed its text): empty in this function's scope
    $PSDefaultParameterValues = @{}
    # r5 (opus r4b B1): a hit the receipt guard saw that no later claim guard consumed (the final batch's, a deadline path's) is the run's typed stop, as that guard would have made it.
    # A stopping code already selected (3, 9, 12, ...) keeps its meaning; the suppressed receipts are in receiptPersistFailures either way.
    # r7: and a write the write guard refused (Test-RunDirWrite keeps its hit there too), including one refused below, while the summary is written
    $guardStop = {
        if ($script:receiptGuardHit -and ($script:exitCode -eq 0 -or $script:exitCode -eq 7)) {
            $hr = Get-HitRefusal $script:receiptGuardHit
            Set-Stop $hr[0] 2
            [Console]::Error.WriteLine("BATCH_RECEIPT_GUARD_STOP reason=$($hr[0])$(if ($hr[1] -gt 0) { " item=$($hr[1])" }) $($hr[2]) (seen while a batch receipt was written; no later guard consumed it)")
        }
    }
    & $guardStop
    foreach ($leg in $pending) { Add-Result $leg 'NOT_RUN' @{ verdict = $(if ($script:stopReason) { $script:stopReason } else { 'NOT_RUN' }); reason = 'run-stopped' }; LogBest "LEG $($leg.name) NOT_RUN $($script:stopReason) reason=run-stopped" }
    $pending.Clear()
    # r7 (key3 opus r6 = sol r6 B1; RPF-08): the result line's destination is asked about BEFORE the summary is serialized, so a refusal (batch.log is an accepted input, or one will not
    # resolve) is in the stop the summary reports; with the writes suppressed only a TEMP redirect is appended to
    $logOk = $(if ($script:RunOutputAliased) { [bool]$script:batchLog } else { Test-RunDirWrite $batchLog })
    & $guardStop
    # A receipt that could not be written is never an exit 0 (13 replaces only a clean 0: every code the outcome selected, 7 included, keeps its own meaning).
    if ($script:receiptPersistFailures.Count -gt 0 -and $script:exitCode -eq 0) { $script:exitCode = 13; $script:stopReason = 'RECEIPT_PERSIST_FAILED' }
    $summary = [ordered]@{
        schema = 'mlv-app/venue-lease-batch-result/v1'; venue = $Venue; runDir = $RunDir; startedUtc = $t0.ToString('o'); finishedUtc = [DateTime]::UtcNow.ToString('o')
        exitCode = $script:exitCode; stopReason = $script:stopReason; capsSource = $capsReceipt.capsSource; logWriteFailures = $script:logWriteFailures; receiptPersistFailures = @($script:receiptPersistFailures); legs = @($results)
        ran = @($results | Where-Object { $_.status -ceq 'RAN' }).Count; counted = @($results | Where-Object { $_.status -ceq 'RAN' -and $_.counted }).Count
        failed = @($results | Where-Object { $_.status -ceq 'LEG_FAILED' }).Count; notRun = @($results | Where-Object { $_.status -ceq 'NOT_RUN' }).Count
        leaseExpired = @($results | Where-Object { $_.status -ceq 'LEASE_EXPIRED' }).Count
        leaseExpiredKillUnconfirmed = @($results | Where-Object { $_.status -ceq 'LEASE_EXPIRED' -and $_.class -ceq 'LEASE_EXPIRED_KILL_UNCONFIRMED' }).Count   # VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1: of leaseExpired, the legs whose lease-end kill was not confirmed
        thermalSkipped = @($results | Where-Object { $_.status -ceq 'THERMAL_HOT_SKIPPED' }).Count
        batches = @($batches | ForEach-Object { [ordered]@{ batch = $_.batch; token = $_.token; leaseId = $_.leaseId; endReason = $_.endReason; legsAttempted = $_.legsAttempted; legsRan = $_.legsRan; legsCounted = $_.legsCounted; retries = $_.retries } })
    }
    if ($script:outputRedirect) { $summary.outputRedirect = $script:outputRedirect }
    if ($legPlanMode) { $summary.legPlan =[ordered]@{ path = $planRecord.legPlan; order = $PlanOrder; arms = $planRecord.arms; builds = @($planRecord.builds | ForEach-Object { $_.sourceCommit }) } }
    $resultLine = 'LEASE_BATCH_RESULT=' + ($summary | ConvertTo-Json -Compress -Depth 6)
    # r5 (opus r4b B1 sweep): with the writes suppressed and no redirect there is no batch.log to append to: the line is on stdout only, which is no log failure
    if (-not $logOk) { [Console]::Error.WriteLine('BATCH_RESULT_NOT_LOGGED (an accepted input is a runner output: nothing is appended into -RunDir; the result line is on stdout)') }
    else { try { Add-Content -LiteralPath $batchLog -Value $resultLine } catch {   # r6 (Dot r5 B5; adversary A3): the result line on stdout and the typed exit code never depend on batch.log, and the failure is still said on stderr
        # r7 (sol r6b): the count was serialized before this append, so the append that just failed is counted and the line for stdout is serialized again with it (stdout is the authority when batch.log is broken).
        Register-LogFailure $_.Exception.Message
        $summary.logWriteFailures = $script:logWriteFailures
        $resultLine = 'LEASE_BATCH_RESULT=' + ($summary | ConvertTo-Json -Compress -Depth 6)
    } }
    Write-Output $resultLine
}

# BENCH-START-CAP-FROM-LEG-COUNT-1: with no -DeadlineUtc the run's deadline is sized from the planned leg count and the legs' own seconds (Get-VenueRunStartCap, which replays the lease
# cap, cooldown and budget this run just resolved), never shorter than the legacy fixed 6 h window; a caller's -DeadlineUtc is kept as given. One START_CAP line records the inputs.
if ($DeadlineUtc) {
    LogBest "START_CAP source=explicit capUtc=$($deadline.ToString('o')) legs=$($plan.Count) (the caller's -DeadlineUtc is kept)"
} else {
    # a sizing failure (a lease that holds no leg, a value outside the DateTime range) never stops the run: it is said on a typed line and the legacy 6 h window stands.
    # r3 (adversary pass 2 A4): every line of this block is LogBest, not L. A batch.log that cannot be written threw out of L inside the try, the catch's own L threw again, and the
    # run died before BATCH_RUN_START and the summary; now a log failure is counted and said, and the sizing still stands.
    try {
        $capPlan = Get-VenuePlanPlaySeconds -SpecPaths @($plan | ForEach-Object { [string]$_.spec })
        if ($capPlan.line) { LogBest $capPlan.line }
        $startCap = Get-VenueRunStartCap -NowUtc $t0 -LegCount ([Math]::Max(1, $plan.Count)) -PlaySeconds $capPlan.playSeconds -MaxPlaySeconds $capPlan.maxPlaySeconds -LegPlaySeconds $capPlan.legSeconds -LegCooldownSec $CooldownSec -Leases @($leases) -CapSec $LeaseCapSec -CooldownSec $LeaseCooldownSec -WindowSec $LeaseBudgetWindowSec -BudgetSec $LeaseBudgetSec -LegBudgetSec $LegBudgetSec -LeaseMarginSec $LeaseMarginSec
        if ($startCap.capUtc -gt $deadline) { $deadline = $startCap.capUtc; $capDeadlineLine = "START_CAP_DEADLINE deadline=$($deadline.ToString('o')) (sized from $($plan.Count) planned legs; the legacy 6 h window would have ended earlier)" } else { $capDeadlineLine = $null }
        foreach ($capLine in $startCap.lines) { LogBest $capLine }
        if ($capDeadlineLine) { LogBest $capDeadlineLine }
    } catch { LogBest "START_CAP source=legacy legs=$($plan.Count) deadline=$($deadline.ToString('o')) reason=$("$($_.Exception.Message)" -replace '\s+', ' ')" }
}
L "BATCH_RUN_START venue=$Venue legs=$($plan.Count) runDir=$RunDir agentShare=$AgentShare deadline=$($deadline.ToString('o')) threshold=$ThresholdPercent legBudgetSec=$LegBudgetSec leaseMarginSec=$LeaseMarginSec recheckSec=$RecheckSec cooldownSec=$CooldownSec pid=$PID quietScript=$QuietScript legScript=$LegScript umRunScript=$UmRunScript$(if ($ReceiptRoot) { " receiptRoot=$ReceiptRoot" })$(if ($legPlanMode) { " legPlan=$($planRecord.legPlan) planOrder=$PlanOrder arms=$($planRecord.arms -join ',') builds=$(@($planRecord.builds).Count)" })"

while ($pending.Count -gt 0 -and $null -eq $stopReason) {
    if ([DateTime]::UtcNow -ge $deadline) { Set-Stop 'DEADLINE' 3; break }
    $batchNo++
    $token = [guid]::NewGuid().ToString('N').Substring(0, 12)
    $stamp = [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssZ')
    $b = [ordered]@{
        schema = 'mlv-app/venue-lease-batch/v1'; batch = $batchNo; token = $token; venue = $Venue; runDir = $RunDir; startedUtc = [DateTime]::UtcNow.ToString('o')
        claimNonce = $null; openJobId = $null; openOutcome = $null; leaseId = $null; held = $null; slot = $null; leaseMinutes = $null; leaseUntilEpoch = $null
        openWaitedSec = $null; openRequests = $null; refusals = @(); leaseEndUtc = $null
        legsAttempted = 0; legsRan = 0; legsCounted = 0; retries = 0; probeRetries = 0; legRetries = 0
        endReason = $null; endDetail = $null; legs = [System.Collections.Generic.List[object]]::new(); closeJobId = $null; closeOutcome = $null; agent = $null; endedUtc = $null
        preOpenWait = $null; openLeaseWait = 'NONE'; exit75Refusals = 0; exit75Class = 'NONE'; renewOkMaxGapSec = $null; leaseEndClamp = $null; ledger = $null
        openExit75Refusals = 0; legExit75Refusals = 0; openCancel = $null; openNotAfterUtc = $null; openLiveness = $null; openLivenessReadback = $null; claimRenew = $null
        thermalWaits = 0; thermalSkips = 0
    }
    foreach ($ck in $capsReceipt.Keys) { $b[$ck] = $capsReceipt[$ck] }
    if ($null -ne $script:buildCheck) {
        $b.buildCheck = [ordered]@{ route = $script:buildCheck.route; reason = $script:buildCheck.reason; sshHost = $script:buildCheck.sshHost
            deferred = @($builds.Keys | Where-Object { $builds[$_].deferred } | ForEach-Object { [ordered]@{ sourceCommit = $_; reason = $builds[$_].error } }) }
    }
    $openLeaseUnnamed = $false   # r5 (adversary r4 pass 3 A1): this batch's open carried a leaseBatch that is not one object (the finally charges it open-lease-unnamed)
    Invoke-StrandedTicketRetry 'next-batch'   # r7 A8 / pass 2 A1: an earlier batch's ticket whose end was BUSY or unanswered is ended again before this batch takes its own place
    $script:batchTicket = $null
    $script:TicketOn = -not $NoTicket   # one script-scope switch for every ticket step; the claim loop is also lifted out and run on its own by test_venue_lease_batch.py, where it is unset (ticketless, as before)
    # (0) CAPS b and c: wait out the cooldown after the last lease and the 3 h budget BEFORE the claim, so the venue is never held through either.
    $bw = Get-VenueLeaseBudgetWait -Leases @($leases) -NowUtc ([DateTime]::UtcNow) -CapSec $LeaseCapSec -CooldownSec $LeaseCooldownSec -WindowSec $LeaseBudgetWindowSec -BudgetSec $LeaseBudgetSec
    $b.preOpenWait = [ordered]@{ reason = $bw.reason; waitSec = $bw.waitSec; usedSec = $bw.usedSec; budgetRoomSec = $bw.budgetRoomSec; openUtc = $bw.openUtc.ToString('o'); lastLeaseEndUtc = $(if ($bw.lastEndUtc) { $bw.lastEndUtc.ToString('o') }) }
    if ($bw.waitSec -gt 0) {
        if ($bw.openUtc -ge $deadline) {
            $b.endReason = 'DEADLINE'; $b.endDetail = "lease-$($bw.reason.ToLowerInvariant())-wait: the next lease may open at $($bw.openUtc.ToString('o')) (usedSec=$($bw.usedSec) in the 3 h window), after the deadline"
            Set-Stop 'DEADLINE' 3
            LogBest "BATCH_END batch=$batchNo token=$token reason=DEADLINE detail=$($b.endDetail)"   # r7 (sol r6b): the line is tried before the receipt snapshots logWriteFailures
            $b.logWriteFailures = $script:logWriteFailures; Write-BatchReceipt $b
            break
        }
        # r3 (sol r2b B1): this line, CLAIM_LAPSED_IN_GUARD and CLAIM_HELD sit between batches, outside the batch try: a batch.log held after an earlier batch's receipt (or its
        # RECEIPT_PERSIST_FAILED) threw out of the script here, so the summary and the typed exit were lost. Best effort, like every line a mandatory step follows.
        LogBest "BATCH_WAIT batch=$batchNo reason=$($bw.reason) waitSec=$($bw.waitSec) usedSec=$($bw.usedSec) capSec=$LeaseCapSec budgetSec=$LeaseBudgetSec windowSec=$LeaseBudgetWindowSec cooldownSec=$LeaseCooldownSec (Bachelor's lease caps; not a failure, no claim held)"
        # VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1: the place in the venue's line is taken NOW, before the wait, as a not-ready ticket (phase cooldown: it never blocks a ready waiter and keeps its
        # place). Its lifetime does not grow with the wait (a 2880 min cooldown is 172800 s, past the 86400 s the file's lifetime can be): the wait is slept in slices of -TicketBeatSec and
        # the heartbeat refreshed after each, so a live holder's ticket is never reaped mid-wait and a dead one still is (dead-pid at once, heartbeat after 3 slices). The claim loop below
        # refreshes it to ready on its first request.
        $beatStaleSec = [int][Math]::Max(90, 3 * $TicketBeatSec)
        $waitStartUtc = [DateTime]::UtcNow   # the wait ends waitSec after THIS, not after the ticket work: slow ticket I/O never pushes the claim request past the deadline the wait was checked against
        $waitClock = [Diagnostics.Stopwatch]::StartNew()   # adversary A7: the wait and its heartbeat cadence are measured on this monotonic clock, never by differencing the wall clock (a runner clock step of +1600 s ended a 1800 s cooldown early, one of -600 s lengthened it)
        $ticketArgs0 = @{ Venue = $Venue; RunDir = $RunDir; Purpose = "$Purpose batch $batchNo"; StaleAfterSec = $beatStaleSec; ClaimDir = $ClaimDir; Phase = 'cooldown' }
        # r7 A5: a ticket call is a bounded worker (5 s) that can answer late; it is started only with more than 6 s left before -DeadlineUtc, so ticket work can never carry the batch past the deadline the wait
        # was checked against. With less room the wait is ticketless (the first claim request takes the place; a ticket made meanwhile is taken over there).
        if ($script:TicketOn -and ($deadline - [DateTime]::UtcNow).TotalSeconds -gt 6.0) {
            try {
                $tk = Invoke-BatchTicketCall '$k = $a.k; New-VenueTicket @k' @{ k = $ticketArgs0 }
                if ($tk.answered -and @($tk.value).Count -gt 0) {
                    $script:batchTicket = @($tk.value)[-1]
                    LogBest "TICKET_TAKEN batch=$batchNo ticket=$($script:batchTicket.name) phase=cooldown (before the $($bw.reason) wait of $($bw.waitSec) s; the claim is asked for after it)"
                } else { LogBest "TICKET_UNAVAILABLE batch=$batchNo $($tk.error) (ticketless for this wait)" }
            } catch { $script:batchTicket = $null; LogBest "TICKET_UNAVAILABLE batch=$batchNo $($_.Exception.Message -replace '\s+', ' ') (ticketless for this wait)" }
        }
        if ($script:batchTicket) {
            while (($leftSec = ([double]$bw.waitSec - $waitClock.Elapsed.TotalSeconds)) -gt 0) {
                # r10: a [double] first operand, never the bare variable (an Int32 first operand rounds the double)
                Start-Sleep -Seconds ([int][Math]::Ceiling([Math]::Min([double]$leftSec, [double]$TicketBeatSec)))
                if ($waitClock.Elapsed.TotalSeconds -ge [double]$bw.waitSec) { break }
                if (($deadline - [DateTime]::UtcNow).TotalSeconds -le 6.0) { continue }   # r7 A5: no ticket call that could outlast the deadline (the wait goes on; the claim request refreshes the ticket)
                Invoke-StrandedTicketRetry 'cooldown-wait'
                # the heartbeat's answer is read: LOST (the ticket was reaped, e.g. after a long write lock) is retaken at once so the holder is not out of the line until its wait ends; BUSY or no answer is tried again next slice
                $hb = Invoke-BatchTicketCall '[string](Update-VenueTicket -Ticket $a.t -Phase cooldown -StaleAfterSec $a.s)' @{ t = $script:batchTicket; s = $beatStaleSec }
                $hbRes = $(if ($hb.answered) { [string]@($hb.value)[-1] } else { 'NO_ANSWER' })
                if ($hbRes -ceq 'LOST' -and ($deadline - [DateTime]::UtcNow).TotalSeconds -gt 6.0) {
                    $tk = Invoke-BatchTicketCall '$k = $a.k; New-VenueTicket @k' @{ k = $ticketArgs0 }
                    if ($tk.answered -and @($tk.value).Count -gt 0) { $script:batchTicket = @($tk.value)[-1]; LogBest "TICKET_RETAKEN batch=$batchNo ticket=$($script:batchTicket.name) phase=cooldown (the ticket was removed during the wait: back of the line)" }
                } elseif ($hbRes -cne 'OK') { LogBest "TICKET_HEARTBEAT_MISSED batch=$batchNo result=$hbRes (tried again next slice)" }
            }
        } else {
            # adversary A5: only what is LEFT of the wait is slept. Ticket creation that was given up on (5 s) is part of the wait, not added to it: a second full sleep after it pushed the first claim request past the deadline the wait was checked against.
            $leftNoTicketSec = [double]$bw.waitSec - $waitClock.Elapsed.TotalSeconds
            if ($leftNoTicketSec -gt 0) { Start-Sleep -Seconds ([int][Math]::Ceiling($leftNoTicketSec)) }
        }
        # adversary A5: ticket work (the creation, each heartbeat, a retake) is bounded to 5 s per call but is not inside the wait; when it carried the clock to -DeadlineUtc or past it, no claim request starts.
        if ([DateTime]::UtcNow -ge $deadline) {
            $b.endReason = 'DEADLINE'; $b.endDetail = "lease-$($bw.reason.ToLowerInvariant())-wait: the wait and its ticket work ended at or after the deadline, so no claim was asked for"
            Set-Stop 'DEADLINE' 3
            LogBest "BATCH_END batch=$batchNo token=$token reason=DEADLINE detail=$($b.endDetail)"
            $b.logWriteFailures = $script:logWriteFailures; Write-BatchReceipt $b
            break
        }
    }
    # (1) the claim, once per batch. A LIVE claim of another chain is waited out; stale claims are broken once each.
    $ticketStaleSec = [int][Math]::Min(86400, [Math]::Max(90, 3 * $ClaimPollSec))   # a ticket not refreshed for 3 polls (or 90 s) is stale: the next waiter reaps it
    $ticketNote = ''
    $claim = $null; $lastHolder = ''; $unfinished = 0; $noAnswers = 0; $script:claimWait = @{ denied = 0; startUtc = $null; endUtc = $null }
    while ($true) {
        # r3 (adversary r3 pass 2 A2): a read given up on is a live thread the host would wait for, so a throw here must not end the script as it stands: on a retry it is the refusal of the
        # pass that did not finish; otherwise it stays the throw it always was, once the process cannot wait on such a read.
        $requestThrew = ''
        # r6 (sol r5 blocker): a retry's request (a pass before it did not finish) is bounded by the room left before -DeadlineUtc; one not answered in it, not started for want of it, or
        # granted too late is the saved refusal below, no lease and no leg. The first request of a run is master's inline call. r6 pass 3: a claim granted on a retry is let go bounded too.
        $grantedOnRetry = $unfinished -gt 0
        try {
            # VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1: every request carries the batch's ticket (taken here on the first one when the batch had no wait before it), so the claim goes to the oldest ready ticket
            $ticketArgs = $(if ($script:TicketOn) { @{ UseTicket = $true; Ticket = $script:batchTicket; TicketStaleAfterSec = $ticketStaleSec } } else { @{} })
            $req = $(if ($unfinished -gt 0) { Invoke-ClaimRetryRequest -DeadlineUtc $deadline -RequestArgs (@{ Venue = $Venue; RunDir = $RunDir; Purpose = "$Purpose batch $batchNo"; TtlSec = $ClaimTtlSec; ClaimDir = $ClaimDir } + $ticketArgs) }
                else { Request-VenueClaim -Venue $Venue -RunDir $RunDir -Purpose "$Purpose batch $batchNo" -TtlSec $ClaimTtlSec -ClaimDir $ClaimDir @ticketArgs })
            # the line for it is written only once the guard below has vouched for where batch.log is (no write before a read vouched for the input's location), never here
            if ($script:TicketOn -and $null -ne $req.PSObject.Properties['ticket'] -and $null -ne $req.ticket) {
                if ($null -eq $script:batchTicket) { $ticketNote = "TICKET_TAKEN batch=$batchNo ticket=$($req.ticket.name) phase=waiting position=$($req.position)/$(@($req.queue).Count)" }
                elseif ($script:batchTicket.name -cne $req.ticket.name) { $ticketNote = "TICKET_RETAKEN batch=$batchNo ticket=$($req.ticket.name) (the earlier one was removed from under this batch: back of the line) position=$($req.position)/$(@($req.queue).Count)" }
                $script:batchTicket = $req.ticket
                # Grok CoS G7: a flip to waiting that stayed BUSY comes back QUEUED with a typed note; it is logged with the line above (one place, once the guard has vouched for batch.log)
                if ($null -ne $req.PSObject.Properties['note'] -and [string]$req.note) { $ticketNote = $(if ($ticketNote) { "$ticketNote | " } else { '' }) + "batch=$batchNo $([string]$req.note)" }
            }
        }
        catch {
            if ($unfinished -eq 0) {
                if ((& (Get-Module VenueChain) { $script:VenueAbandonedReads }) -gt 0) { [Console]::Error.WriteLine("the claim request threw: $($_.Exception.Message -replace '\s+', ' ')"); try { Complete-VenueProcess -ExitCode 1 } catch { } }
                throw
            }
            $requestThrew = $_.Exception.Message -replace '\s+', ' '
            $req = [pscustomobject]@{ granted = $false; broken = @(); claim = $null; state = 'REQUEST_THREW' }
        }
        $grantReadUtc = [DateTime]::UtcNow
        if (-not $req.granted) { if ($script:claimWait.denied -eq 0) { $script:claimWait.startUtc = $grantReadUtc }; $script:claimWait.denied++; $script:claimWait.endUtc = $null }
        elseif ($script:claimWait.denied -gt 0) { $script:claimWait.endUtc = $grantReadUtc }
        # r3 (adversary r3 A1): the request can take time of its own (BUSY retries on a locked claim file), so a retry's room is asked once more now: gone, no pass starts, and the
        # pass that did not finish, still unvouched, is the refusal below
        $requestUnanswered = $(if ([string]$req.state -cin @('REQUEST_NO_ROOM', 'REQUEST_NO_ANSWER', 'REQUEST_LATE_GRANT')) { [string]$req.why } else { '' })
        $retryRoomGone = $requestThrew -or $requestUnanswered -or ((-not $req.granted) -and $unfinished -gt 0 -and -not (Test-ClaimWaitRetryRoom ([DateTime]::UtcNow) 0 $deadline))
        # r8 rule 5 (adversary r7 pass 3 A3): a claim granted at or after -DeadlineUtc is never used, whichever request took it (a retry's has this gate in Invoke-ClaimRetryRequest, the first inline one had none): it is let go
        # before the guard, and the batch ends DEADLINE (no claim held) like every other deadline stop.
        $lateGrant = $req.granted -and [DateTime]::UtcNow -ge $deadline
        if ($lateGrant) {
            # r9 (adversary r9 A7): the release's answer was discarded and "let go" logged whatever it was: a reader holding the claim file refuses a release (BUSY), so the claim still named this batch. The inline release is
            # retried (a few short tries, as the ticket give-back is) and the line says what happened; a retry-granted claim keeps its single bounded release (Invoke-ClaimRetryRelease).
            # r10 (Grok CoS G13): this retry runs past -DeadlineUtc by definition, so it is bounded as Invoke-ClaimRetryRelease is: the reserve less the refusal's own print ($script:ClaimRetryRequestReserveSec less
            # $script:ClaimRetryRefusalTailSec), measured on a monotonic clock from the retry's start. A try is never started once it has run out, no sleep follows the last try, and a sleep never runs past it. A release
            # call already in flight is not interrupted (Release-VenueClaim's own 5 opens, 0.5 s when BUSY), so the most past the bound is that one call.
            # r11 (sol r10 B2): a call used to answer BUSY 0.25 s AFTER its last open (a sleep with nothing behind it), i.e. at 0.75 s, the whole bound, so the first BUSY ended the retry and a reader that let go at
            # 0.65 s left the claim behind. The call now answers BUSY at 0.5 s, so the loop goes on while the bound is not spent.
            # r11 pass 1 (adversary A1, introduced by that change): the last sleep can still carry the clock past the bound AFTER the last open (a fifth open that failed at 0.68 s, a 0.07 s sleep to the bound,
            # a reader that lets go at 0.70 s). So when the loop ends without a release, ONE final probe is made at the end of the reserve: Release-VenueClaim -MaxAttempts 1, a single open with no sleep. It is
            # a probe, not a further retry (the A1 rule of r10 stands: no whole release call starts once the reserve is spent). Worst case past -DeadlineUtc: a try that begins just before the bound
            # (0.75 s less one tick) and runs its 0.5 s = about 1.25 s, plus the one open of the probe and the log line. A claim granted on a retry has its own single bounded release and no probe.
            $lateAnswer = ''
            $lateClock = [Diagnostics.Stopwatch]::StartNew()
            $lateBoundSec = [double]($script:ClaimRetryRequestReserveSec - $script:ClaimRetryRefusalTailSec)
            for ($lateTry = 1; $lateTry -le 5; $lateTry++) {
                # r10 (adversary A1): the clock is asked again after the sleep: one clamped to the end of the reserve (or woken late) must not start a try, which would run a whole release call past it
                if ($lateTry -gt 1 -and $lateClock.Elapsed.TotalSeconds -ge $lateBoundSec) { break }
                try { $lateAnswer = [string]$(if ($grantedOnRetry) { Invoke-ClaimRetryRelease $deadline $req.claim.nonce } else { Release-VenueClaim -Venue $Venue -Nonce $req.claim.nonce -ClaimDir $ClaimDir }) } catch { $lateAnswer = 'ERROR' }
                if ($grantedOnRetry -or $lateAnswer -cin @('RELEASED', 'ABSENT', 'NOT_OURS')) { break }
                $lateLeftSec = $lateBoundSec - $lateClock.Elapsed.TotalSeconds
                if ($lateTry -ge 5 -or $lateLeftSec -le 0) { break }
                Start-Sleep -Milliseconds ([int][Math]::Ceiling([Math]::Min([double](100 * $lateTry), [double]($lateLeftSec * 1000))))   # rounded UP: a sleep cut short by the cast would wake just before the bound and start a try inside it
            }
            if (-not $grantedOnRetry -and $lateAnswer -cnotin @('RELEASED', 'ABSENT', 'NOT_OURS')) {
                try { $lateAnswer = [string](Release-VenueClaim -Venue $Venue -Nonce $req.claim.nonce -ClaimDir $ClaimDir -MaxAttempts 1) } catch { $lateAnswer = 'ERROR' }
            }
            if ($lateAnswer -cin @('RELEASED', 'ABSENT', 'NOT_OURS')) { LogBest "CLAIM_LATE_GRANT batch=$batchNo (the claim was granted at or after the deadline: let go, not used)" }
            else { LogBest "CLAIM_LATE_GRANT_NOT_RELEASED batch=$batchNo answer=$lateAnswer (the claim was granted at or after the deadline and is NOT known to be let go: it still names this batch until its expiry or its owner's exit)" }
            break
        }
        # r11 (sol r10 blocker 3): the preflight guard ran before this wait, which can be long, and an alias to an output can appear in it. The same guard runs again after every attempt,
        # before the first write (the CLAIM_* log lines, leg-plan.json): a hit releases a claim just taken, opens no lease and ends in the typed refusal (exit 2).
        # r5 (key3 r4 B1, Dot 6457724432): an attempt NOT granted (a foreign chain holds the venue, and may be measuring) runs the guard bounded too, 30 s as the gate guard, and
        # with no artifact hash: the locations, the specs and the manifests only, what master's wait read. Before r5 it ran inline with no budget and re-hashed every cached
        # artifact on the venue's share every -ClaimPollSec; the granted attempt below hashes them once, under the claim guard's budget.
        # r7 (sol r6 B1 class sweep): the reads now get the exact remainder (no whole-second floors, which used to end them up to 2 s early), so a read that ANSWERED at the
        # budget's end put the guard past -ClaimTtlSec less -ClaimRenewSec once it returned, and the claim was let go and asked for again (CLAIM_LAPSED_IN_GUARD below). The claim
        # guard's budget keeps 1 s of that for its own end (the worker's return, the checks after it), as the post-open guard keeps 1 s ahead of the leg budget.
        # r3 (fable r2): a claim that follows an unfinished pass may be going onto a share that is still stuck, so its guard ends at the run's deadline at the latest, the claim released and
        # refused on its first failure as ever. A claim with no such pass before it keeps its whole budget, as a healthy slow hash needs it.
        $claimGuardSec = [double]($ClaimTtlSec - $ClaimRenewSec - 1); $claimGuardWhat = "the claim guard (-ClaimTtlSec $ClaimTtlSec less -ClaimRenewSec $ClaimRenewSec and 1 s)"
        # r7 (adversary r6 pass 3 A1): cut to the room less Invoke-InputGuard's grace and the reserve, not the whole room, which the guard's worker waits for plus 0.5 s (or a fixed 2 s
        # under 2 s): the release and the refusal then fit before -DeadlineUtc. Too little for a content read to start: no guard, the saved refusal now, the claim released.
        $retryGrantNoRoom = ''
        if ($req.granted -and $grantedOnRetry) {
            $retryRoom = ($deadline - [DateTime]::UtcNow).TotalSeconds
            $retryGuardSec = $retryRoom - $script:ClaimRetryGuardGraceSec - $script:ClaimRetryRequestReserveSec
            if ($retryGuardSec -lt $claimGuardSec) { $claimGuardSec = $retryGuardSec; $claimGuardWhat += ", cut to the run's deadline after an unfinished read (less $($script:ClaimRetryGuardGraceSec) s and $($script:ClaimRetryRequestReserveSec) s)" }
            if ($claimGuardSec -lt $script:GuardReadMinSec) { $retryGrantNoRoom = "the claim was then granted with $([Math]::Round([Math]::Max(0.0, $retryRoom), 2)) s left before -DeadlineUtc, too little for its guard (under $($script:GuardReadMinSec) s once $($script:ClaimRetryGuardGraceSec) s and $($script:ClaimRetryRequestReserveSec) s are kept), so it was released and no guard ran" }
        }
        if ($retryRoomGone) { $hit = $unfinishedHit; if ($requestThrew) { $hit.why = "$($hit.why) (the claim request then threw: $requestThrew)" } elseif ($requestUnanswered) { $hit.why = "$($hit.why) ($requestUnanswered)" } }
        elseif ($retryGrantNoRoom) { $hit = $unfinishedHit; $hit.why = "$($hit.why) ($retryGrantNoRoom) $(Get-ClaimWaitUnfinishedText $unfinished $noAnswers)" } else {
            $script:guardBudget = $(if ($req.granted) { New-GuardBudget $claimGuardSec $claimGuardWhat 'SHARE_UNREACHABLE' $false 'claim' }
                else { New-GuardBudget $script:ClaimWaitGuardSec "the claim wait (no claim held: locations, specs and manifests only, $($script:ClaimWaitGuardSec) s)" 'SHARE_UNREACHABLE' $false 'claim' $true })
            # r4 (key3 H3): this runs before the batch try below, so a throw here once the claim is granted releases the claim and ends typed (exit 2), never an exit 1 with the claim held to its TTL
            try { $hit = Invoke-InputGuard }
            catch {
                if ($req.granted) { try { [void]$(if ($grantedOnRetry) { Invoke-ClaimRetryRelease $deadline $req.claim.nonce } else { Release-VenueClaim -Venue $Venue -Nonce $req.claim.nonce -ClaimDir $ClaimDir }) } catch { } }
                Stop-PlanRefused 'LEG_PLAN_INVALID' 0 "the plan could not be re-validated once the claim was held: $($_.Exception.Message -replace '\s+', ' ')"
            }
            $script:guardBudget = $null
        }
        # adversary r4 A2: an alias seen while a receipt was written stays seen, whatever the link is by now. r5: it outranks a live hit that is no alias; an unresolved one is kept too
        if ((Test-AliasHit $script:receiptGuardHit) -and -not (Test-AliasHit $hit)) { $hit = $script:receiptGuardHit } elseif (-not $hit -and $script:receiptGuardHit) { $hit = $script:receiptGuardHit }
        # LEASE-BATCH-CLAIM-WAIT-GUARD-READ-REFUSAL-1: no lease, leg or write hangs on a read while no claim is held (the attempt that gets the claim guards again, on its own budget), so a pass
        # that did not finish is run again next poll instead of ending the plan. An input's location may be unknown until then, so nothing goes into -RunDir (the lines below are skipped, and
        # no write guard re-reads every input unbounded on this thread). Three in a row, or no room for the sleep and a whole pass before the deadline (DEADLINE's line and receipt would
        # write), are the refusal. r3: $unfinished counts those passes; $noAnswers those that ended on a read really given up on, the only ones said to have had no answer.
        if ($hit -and $hit.noAnswer -and -not $req.granted) {
            if (-not $retryRoomGone) { $unfinished++; if ($hit.readAbandoned) { $noAnswers++ } }
            if (-not $retryRoomGone -and $unfinished -lt $script:ClaimWaitUnfinishedMax -and (Test-ClaimWaitRetryRoom ([DateTime]::UtcNow) $ClaimPollSec $deadline)) {
                $unfinishedHit = $hit
                [Console]::Error.WriteLine("$(if ($hit.readAbandoned) { 'CLAIM_WAIT_GUARD_NO_ANSWER' } else { 'CLAIM_WAIT_GUARD_NO_ROOM' }) batch=$batchNo unfinished=$unfinished/$($script:ClaimWaitUnfinishedMax) noAnswers=$noAnswers item=$($hit.item) $($hit.why) (read again in $ClaimPollSec s: no claim is held, and nothing runs or goes into -RunDir before a whole pass finishes)")
                foreach ($bk in $req.broken) { [Console]::Error.WriteLine("CLAIM_STALE_BROKEN venue=$Venue reason=$($bk.reason) ownerPid=$($bk.claim.ownerPid) runDir=$($bk.claim.runDir) expiresUtc=$($bk.claim.expiresUtc)") }
                Start-Sleep -Seconds $ClaimPollSec
                # r3 (sol r2 B-01): asked again, as a wakeup that came late can have spent the room; this hit, still unvouched, is then the refusal below
                if (Test-ClaimWaitRetryRoom ([DateTime]::UtcNow) 0 $deadline) { continue }
            }
            $hit.why = "$($hit.why) $(Get-ClaimWaitUnfinishedText $unfinished $noAnswers)"
        } elseif (-not $hit -and $unfinished -gt 0) {
            LogBest "CLAIM_WAIT_GUARD_ANSWERED batch=$batchNo unfinished=$unfinished noAnswers=$noAnswers (a whole pass finished after those; no leg was lost to them)"
            $unfinished = 0; $noAnswers = 0
        }
        if ($hit) {
            # the ticket is left to be reaped as dead-pid (the process ends in this refusal): no claim-folder I/O ahead of the bounded release and the typed refusal
            if ($req.granted) { try { [void]$(if ($grantedOnRetry) { Invoke-ClaimRetryRelease $deadline $req.claim.nonce } else { Release-VenueClaim -Venue $Venue -Nonce $req.claim.nonce -ClaimDir $ClaimDir }) } catch { } }
            # r3 (opus r2b H3): once a batch receipt exists, this refusal ends the run like any other stop: the summary (receiptPersistFailures included) is printed before the typed
            # exit 2. A location hit turns the write suppression on first (Test-OpenOutputAlias's rule): the refused input may be batch.log itself, so nothing more goes into -RunDir.
            # r3 pass 3 (adversary r3 A1): the summary runs inside the refusal, AFTER its own log line, so the logWriteFailures it reports counts that line too.
            if ($batches.Count -gt 0) {
                # r12 (#704 merge): a guard that could not verify where an input is (locationUnknown, #705 r4) suppresses as a location hit does
                # r5 (sol r4 B2): and one that ran out of room (noRoom): the summary's write guard would read every input again with no bound, as the refusal's would (Stop-InputIsOutput)
                if ((Test-SuppressingHit $hit) -or $hit.locationUnknown -or $hit.noRoom) { $script:RunOutputAliased = $true; $script:batchLog = $null; $script:suppressionHit = $hit }
                Set-Stop (Get-HitRefusal $hit)[0] 2
                $script:summaryBeforeExit = { Write-RunSummary }
            }
            Stop-InputIsOutput $hit
        }
        if ($ticketNote) { LogBest $ticketNote; $ticketNote = '' }
        foreach ($bk in $req.broken) { LogBest "CLAIM_STALE_BROKEN venue=$Venue reason=$($bk.reason) ownerPid=$($bk.claim.ownerPid) runDir=$($bk.claim.runDir) expiresUtc=$($bk.claim.expiresUtc)" }
        # r13 pass 2 (adversary A2): the keeper starts only after that guard, whose reads can take a while; a claim granted longer ago than its TTL less one renew interval may lapse
        # (and be taken by another claimant) before the keeper's first renewal, so it is let go and asked for again, never carried into an open.
        $guardSec = ([DateTime]::UtcNow - $grantReadUtc).TotalSeconds
        # r8 rule 4 (adversary r7 pass 3 A5): the margin is the claim's age by its OWN claimedUtc when that is the longer (a long census inside the request is spent from the same expiry); an unreadable stamp keeps the measure above
        if ($req.granted) { $claimAgeSec = Get-VenueClaimAgeSec -Claim $req.claim; if ($null -ne $claimAgeSec -and $claimAgeSec -gt $guardSec) { $guardSec = $claimAgeSec } }
        if ($req.granted -and $guardSec -ge ($ClaimTtlSec - $ClaimRenewSec)) {
            try { [void]$(if ($grantedOnRetry) { Invoke-ClaimRetryRelease $deadline $req.claim.nonce } else { Release-VenueClaim -Venue $Venue -Nonce $req.claim.nonce -ClaimDir $ClaimDir }) } catch { }
            LogBest "CLAIM_LAPSED_IN_GUARD batch=$batchNo guardSec=$([int]$guardSec) ttlSec=$ClaimTtlSec renewSec=$ClaimRenewSec (the claim was let go before the keeper started; asked for again)"
            if ([DateTime]::UtcNow.AddSeconds($ClaimPollSec) -ge $deadline) { break }
            continue
        }
        if ($req.granted) { $claim = $req.claim; break }   # the claim itself keeps the line behind this batch waiting; its ticket is removed after the keeper starts (below), never out of the claim's renewal margin
        $holder = $(if ($req.claim) { "pid=$($req.claim.ownerPid) runDir=$($req.claim.runDir) purpose=$($req.claim.purpose)" } else { $req.state })
        if ($holder -cne $lastHolder) { LogBest "CLAIM_HELD batch=$batchNo state=$($req.state) holder $holder -> wait$(if ($script:batchTicket -and $null -ne $req.PSObject.Properties['position']) { " position=$($req.position)/$(@($req.queue).Count)" })"; $lastHolder = $holder }
        if ([DateTime]::UtcNow.AddSeconds($ClaimPollSec) -ge $deadline) { break }
        Invoke-StrandedTicketRetry 'claim-wait'
        Start-Sleep -Seconds $ClaimPollSec
        # r3 (sol r2 B-01 class sweep): a wakeup that came late starts no request after the deadline. This poll's pass answered, so DEADLINE's line and receipt may write.
        if ([DateTime]::UtcNow -ge $deadline) { break }
    }
    if ($null -eq $claim) {
        # the ticket is left to be reaped as dead-pid (the run ends here): no claim-folder I/O ahead of the DEADLINE receipt
        $b.endReason = 'DEADLINE'; $b.endDetail = 'claim-held'; Set-Stop 'DEADLINE' 3
        LogBest "BATCH_END batch=$batchNo token=$token reason=DEADLINE detail=claim-held"   # r7 (sol r6b): the line is tried before the receipt snapshots logWriteFailures
        $b.logWriteFailures = $script:logWriteFailures; Write-BatchReceipt $b
        break
    }
    $b.claimNonce = $claim.nonce
    # r5 (dot 242171b3 B1): the claim's expiry is renewed for as long as the batch holds it (the open's wait for the lease, the by-name wait and the legs can all
    # outlast -ClaimTtlSec), so Get-VenueClaimStaleReason never finds a live owner's claim expired. The keeper dies with this process.
    # adversary A8 / r7 A11: a refusal recorded BEFORE this point (the TICKET_TAKEN log above found batch.log aliased to an input) leaves the claim file alone: no keeper is started at all (a started one could renew once
    # before any check). A keeper that is started has keeperLive set before the ticket log below, which can find the alias: Enable-WriteSuppression then stops it (and redirects the close job).
    if ($script:RunOutputAliased) {
        $claimKeeper = $null; $script:keeperStoppedEarly = $true; $script:keeperStoppedInTime = $true; $script:keeperLive = $false
    } else {
        $claimKeeper = Start-VenueClaimKeeper -Venue $Venue -Nonce $claim.nonce -TtlSec $ClaimTtlSec -RenewSec $ClaimRenewSec -ClaimDir $ClaimDir
        $script:keeperStoppedEarly = $false; $script:keeperStoppedInTime = $null; $script:keeperLive = $true   # r7: Enable-WriteSuppression stops a live keeper (and redirects the close job)
    }
    if ($script:batchTicket) { Close-BatchTicket 'claim-granted' }   # VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1: after the keeper started (adversary r3 pass 2 A3), bounded (A1)
    # r3 (Dot B1): the finally block's cancel, close and ledger charge follow whether the open was SUBMITTED, never "$op is null": a null $op before the call (a throw while
    # the sidecar was checked) means nothing was sent. r16 (sol r15 B1; hub ruling 08:18:44Z): submitted = um-run.ps1 was called for it ($script:umRunCalled), not merely
    # Submit-AgentJob: a job file that could not be created or written here (JOB_WRITE_FAILED) reached no one.
    $op = $null; $leaseStartUtc = $null; $openSubmitUtc = $null; $openLive = $null; $cr = $null; $inFlightLeg = $null
    $openSubmitTs = 0L; $openResultTs = $null   # r4 (adversary r4 A1): monotonic instants of the open's submit and of its result's return (the idle anchor, Get-AgentJobEndTs)
    $script:agentEndReadUtc = $null   # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1: per batch (Get-LeaseAgentEnd's read instant, Set-BatchLeaseAgentEnded's clamp bound)
    $script:agentEndTyped = $null     # r5 (adversary-1af4fe24.json A4): per batch, the agent record this batch's end was typed from (the close attaches it, never a later read)
    $script:leaseIdleBoundSec = $null   # r16 pass 33 (adversary-09c35318.json A4): per batch, the idle bound this lease's agent published (an idle why must print it)
    # r5 (key3 F1): the try opens IMMEDIATELY after the keeper starts, so every throw from here on ends with the keeper stopped, the claim released and the batch
    # receipt written (the finally), and as a typed exit 12 (the catch). A throw outside it left the keeper runspace renewing the claim of a process that had died.
    try {
        L "CLAIM_TAKEN batch=$batchNo nonce=$($claim.nonce) expiresUtc=$($claim.expiresUtc) renewSec=$ClaimRenewSec ttlSec=$ClaimTtlSec"
        # sol r3 second pass A3: the validated plan is kept only while this run holds the venue claim, so a second invocation on the same -RunDir that is still waiting
        # for the claim cannot replace the plan a running one preserved. Rewritten after each claim taken: it is always the holder's own plan.
        $legPlanFile = Join-Path $RunDir 'leg-plan.json'   # r7: asked right before it is written (a refusal: the open's guard below ends the batch in that stop)
        if ($legPlanMode -and (Test-RunDirWrite $legPlanFile)) { [IO.File]::WriteAllText($legPlanFile, ($planRecord | ConvertTo-Json -Depth 6) + "`n", [Text.UTF8Encoding]::new($false)) }
        # (2) OPEN: the lease first. Nothing is probed or run before the agent reports this batch's lease active.
        # r7 pass 2 (adversary r7 A3): a write refused before the open (CLAIM_TAKEN, leg-plan.json) stopped the claim keeper: no open is submitted then (it could outlive the claim);
        # the batch ends in that typed stop (the catch below), the claim is released and nothing was sent. r8 (Dot residual B2): asked through the dispatch predicate, which
        # Submit-AgentJob asks again at the dispatch itself (a refusal found by a log line below, or by the open's job folder, ends the batch the same way)
        $script:openRefusal = Get-OpenDispatchRefusal $deadline.ToString('o'); if ($script:openRefusal) { throw "the open was refused before its sidecar: $($script:openRefusal.detail)" }
        $b.openJobId = "lease-batch-open-$stamp-lb$token"
        $wait = [int][Math]::Max(60.0, [Math]::Min([double]$OpenAdmissionWaitSec, ($deadline - [DateTime]::UtcNow).TotalSeconds))
        L "BATCH_OPEN_SUBMIT batch=$batchNo token=$token job=$($b.openJobId) admissionWaitSec=$wait (the agent requests the lease; heavy-slot.py's cooldown is waited out there)"
        $openSubmitUtc = [DateTime]::UtcNow; $openSubmitTs = [Diagnostics.Stopwatch]::GetTimestamp()
        # r4 (sol r3 B1): the open carries the batch deadline as notAfterUtc, so no lease is taken for it after the deadline, whether or not the agent answers
        # the cancel below. The close job carries none: it must still run after the deadline.
        $b.openNotAfterUtc = $deadline.ToString('o')
        # r5 (sol B1 on early runner exit, #663): while this run owns the open, its runner-liveness sidecar (<share>\notafter\<openJobId>.json) is kept
        # -LivenessWindowSec ahead. Killed, this run stops renewing it, and the agent ends the open's gate wait and releases its lease within that window.
        $openLive = Start-VenueJobLiveness -AgentShare $AgentShare -JobId $b.openJobId -WindowSec $LivenessWindowSec -RenewSec $LivenessRenewSec
        L "BATCH_OPEN_LIVENESS batch=$batchNo job=$($b.openJobId) first=$($openLive.first.state) aliveUntilUtc=$($openLive.first.aliveUntilUtc) windowSec=$LivenessWindowSec renewSec=$LivenessRenewSec$(if ($openLive.first.error) { " error=$($openLive.first.error)" })"
        # r6 (Grok G2 on #633): WRITTEN only says the write returned. The file is read back with the agent's own reader and verdict; one the agent would not read as live is no sidecar.
        $rb = $null; $crossed = $false
        if ($openLive.first.state -ceq 'WRITTEN') {
            $rb = Test-VenueJobLivenessReadback -AgentShare $AgentShare -JobId $b.openJobId -NotAfterUtc $b.openNotAfterUtc
            $b.openLivenessReadback = $rb
            L "BATCH_OPEN_LIVENESS_READBACK batch=$batchNo job=$($b.openJobId) live=$($rb.live) livenessState=$($rb.livenessState) why=$($rb.why)"
            # r2 (opus H1): a LIVE sidecar under a job whose own notAfterUtc (the batch deadline) has passed reads state=passed. The sidecar is fine; the deadline crossed between
            # the check above and this read-back, so the batch ends DEADLINE (exit 3) like every other deadline stop, not as a liveness failure.
            $crossed = [string]$rb.livenessState -ceq 'live' -and [string]$rb.state -ceq 'passed'
        }
        if ($openLive.first.state -cne 'WRITTEN' -or -not $rb.live) {
            # r5b (dot ef5805a4 residual B1): no sidecar, no open. Submitted without one, an open this run dies under stays admissible until the far batch
            # deadline, not -LivenessWindowSec. The keeper is stopped and the open is never submitted: the batch ends LIVENESS_UNAVAILABLE (exit 9, below).
            $b.openLiveness = Stop-VenueJobLiveness $openLive -Remove
            $op = [pscustomobject]@{ outcome = 'NOT_SUBMITTED'; result = $null; message = "first liveness write $($openLive.first.state)$(if ($openLive.first.error) { ": $($openLive.first.error)" })$(if ($crossed) { ", but the batch deadline passed first (the sidecar is live; read-back: $($rb.why))" } elseif ($null -ne $rb -and -not $rb.live) { ", but the agent's own parser does not read it as live (read-back $($rb.livenessState)): $($rb.why)" })" }
        } else {
            $op = Submit-AgentJob $b.openJobId "Write-Output ('LEASE_BATCH_OPEN token=$token held=' + [string]`$env:HEAVY_SLOT_HELD + ' admission=' + [string]`$env:MLV_AGENT_ADMISSION)" 120 $wait $b.openNotAfterUtc -Open
            $openResultTs = [Diagnostics.Stopwatch]::GetTimestamp()   # r4 (adversary r4 A1): before the liveness cleanup and the guards below, which spend the agent's idle time too
        }
        if ($op.outcome -ceq 'UNRESOLVED' -and $op.message -match 'admission gate') {
            # CAPS d: um-run stopped while the agent still holds the open in its gate, re-asking a refused (exit 75) request. That is a wait, not a failure:
            # the open is never resubmitted (a second open would queue behind it); its result is read by name until the deadline.
            $b.openLeaseWait = 'EXIT_75_WAIT'
            # r14 (adversary r13 pass 3 A2): the open returned (still held), so the guard runs before this line is written; it runs again below. r3 adversary A2: for locations
            # only -- the agent may admit the open and publish its result while a re-hash runs here, so the content is checked below, inside the lease's room, once the result is read.
            # r4: its location reads are bounded too (30 s, as a supplementary manifest read is); a guard that does not answer in that fails closed (Invoke-InputGuard, locationUnknown)
            $script:guardBudget = New-GuardBudget 30 'the gate wait (locations only, 30 s)' 'SHARE_UNREACHABLE' $true 'gate'
            $null = Test-OpenOutputAlias
            $script:guardBudget = $null
            L "BATCH_OPEN_STILL_WAITING batch=$batchNo job=$($b.openJobId) (held in the agent's admission gate: exit 75 is wait-and-retry; reading its result by name until $($deadline.ToString('o')))"
            while ($true) {
                $jr = Get-VenueJobResult -AgentShare $AgentShare -JobId $b.openJobId
                if ($jr.state -ceq 'FOUND') { $openResultTs = [Diagnostics.Stopwatch]::GetTimestamp(); $op = [pscustomobject]@{ outcome = 'RECEIPT_BY_NAME'; result = $jr.result; message = $null }; break }
                if ([DateTime]::UtcNow.AddSeconds($ClaimPollSec) -ge $deadline) { break }
                Start-Sleep -Seconds $ClaimPollSec
            }
        }
        $adm = $(if ($null -ne $op.result) { $op.result.admission } else { $null })
        $openLb = Get-AdmissionLeaseBatch $op.result   # r5 (adversary r4 pass 3 A1): every read of the open's leaseBatch below goes through this one object (or none)
        # r5: the open's result is in hand (or it was retracted before the agent saw it): this run no longer owns it, so its sidecar goes. Otherwise it is kept
        # renewed until the end of the batch cancels and reconciles the open.
        # r16: and an open whose job file was never written was never anyone's (JOB_WRITE_FAILED)
        if ($op.outcome -ceq 'RECEIPT' -or $op.outcome -ceq 'RECEIPT_BY_NAME' -or $op.outcome -ceq 'RETRACTED' -or $op.outcome -ceq 'JOB_WRITE_FAILED') { $b.openLiveness = Stop-VenueJobLiveness $openLive -Remove }
        $b.openOutcome = $op.outcome
        $b.openExit75Refusals = $(if ($null -ne $adm) { @(@($adm.leaseRefusals) | Where-Object { $null -ne $_ -and [string]$_.rc -eq '75' }).Count } else { 0 })
        $b.exit75Refusals = $b.openExit75Refusals
        if ($b.exit75Refusals -gt 0 -or $b.openLeaseWait -cne 'NONE') { $b.exit75Class = 'WAIT_RETRY' }
        # r13 (adversary r13 A2): the open can wait long in the agent's admission gate (and by name after it), and an alias to an output, or a changed input, can appear in that
        # wait as in the claim wait. The same guard runs again once a lease is in hand, before the first probe or leg writes: a hit runs nothing, the finally closes the lease,
        # and the run ends in the same typed refusal (exit 2). A link made after this check is a race no re-check closes (an instant later), and is not claimed here.
        # r13 pass 2 (adversary A3): the lease's end is placed from the moment the result was read, BEFORE the guard's reads (which can take a while), never after them
        $openReadUtc = [DateTime]::UtcNow
        $openReadTs = [Diagnostics.Stopwatch]::GetTimestamp()   # r3 adversary pass 2 A1: the idle clock's anchor for the batch (the same instant, monotonic)
        $openGuard = New-GuardBudget 0 '' 'LEG_BUDGET_EXCEEDS_LEASE' $false 'open'   # its clock starts with the read time every bound below is measured from
        $leaseEnd = Get-LeaseEndUtc $op.result
        # r3 (Dot 780783c4): the guard's content reads run on the lease's time, so they are bounded by what the lease can spare: its end (clamped as the legs' is below, from the same
        # read time) less -LeaseMarginSec, the leg budget and 1 s for the leg loop's whole-second rounding. A re-hash that cannot finish in that is a typed SHARE_UNREACHABLE refusal while
        # a leg budget is still left, never a leg-less LEG_BUDGET_EXCEEDS_LEASE after it was spent. r3 adversary A1: the content is never skipped; a lease whose room cannot start a
        # re-read (under 2 s left of that, a lease shorter than the leg budget included) is refused LEG_BUDGET_EXCEEDS_LEASE at once, before any probe.
        $guardEnd = $(if ($null -ne $leaseEnd) { $leaseEnd } else { $openReadUtc })
        $guardCapEnd = $openReadUtc.AddSeconds([Math]::Min($LeaseCapSec, [Math]::Max(0, $bw.budgetRoomSec)))
        if ($guardEnd -gt $guardCapEnd) { $guardEnd = $guardCapEnd }
        $openGuard.sec = ($guardEnd - $openReadUtc).TotalSeconds - $LeaseMarginSec - $legBudget - 1
        $openGuard.what = "the lease's room after the open (until $($guardEnd.ToString('o')) less -LeaseMarginSec $LeaseMarginSec, the ${legBudget} s leg budget and 1 s)"
        # r14 (Dot 2e6eb21d; adversary r13 pass 3 A1, A2): the guard runs for EVERY outcome, a gate hold that reached the deadline included, and a location hit suppresses the writes
        # whichever typed stop wins below (OPEN_FAILED, AGENT_NOT_BATCH_CAPABLE, DEADLINE, ...); only a clean open turns a hit into the refusal itself.
        $script:guardBudget = $openGuard
        # VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1: the ssh check here allows this batch's own lease and no other, taken from the open's result once its token matched ($b.leaseId is not set yet)
        $script:buildCheckLeaseId = $(if ($openLb.state -ceq 'OBJECT' -and [string]::Equals([string]$openLb.value.token, $token, [StringComparison]::Ordinal) -and $openLb.value.leaseId) { [string]$openLb.value.leaseId } else { '' })
        # its end is counted from the moment the open's RESULT was in hand (the sidecar's removal above, on the share, is already spent), and a shorter idle bound the running agent
        # published ends it sooner: the lease is released at that bound, and a hash after it would run on a venue this batch no longer holds
        $sshIdle = Get-PublishedIdleBound $openLb.value
        $sshRoom = $(if ($sshIdle.state -ceq 'VALID') { [Math]::Min(90.0, [double]$sshIdle.sec - $ProbeIdleMarginSec) } else { 90.0 })
        # (the guard's clock is read first: a hold-up between the two reads then only makes the end sooner)
        $openGuard.sshEndSec = $(if ($null -ne $openResultTs) { $openGuard.clock.Elapsed.TotalSeconds + $sshRoom - [Diagnostics.Stopwatch]::GetElapsedTime($openResultTs).TotalSeconds } else { 0.0 })
        $openHit = Test-OpenOutputAlias
        $script:guardBudget = $null; $script:buildCheckLeaseId = ''
        # r10 (adversary-49bf0ddc.json A1): an admission or leaseBatch that is there but is not ONE object, or a leaseBatch object that names no usable lease for this token, may be
        # a lease the agent took under the token: the finally charges it open-lease-unnamed WHATEVER the classification below says. The OPEN_FAILED branch (exit, label, or an
        # `admission:[]` that the `$adm` read unrolls to $null) used to win first and charge nothing. A usable named lease is the branches' own (they set $b.leaseId).
        if ($null -ne $op.result -and ($openLb.state -ceq 'MALFORMED' -or ($openLb.state -ceq 'OBJECT' -and (-not [string]::Equals([string]$openLb.value.token, $token, [StringComparison]::Ordinal) -or -not $openLb.value.leaseId)))) { $openLeaseUnnamed = $true }
        if ($op.outcome -ceq 'NOT_SUBMITTED' -and $crossed) {
            $b.endReason = 'DEADLINE'; $b.endDetail = "$($op.message) (the open was not submitted: nothing ran, nothing counted)"
            Set-Stop 'DEADLINE' 3
        } elseif ($op.outcome -ceq 'NOT_SUBMITTED') {
            $b.endReason = 'LIVENESS_UNAVAILABLE'; $b.endDetail = "$($op.message) (the open was not submitted: nothing ran, nothing counted)"
            Set-Stop 'LIVENESS_UNAVAILABLE' 9
        } elseif ($op.outcome -ceq 'JOB_WRITE_FAILED') {
            # r16 (sol r15 B1): the open's job file was never complete here, so um-run was never called: no cancel, no close, no lease-budget charge (the finally reads $script:umRunCalled)
            $b.endReason = 'OPEN_JOB_WRITE_FAILED'; $b.endDetail = "$($op.message) (the open was not submitted: nothing ran, nothing counted)"
            Set-Stop 'OPEN_JOB_WRITE_FAILED' 9
        } elseif ($op.outcome -ceq 'UNRESOLVED' -and $b.openLeaseWait -cne 'NONE') {
            $b.endReason = 'DEADLINE'; $b.endDetail = "lease-wait: the open was still held in the agent's admission gate (exit-75 refusals, not a failure) at the deadline"
            Set-Stop 'DEADLINE' 3
        } elseif (($op.outcome -cne 'RECEIPT' -and $op.outcome -cne 'RECEIPT_BY_NAME') -or $null -eq $op.result -or [int]$op.result.exitCode -ne 0 -or $null -eq $adm -or [string]$adm.label -cne 'clear') {
            $b.endReason = 'OPEN_FAILED'; $b.endDetail = "outcome=$($op.outcome) exit=$(if ($op.result) { $op.result.exitCode }) label=$(if ($adm) { $adm.label }) $($op.message)".Trim()
            Set-Stop 'OPEN_FAILED' 9
        } elseif ($openLb.state -ceq 'MALFORMED') {
            # r5 (adversary r4 pass 3 A1): a leaseBatch (or admission) that is there but is not ONE object names no lease and no idle bound: nothing runs. The agent may still hold a
            # lease under the token (the close releases it by token), so the finally charges the ledger from the open's submit to the close, with no lease id (open-lease-unnamed).
            $openLeaseUnnamed = $true
            $b.endReason = 'AGENT_NOT_BATCH_CAPABLE'; $b.endDetail = "the open's result carries a $($openLb.type), not one admission.leaseBatch object: no lease or idle bound is named for token ${token}, so no probe or leg runs (the lease the agent may hold under the token is closed and charged)"
            Set-Stop 'AGENT_NOT_BATCH_CAPABLE' 10; LogBest "AGENT_NOT_BATCH_CAPABLE batch=$batchNo token=$token shape=$($openLb.type) (no probe or leg runs; the close releases the token)"
        } elseif ($openLb.state -cne 'OBJECT' -or -not [string]::Equals([string]$openLb.value.token, $token, [StringComparison]::Ordinal) -or -not $openLb.value.leaseId) {
            # r5 pass 2 (adversary r5 A1): a leaseBatch object that IS there but names no usable lease for this token (VenueRawJson clears every identity of a reading that holds a
            # non-string one, leaseId 1 for example; a foreign or blank token) may still be a lease the agent took: charged open-lease-unnamed, as the malformed shape is. Only an
            # ABSENT leaseBatch (an agent with no lease batches, which parks no lease) charges nothing.
            if ($openLb.state -ceq 'OBJECT') { $openLeaseUnnamed = $true }
            $b.endReason = 'AGENT_NOT_BATCH_CAPABLE'; $b.endDetail = $(if ($openLb.state -ceq 'OBJECT') { "admission.mode=$($adm.mode) gate=$($adm.gate) (admission.leaseBatch names no usable lease for token ${token}: token=$(if ($null -eq $openLb.value.token) { 'none' } else { "'$($openLb.value.token)'" }) leaseId=$(if ($null -eq $openLb.value.leaseId) { 'none' } else { "'$($openLb.value.leaseId)'" }); no probe or leg runs, and the lease the agent may hold is closed and charged)" }
                else { "admission.mode=$($adm.mode) gate=$($adm.gate) (no admission.leaseBatch for token ${token}: the lease-batch agent is not deployed)" })
            Set-Stop 'AGENT_NOT_BATCH_CAPABLE' 10
        } elseif ($openHit) {
            $hr = Get-HitRefusal $openHit
            # the lease is held: the finally closes it and charges the ledger from the open's submit (no earlier start is known without reading its end)
            $b.leaseId = [string]$openLb.value.leaseId; $leaseStartUtc = $openSubmitUtc; $b.endReason = $hr[0]
            # r13 pass 2 (adversary A1): a location hit means a runner output IS the input, so from here nothing is written into -RunDir or the claim dir's outputs (the ledger may be
            # that input). r14: Test-OpenOutputAlias above already turned that suppression on, for this branch and every other.
            $b.endDetail = "after the open, before any probe or leg: $($hr[2])"
            [Console]::Error.WriteLine("BATCH_USAGE $(if ($legPlanMode) { "LEG_PLAN_REFUSED reason=$($hr[0])$(if ($hr[1] -gt 0) { " item=$($hr[1])" })" } else { $hr[0] }) $($hr[2]) (found after the open: no probe or leg ran; the lease is closed)")
            Set-Stop $hr[0] 2
        } else {
            $b.leaseId = [string]$openLb.value.leaseId; $b.held = [string]$adm.heavySlotHeld; $b.slot = $adm.slot; $b.leaseMinutes = $adm.leaseMinutes
            $b.leaseUntilEpoch = $openLb.value.untilEpoch; $b.openWaitedSec = $adm.waitedSec; $b.openRequests = $adm.leaseRequests; $b.refusals = @($adm.leaseRefusals)
            if ($null -eq $leaseEnd) { $leaseEnd = $openReadUtc }   # cannot place the lease's end: no leg fits
            # Where the lease began, for the ledger: its end less the minutes it asked for, never before the open was submitted.
            $leaseStartUtc = $(if ($b.leaseMinutes) { $leaseEnd.AddMinutes(-[double]$b.leaseMinutes) } else { $openSubmitUtc })
            if ($leaseStartUtc -lt $openSubmitUtc) { $leaseStartUtc = $openSubmitUtc }
            if ($leaseStartUtc -gt $openReadUtc) { $leaseStartUtc = $openReadUtc }
            # CAPS a and c: the legs never plan past -LeaseCapSec after the open was read, nor past the budget the 3 h window had left.
            $capEnd = $openReadUtc.AddSeconds([Math]::Min($LeaseCapSec, [Math]::Max(0, $bw.budgetRoomSec)))
            if ($leaseEnd -gt $capEnd) { $b.leaseEndClamp = "until=$($leaseEnd.ToString('o')) clamped to $($capEnd.ToString('o')) (capSec=$LeaseCapSec budgetRoomSec=$($bw.budgetRoomSec))"; $leaseEnd = $capEnd }
            $b.leaseEndUtc = $leaseEnd.ToString('o')
            L "BATCH_OPEN batch=$batchNo token=$token lease=$($b.leaseId) held=$($b.held) minutes=$($b.leaseMinutes) roomSec=$([int]($leaseEnd - [DateTime]::UtcNow).TotalSeconds) openWaitedSec=$($b.openWaitedSec) refusals=$(@($b.refusals).Count)"
            # (3) the legs, under the lease
            # r3 (Grok G1 on #817): the agent releases this lease after LeaseBatchIdleSec with no job, and a probe's gate wait submits none, so no in-lease probe may wait past that
            # bound less -ProbeIdleMarginSec, counted from the last agent job this runner saw end under the lease (Get-IdleAllowanceSec). r3 pass 2 (adversary A2): the bound is
            # the RUNNING agent's own, published in admission.leaseBatch.idleSec; an agent that predates the field gives the agent script's param default. Neither: nothing runs.
            # r4 (Grok G7): only an ABSENT field falls back to the script default; a field that is there but invalid fails closed below (the running agent's bound is unknown)
            $pubIdle = Get-PublishedIdleBound $openLb.value
            $batchIdleSec = $(if ($pubIdle.state -ceq 'VALID') { $pubIdle.sec } elseif ($pubIdle.state -ceq 'ABSENT') {
                if ($null -eq $agentIdleSec) { $agentIdleSec = Get-AgentLeaseBatchIdleSec (Join-Path $here '..\bachelor\ultra-magnus-agent.ps1') }; $agentIdleSec } else { $null })
            # r16 pass 33 (adversary-09c35318.json A4): the bound an idle why of THIS lease must print is the one its agent published; the script default (an agent that
            # predates the field, which may run with another -LeaseBatchIdleSec) is no such evidence, so nothing is recorded then and only the range is checked
            $script:leaseIdleBoundSec = $(if ($pubIdle.state -ceq 'VALID') { $pubIdle.sec } else { $null })
            if ($null -eq $batchIdleSec) {
                $b.endReason = 'AGENT_IDLE_BOUND_UNKNOWN'
                $b.endDetail = $(if ($pubIdle.state -ceq 'INVALID') { "the agent published admission.leaseBatch.idleSec=$($pubIdle.text), not a whole number of seconds in 10..1800 (the agent's -LeaseBatchIdleSec range): its idle bound is unknown, so no probe or leg runs on lease $($b.leaseId)" }
                    else { "the agent published no admission.leaseBatch.idleSec and its script ($(Join-Path $here '..\bachelor\ultra-magnus-agent.ps1')) gives no LeaseBatchIdleSec default: no probe or leg runs on lease $($b.leaseId)" })
                Set-Stop 'AGENT_IDLE_BOUND_UNKNOWN' 10; LogBest "AGENT_IDLE_BOUND_UNKNOWN batch=$batchNo lease=$($b.leaseId) published=$($pubIdle.text) (no probe or leg runs on it; the lease is closed)"
            } else {
                # r4 (Grok G6): the bound the run actually uses (the published one may be tighter than the script default checked before the lease)
                $idleRefusal = Get-IdleBoundConfigRefusal $batchIdleSec $(if ($pubIdle.state -ceq 'VALID') { 'published by the running agent' } else { 'the agent script default' })
                if ($idleRefusal) {
                    $b.endReason = 'IDLE_BOUND_CONFIG_REFUSED'; $b.endDetail = "${idleRefusal}: no probe or leg runs on lease $($b.leaseId)"
                    Set-Stop 'IDLE_BOUND_CONFIG_REFUSED' 15; LogBest "IDLE_BOUND_CONFIG_REFUSED batch=$batchNo lease=$($b.leaseId) idleSec=$batchIdleSec probeIdleMarginSec=$ProbeIdleMarginSec cooldownSec=$CooldownSec (no probe or leg runs on it; the lease is closed)"
                }
            }
            $probeIdleCap = $(if ($null -ne $batchIdleSec) { [int]$batchIdleSec - $ProbeIdleMarginSec } else { 0 })
            # the open's job ended no later than its result was read; r3 adversary pass 2 A1: from THAT instant, so the guard and the BATCH_OPEN log append since are spent too.
            # r4 (adversary r4 A1): the instant the result RETURNED (before the liveness cleanup), moved earlier to the agent's own endedUtc for the open (Get-AgentJobEndTs)
            # r10 (sol r9b 9a56fa7a-A1): from the open's submit, never from its endedUtc/startedUtc (agent wall-clock stamps a step during the job moves)
            $idleAnchorTs = Get-AgentJobEndTs $(if ($null -ne $openResultTs) { $openResultTs } else { $openReadTs }) $openSubmitTs
            $attempt = 0
            $launchShort = $false
            while ($pending.Count -gt 0 -and $null -eq $b.endReason) {
                $leg = $pending[0]; $inFlightLeg = $null
                if ($script:RunOutputAliased) { Stop-BatchOnSuppression $b; break }   # r7: a write refused anywhere in the batch: no probe or leg runs after it
                if ([DateTime]::UtcNow -ge $deadline) { $b.endReason = 'DEADLINE'; Set-Stop 'DEADLINE' 3; break }
                # r5b (Grok G1): no probe and no leg without the venue claim. Lost (NOT_OURS / ABSENT) or past its last good expiry, the batch ends CLAIM_LOST
                # (uncounted); the legs already run stay as measured and the rest go to the next batch, which takes the claim again.
                $cl = Get-VenueClaimKeeperLoss -Keeper $claimKeeper -ClaimExpiresUtc $claim.expiresUtc
                if ($cl) { $b.endReason = 'CLAIM_LOST'; $b.endDetail = "before the probe of leg $($leg.name): $($cl.detail)"; L "CLAIM_LOST batch=$batchNo leg=$($leg.name) phase=probe $($cl.detail)"; break }
                $room = [int](($leaseEnd - [DateTime]::UtcNow).TotalSeconds) - $LeaseMarginSec
                if ($room -lt $legBudget) {
                    $b.endReason = 'LEASE_REMAINING_SHORT'; $b.endDetail = "roomSec=$room < legBudgetSec=$legBudget (leaseMarginSec=$LeaseMarginSec): leg $($leg.name) goes to the next batch"
                    break
                }
                $attempt++
                $probeWait = [int][Math]::Max(0, [Math]::Min([Math]::Min($ProbeMaxWaitSec, (Get-IdleAllowanceSec)), $room - $legBudget))   # r3 (Grok G1): and under the agent's idle bound
                # adversary r1b A1: a re-probe during a thermal wait may wait for quiet only for what is left of the thermal cap. Its fixed sample window and the remote
                # job's own queue limits still run and are not bounded here: the cap is a soft budget (cap + one probe), see the Get-VenueThermalProbeBudget comment
                # r6 (adversary r5 A1): that cut is made at the dispatch (Invoke-QuietProbe), after every check that can stall, never here at the loop top
                $thw = $legThermal[$leg.name]
                $thermalActive = ($ThermalWaitCapSec -gt 0 -and $null -ne $thw -and $null -ne $thw.firstHotUtc -and $thw.batch -eq $batchNo)
                # r4 (adversary r3 pass 2 A1, Dot c5946322): the deadline is checked against the monotonic clock IMMEDIATELY before the dispatch. $thw.reprobePending is set by the sites
                # that log, then sleep, then come back here to re-probe (the poll sleep and the busy retry), so the elapsed time they spent counts: a stalled log append or a late
                # wakeup that carried the wait past the deadline ends it as the same typed skip the cap makes, with no further probe (the previous probe's reading, $q, is the one skipped on).
                $expiredBeforeProbe = $false
                if ($thermalActive -and $thw.reprobePending) {
                    $thw.reprobePending = $false
                    $expiredBeforeProbe = -not (Get-VenueThermalProbeBudget -CapSec $ThermalWaitCapSec -DispatchGraceSec $ThermalDispatchGraceSec -ElapsedSec (Get-ThermalElapsedSec $thw -Ceiling) -SlowestReprobeSec $thw.slowProbeSec -WantSleepSec $ThermalPollSec).mayDispatchNow
                }
                $probeEndUtc = $null; $probeEndTs = 0L
                if ($expiredBeforeProbe) { $probeSec = 0 } else {
                $tProbeTs = [Diagnostics.Stopwatch]::GetTimestamp()
                $qNew = Invoke-QuietProbe $leg.name "b$('{0:00}' -f $batchNo)-a$attempt" $probeWait $(if ($thermalActive) { $thw } else { $null })
                if ($qNew.expiredBeforeDispatch) { $expiredBeforeProbe = $true; $probeSec = 0 } else {
                $q = $qNew
                $probeSec = [int][Math]::Ceiling([Math]::Max(0.0, ([Diagnostics.Stopwatch]::GetTimestamp() - $tProbeTs) / [double][Diagnostics.Stopwatch]::Frequency))   # adversary r2b A2: monotonic
                if ($q.verdict -ceq 'WRITE_REFUSED' -or $script:RunOutputAliased) { Stop-BatchOnSuppression $b; break }   # r7: the probe's outputs were refused
                if ($q.verdict -ceq 'CLAIM_LOST') { $b.endReason = 'CLAIM_LOST'; $b.endDetail = "at the probe's launch for leg $($leg.name): $($q.reason)"; L "CLAIM_LOST batch=$batchNo leg=$($leg.name) phase=probe-launch $($q.reason)"; break }
                # r9 (adversary r9 A2): the lease ended while the probe's guards ran: no probe, the leg goes to the next batch, and that is no budget the lease cannot hold ($launchShort)
                if ($q.verdict -ceq 'LEASE_SHORT') { $launchShort = $true; $b.endReason = 'LEASE_REMAINING_SHORT'; $b.endDetail = "at the probe's launch for leg $($leg.name): $($q.reason): it goes to the next batch"; break }
                # adversary r4 A2: the instant the probe returned is the instant of its reading: the first hot reading starts the cap there, not after the QUIET log line below.
                # r6 (adversary r5 A2): and not after the probe's evidence write either: the instant is the one Invoke-QuietProbe took when it observed the child's result
                $probeEndTs = $q.endTs; $probeEndUtc = $q.endUtc
                # r3 pass 2 (adversary A1): a probe that MEASURED ran agent jobs, which restart the agent's idle clock: QUIET just after its last sample, COOLDOWN_UNMET within one
                # -RecheckSec of its end (it re-probes every -RecheckSec). A busy gate (GATE_BUSY) ran none: the anchor stays where it was.
                # r12 (adversary-7fdbd64d.json A2): a GATE_CUTOFF phase=after-probe did run one agent job, but leaving the anchor earlier than that job only shortens the
                # allowance the runner counts (the agent's idle clock restarted later), so it is the safe side of the agent's bound.
                # r4 pass 2 (adversary A1): the probe's return is AFTER its last agent job ended by however long the child took to finish (a gate-log append, its exit), which the
                # runner cannot see. The only instant provably no later than that job's end is the probe's dispatch: a measuring probe moves the anchor there, never past it.
                if ($q.verdict -ceq 'QUIET' -or $q.verdict -ceq 'COOLDOWN_UNMET') { $idleAnchorTs = [Math]::Max($idleAnchorTs, $q.startTs) }
                if ($null -ne $q.maxWaitSec) { $probeWait = $q.maxWaitSec }   # the wait the probe was given (cut at its dispatch), for the QUIET line
                if ($q.foreignFloor -and -not $legForeign.ContainsKey($leg.name)) { $legForeign[$leg.name] = $q.foreignFloorLine }
                LogBest "QUIET leg=$($leg.name) batch=$batchNo phase=in-lease exit=$($q.code) verdict=$($q.verdict) mean=$(Format-Mean $q.mean) maxWaitSec=$probeWait roomSec=$room$(if ($q.reason) { " reason=$($q.reason)" })$(if ($q.foreignFloor) { ' foreignFloor=1' })"
                }
                }
                if ($q.verdict -ceq 'USAGE') { $b.endReason = 'PROBE_USAGE'; Set-Stop 'USAGE' 2; break }
                if ($q.verdict -ceq 'GATE_UNREADABLE') { $b.endReason = 'PROBE_GATE_UNREADABLE'; Set-Stop 'GATE_UNREADABLE' 4; break }
                if ($q.verdict -ceq 'HOST_MISMATCH') { $b.endReason = 'PROBE_HOST_MISMATCH'; Set-Stop 'HOST_MISMATCH' 5; break }
                if ($q.verdict -ceq 'VENUE_QUIET_UNKNOWN') { $b.endReason = 'PROBE_VENUE_QUIET_UNKNOWN'; $b.endDetail = $q.reason; Set-Stop 'VENUE_QUIET_UNKNOWN' 6; break }
                # LEASE-BATCH-IDLE-END-UNSEEN-1: the probe may have waited past the agent's idle bound with no job submitted: if the agent released this lease as idle, the reading
                # above was taken on a lease that is gone. No leg is launched on it and no more room is counted: the batch ends typed (never LEASE_LOST) and the leg goes to the next batch.
                # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1: any agent end of this lease, not idle only. A gated job of another batch ends it (other-job) and its running\ marker reads
                # GATE_BUSY here, which never moves the idle anchor: unseen, the batch re-probed every ~2 s until LEASE_REMAINING_SHORT on a lease the agent no longer held.
                $ie = Get-LeaseAgentEnd $token ([string]$b.leaseId)
                if ($null -ne $ie) {
                    # r2 (adversary r2 A2, opus r1 H1): the agent's instant by what ConvertFrom-Json handed back, never through [string] (that drops a DateTime's zone); r2 (adversary r2 A1):
                    # the log line is best effort. r4 (Grok G9): both live in Set-BatchLeaseIdleEnded, shared with every other site that types this end
                    if ((Get-LeaseAgentEndClass $ie) -ceq 'LEASE_IDLE_ENDED') { Set-BatchLeaseIdleEnded $b $ie $leg.name "while the probe for leg $($leg.name) waited: no leg launched, it goes to the next batch" "the probe's reading is void: no leg launched, no more room counted"; break }
                    Set-BatchLeaseAgentEnded $b $ie $leg.name "while the probe for leg $($leg.name) waited: no leg launched, it goes to the next batch uncounted" "the probe's reading is void: no leg launched, no more room counted"
                    break
                }
                # adversary r2b A3: the leg's thermal state is made here, so the first KNOWN heat reading counts even from a busy (COOLDOWN_UNMET) probe: heatAtProbe is
                # the leg's reading right after its predecessor, which the spread measures heavy keys from
                $th = $legThermal[$leg.name]
                if ($null -eq $th) { $th = [ordered]@{ firstHeat = $null; firstHeatText = $null; firstHotUtc = $null; firstHotTs = 0L; batch = $batchNo; waitSec = 0; slowProbeSec = 0; reprobePending = $false; doneWaitSec = 0; doneOvershootSec = 0; polls = 0; skips = 0; startGate = $null }; $legThermal[$leg.name] = $th }
                # adversary r1 A6: the first reading belongs to the leg's CURRENT predecessor, so it is taken again after a re-queue or in a new batch
                if ($th.batch -ne $batchNo) { $th.firstHotUtc = $null; $th.firstHeat = $null; $th.slowProbeSec = 0; $th.doneWaitSec = 0; $th.doneOvershootSec = 0; $th.batch = $batchNo }
                # r9 (sol r8 B1): the first KNOWN reading is kept: an unknown first reading (its leg then returned VENUE_NOT_QUIESCENT, never played) is replaced by the retry's known
                # one, which still follows the same predecessor. The RETRY row already written keeps the unknown it was written with.
                if (($null -eq $th.firstHeat -and ($q.verdict -ceq 'QUIET' -or $q.heat -cne 'unknown')) -or ($th.firstHeat -ceq 'unknown' -and [string]$q.heat -cin @('hot', 'clear'))) { $th.firstHeat = $q.heat; $th.firstHeatText = $q.heatText }
                # adversary r3 A1 / Dot B2: ONE function (Get-VenueThermalProbeBudget) decides whether another probe may start. A probe that ran DURING the wait is a re-probe and feeds
                # the slowest-so-far; the probe that made the first hot reading is not counted, so the first hot reading always gets a cooling sleep and one re-probe
                if ($thermalActive) { $th.slowProbeSec = [int][Math]::Max($th.slowProbeSec, $probeSec) }
                $thElapsed = $(if ($thermalActive) { Get-ThermalElapsedSec $th } else { 0 })
                $thBudget = $(if ($thermalActive) { Get-VenueThermalProbeBudget -CapSec $ThermalWaitCapSec -DispatchGraceSec $ThermalDispatchGraceSec -ElapsedSec $thElapsed -SlowestReprobeSec $th.slowProbeSec -WantSleepSec $ThermalPollSec } else { $null })
                # adversary r2b A1: while a thermal wait is active, a busy (non-QUIET) probe is the cap's business when it reads hot, and ALWAYS once the cap has run out
                # (whatever its heat): such probes used to retry here without limit, past the cap and unrecorded. They fall through to the gate below as hot, which
                # waits (cap not reached) or skips the leg (cap reached): a leg is never launched on a busy probe, and no probe starts after the cap but the one that
                # ended it.
                $noMoreProbe = ($thermalActive -and -not $thBudget.mayStartProbe)
                if ($q.verdict -cne 'QUIET' -and -not ($thermalActive -and ($q.heat -ceq 'hot' -or $noMoreProbe))) {
                    # COOLDOWN_UNMET (a measured busy desktop, a foreign floor included) or GATE_BUSY: retry INSIDE this lease, never a release and a new request.
                    $b.retries++; $b.probeRetries++
                    # r3 (fable r2): with less room left after the leg's budget than one -RecheckSec, a busy probe ends the batch (the leg goes to the next one)
                    # instead of re-probing back to back, one probe and one light agent job per spin, until the room runs out.
                    $roomNow = [int](($leaseEnd - [DateTime]::UtcNow).TotalSeconds) - $LeaseMarginSec
                    if (($roomNow - $legBudget) -lt $RecheckSec) {
                        $b.endReason = 'LEASE_REMAINING_SHORT'; $b.endDetail = "after a busy probe ($($q.verdict)) roomSec=$roomNow - legBudgetSec=$legBudget < recheckSec=${RecheckSec}: leg $($leg.name) goes to the next batch"
                        break
                    }
                    L "RETRY_IN_LEASE leg=$($leg.name) batch=$batchNo reason=$($q.verdict) mean=$(Format-Mean $q.mean) roomSec=$room"
                    if ($thermalActive) { $th.reprobePending = $true }   # r4: the next iteration re-checks the deadline right before it dispatches (the log write above may have stalled)
                    if ($q.verdict -ceq 'GATE_BUSY') {
                        # r3 pass 2 (adversary A1): from the room left NOW (not the loop top's), and never past a few seconds after the agent's idle bound: a long -ClaimPollSec
                        # sleep cannot carry the batch past the idle release into a room-short end that hides it (the next probe's receipt read types it LEASE_IDLE_ENDED)
                        $busySleep = [int][Math]::Max(1, [Math]::Min([Math]::Min($ClaimPollSec, $roomNow - $legBudget), [long](Get-IdleAllowanceSec) + $ProbeIdleMarginSec + 5))
                        # adversary r3 A1: during a thermal wait the next probe starts no later than the deadline less the slowest re-probe (the same budget function as the poll sleep).
                        # r4: read the clock AFTER the log write, so a stalled append shortens (or removes) the sleep instead of being added to it
                        if ($thermalActive) { $busySleep = (Get-VenueThermalProbeBudget -CapSec $ThermalWaitCapSec -DispatchGraceSec $ThermalDispatchGraceSec -ElapsedSec (Get-ThermalElapsedSec $th) -SlowestReprobeSec $th.slowProbeSec -WantSleepSec $busySleep).sleepSec }
                        # adversary-ec9076a5.json A1 (sibling), adversary-b6806aae.json A1: a thermal wait's busy-retry sleep is cut to the whole seconds left before -DeadlineUtc too, AFTER the budget
                        # above: the budget's -WantSleepSec starts at 1, so a cut made before it (to 0 with under a second left) was an argument error that ended the batch BATCH_ERROR (exit 12)
                        # instead of DEADLINE (exit 3). Cut here, a 0 only skips the sleep and the loop top ends the batch DEADLINE (as the poll sleep below does)
                        if ($thermalActive) { $busySleep = [int][Math]::Min([double]$busySleep, [Math]::Max(0L, [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds))) }
                        if ($busySleep -gt 0) { Start-Sleep -Seconds $busySleep }
                    }
                    continue
                }
                # item 10 (BACHELOR-THERMAL-GATE-WAIT-1): WAIT FOR COOL. The QUIET probe's heat reading (the agent's feed and rule) must be clear before launch:
                # hot -> re-probe every -ThermalPollSec up to -ThermalWaitCapSec from the first hot reading in this batch; still hot then -> THERMAL_HOT_SKIPPED and
                # re-queued at the end (at most -ThermalRequeueMax times, then the leg is THERMAL_HOT_SKIPPED for good), never run and discarded. (Unknown heat: item 11 below; never counted while the gate is on.)
                $gateHeat = $(if ($q.verdict -cne 'QUIET') { 'hot' } else { $q.heat })   # a busy probe reaches here only on the hot / cap-ran-out route above
                # item 11 (BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1, widened by BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r1): EVERY leg is held to the tighter start-heat ceiling too, paced or unpaced,
                # CPU or CUDA. Its verdict is clear | warm | hot | unknown (VenueThermalGate.psm1 Get-VenueUnpacedCpuStartHeat); every verdict but clear feeds the SAME wait / cap machinery as hot,
                # so the cap, the poll and the idle allowance govern it unchanged. r2 (sol r1 B1, hub ruling): unknown heat (no tele line, a missing or non-finite or negative mean, a missing
                # throttled count) is NEVER clear for ANY leg, paced or unpaced, CPU or CUDA, whether it is the first reading or follows a warm one that caused a wait: a leg that has not
                # established cooling waits and, at the cap, runs tagged CAP_HIT_UNKNOWN (uncounted). This replaces item 10's "unknown heat runs" while the gate is on.
                # Only -ThermalWaitCapSec 0 leaves a leg on the agent's rule alone ($startVerdict stays $null and no field is written).
                $startVerdict = $null
                if ($ThermalWaitCapSec -gt 0) {
                    $startVerdict = $(if ($q.verdict -cne 'QUIET') { 'hot' } else { Get-VenueUnpacedCpuStartHeat -Heat $q.heat -MeanC $q.heatMeanC -Throttled $q.heatThrottled -MaxMeanC $StartMaxMeanC -MaxThrottledRows $StartMaxThrottledRows })
                    $gateHeat = $(if ($startVerdict -ceq 'clear') { 'clear' } else { 'hot' })
                }
                # adversary r4 A2: a first hot reading is anchored at the probe's return ($probeEndUtc / $probeEndTs), and the gate is asked with the monotonic time since it, so whatever the
                # runner spent between the probe and here (a stalled log append) is already part of the wait
                $gFirstUtc = $th.firstHotUtc; $gFirstTs = $th.firstHotTs
                if ($null -eq $gFirstUtc -and $gateHeat -ceq 'hot' -and $null -ne $probeEndUtc) { $gFirstUtc = $probeEndUtc; $gFirstTs = $probeEndTs }
                $gs = $(if ($ThermalWaitCapSec -gt 0) { Get-VenueThermalGateStep -Heat $gateHeat -FirstHotUtc $gFirstUtc -NowUtc $(if ($null -ne $gFirstUtc) { Get-VenueThermalNowUtc -FirstHotUtc $gFirstUtc -FirstHotTimestamp $gFirstTs -NowTimestamp ([Diagnostics.Stopwatch]::GetTimestamp()) } else { [DateTime]::UtcNow }) -CapSec $ThermalWaitCapSec } else { [pscustomobject]@{ step = 'RUN'; firstHotUtc = $null; waitSec = 0; remainingSec = 0 } })
                if ($null -eq $th.firstHotUtc -and $null -ne $gs.firstHotUtc) { $th.firstHotTs = $gFirstTs }
                $th.firstHotUtc = $gs.firstHotUtc; $th.waitSec = $gs.waitSec
                # adversary r1 A9 / r1b A2, r3 (Dot B2): a re-probe is started only if the SLOWEST re-probe so far says it can end inside the cap: the sleep is shortened to fit,
                # and only when not even a 1 s sleep fits is the leg skipped now. The probe that made the first hot reading is not a re-probe and is not counted, so the first
                # hot reading always gets one cooling sleep (Get-VenueThermalProbeBudget). r2 (Dot P2): that is an estimate, not a guarantee. The probe's remote sample window
                # and job queue limits cannot be bounded from here, so a later probe slower than the one before can end past the cap. The cap is therefore a SOFT
                # budget, cap + one probe: a leg still hot then is skipped (never run hot), and a leg that reads clear then runs, and the receipt records the excess
                # as thermalWaitOvershootSec (max(0, waitSec - cap)) so no row claims a wait inside the cap that was not
                $gb = Get-VenueThermalProbeBudget -CapSec $ThermalWaitCapSec -DispatchGraceSec $ThermalDispatchGraceSec -ElapsedSec ([int]$gs.waitSec) -SlowestReprobeSec ([int]$th.slowProbeSec) -WantSleepSec $ThermalPollSec
                if ($gs.step -ceq 'WAIT' -and (-not $gb.mayStartProbe -or $expiredBeforeProbe)) { $gs = [pscustomobject]@{ step = 'SKIP'; firstHotUtc = $gs.firstHotUtc; waitSec = $gs.waitSec; remainingSec = 0 } }
                if ($gs.step -ceq 'WAIT') {
                    # r1b A4: counted before the room check, so a batch that ran short waiting for heat never reads as LEG_BUDGET_EXCEEDS_LEASE
                    $th.polls++; $b.thermalWaits++
                    $roomNow = [int](($leaseEnd - [DateTime]::UtcNow).TotalSeconds) - $LeaseMarginSec
                    if (($roomNow - $legBudget) -lt 1) {
                        $b.endReason = 'LEASE_REMAINING_SHORT'; $b.endDetail = "waiting for heat ($($q.heatText), waitSec=$($gs.waitSec)) roomSec=$roomNow - legBudgetSec=${legBudget}: leg $($leg.name) goes to the next batch"
                        break
                    }
                    $sleep = [int][Math]::Max(1, [Math]::Min($gb.sleepSec, $roomNow - $legBudget))
                    L "THERMAL_WAIT leg=$($leg.name) batch=$batchNo heat=hot ($($q.heatText)) waitSec=$($gs.waitSec) capSec=$ThermalWaitCapSec sleepSec=$sleep roomSec=$roomNow"
                    # r4 (adversary r3 pass 2 A1, Dot c5946322): the sleep was planned BEFORE the log write above, which may have stalled. The budget is asked again with the clock read
                    # now and the sleep is cut to what is left of the allowance (none at all when it is gone); the next iteration then re-checks the deadline before it dispatches.
                    $th.reprobePending = $true
                    $sleep = (Get-VenueThermalProbeBudget -CapSec $ThermalWaitCapSec -DispatchGraceSec $ThermalDispatchGraceSec -ElapsedSec (Get-ThermalElapsedSec $th) -SlowestReprobeSec ([int]$th.slowProbeSec) -WantSleepSec $sleep).sleepSec
                    # r5 pass 2 (adversary r5 A2): the poll sleep runs no agent job, so it never runs past what is left of the agent's idle allowance (a -ThermalPollSec above it let the
                    # agent release the lease under every hot wait: idle ends, then LEASE_IDLE_CHURN, before the thermal skip and re-queue). The re-probe, a measuring one, restarts it.
                    $sleep = [int][Math]::Min([long]$sleep, [Math]::Max(0L, [long](Get-IdleAllowanceSec)))
                    # adversary-ec9076a5.json A1: nor past -DeadlineUtc (this card makes a warm unpaced CPU start WAIT where the base saw it as clear): the sleep is cut to the whole seconds left, read now
                    # (after the log writes above), and the loop top then ends the batch DEADLINE instead of the lease being held past it
                    $sleep = [int][Math]::Min([double]$sleep, [Math]::Max(0L, [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)))
                    if ($sleep -gt 0) { Start-Sleep -Seconds $sleep }
                    continue
                }
                # item 11: the typed start-heat decision of a leg (every leg while the gate is on). A wait that ran out while the leg was still WARM (above the ceiling, not hot by the agent's rule) or UNKNOWN does not
                # skip the leg: it is admitted TAGGED (class THERMAL_WARM_UNMET, uncounted), never as a quiet leg. A hot reading, or a busy probe, still skips exactly as before.
                $startDec = $null
                if ($null -ne $startVerdict -and $gs.step -cne 'WAIT') { $startDec = Get-VenueStartHeatDecision -Verdict $startVerdict -Step $gs.step -Quiet ($q.verdict -ceq 'QUIET') -WaitSec ([int]$gs.waitSec) }
                # adversary-4467a420.json A1: the tagged admission is a CAP hit, never earlier. The gate turns WAIT into SKIP as soon as no further re-probe can END inside the cap (Get-VenueThermalProbeBudget;
                # a slow probe can do that with most of the cap unspent). Such a leg is admitted tagged only after the REST of the cap has been waited out here (no probe: none fits), bounded by the agent's
                # idle allowance and the lease room; when the rest cannot be waited out, the leg is not admitted: it is skipped and re-queued exactly as before (never run on a wait that ended early).
                if ($null -ne $startDec -and $startDec.decision -cin @('CAP_HIT_WARM', 'CAP_HIT_UNKNOWN') -and [int]$gs.waitSec -lt $ThermalWaitCapSec) {
                    $capLeft = [int]($ThermalWaitCapSec - [int]$gs.waitSec)
                    $roomNow = [int](($leaseEnd - [DateTime]::UtcNow).TotalSeconds) - $LeaseMarginSec
                    # adversary-ea4fbc7e.json A1: the rest of the cap also ends before -DeadlineUtc (the launch below ends the batch DEADLINE at or after it, so a sleep that ran past it would only lose the leg)
                    if ($capLeft -le [long](Get-IdleAllowanceSec) -and ($roomNow - $capLeft - $legBudget) -ge 1 -and [DateTime]::UtcNow.AddSeconds($capLeft + 1) -lt $deadline) {
                        L "START_HEAT_CAP_WAIT leg=$($leg.name) batch=$batchNo verdict=$startVerdict waitSec=$($gs.waitSec) capSec=$ThermalWaitCapSec capLeftSec=$capLeft (no further re-probe fits inside the cap: the rest of it is waited out, then the leg runs tagged)"
                        # adversary-b51c2634.json A2 / A3: the log append above may have stalled, so what is left of the cap, of the agent's idle allowance and of the lease room is read AGAIN with the
                        # clock now (the sleep is no longer the one planned before the append), and the wait the row records is the elapsed time, not the cap. When the append used up the rest of the
                        # cap there is nothing to sleep; when the allowance or the room no longer covers the rest, the leg is skipped as before (never admitted on a wait that ended early).
                        $capLeftNow = [int][Math]::Max(0, [int]$ThermalWaitCapSec - (Get-ThermalElapsedSec $th))
                        # adversary-9bed3018.json A1: whichever way the checks below go (admitted after the rest, or skipped because the rest no longer fits), the wait the receipt and the log carry is
                        # the elapsed one, the stall included
                        $elapsedAfterLog = [int][Math]::Max([int]$gs.waitSec, (Get-ThermalElapsedSec $th -Ceiling))
                        $gs = [pscustomobject]@{ step = 'SKIP'; firstHotUtc = $gs.firstHotUtc; waitSec = $elapsedAfterLog; remainingSec = 0 }
                        $th.waitSec = $elapsedAfterLog
                        $roomAfterLog = [int](($leaseEnd - [DateTime]::UtcNow).TotalSeconds) - $LeaseMarginSec
                        # (the deadline is read again here too: the append above may have stalled, and a stalled one must not start a sleep that ends past -DeadlineUtc)
                        if ($capLeftNow -le [long](Get-IdleAllowanceSec) -and ($roomAfterLog - $capLeftNow - $legBudget) -ge 1 -and [DateTime]::UtcNow.AddSeconds($capLeftNow + 1) -lt $deadline) {
                            if ($capLeftNow -gt 0) { Start-Sleep -Seconds $capLeftNow }
                            $waitedSec = [int][Math]::Max([int]$ThermalWaitCapSec, (Get-ThermalElapsedSec $th -Ceiling))
                            $gs = [pscustomobject]@{ step = 'SKIP'; firstHotUtc = $gs.firstHotUtc; waitSec = $waitedSec; remainingSec = 0 }
                            $th.waitSec = $gs.waitSec
                            $startDec = Get-VenueStartHeatDecision -Verdict $startVerdict -Step 'SKIP' -Quiet ($q.verdict -ceq 'QUIET') -WaitSec ([int]$gs.waitSec)
                        }
                        else { $startDec = $null }
                    }
                    else { $startDec = $null }
                }
                if ($gs.step -ceq 'SKIP' -and -not ($null -ne $startDec -and $startDec.admit)) {
                    $th.skips++; $requeue = ($th.skips -le $ThermalRequeueMax); $th.firstHotUtc = $null; $th.slowProbeSec = 0
                    $skipFirstHeat = $th.firstHeat; $skipFirstHeatText = $th.firstHeatText; $th.firstHeat = $null; $th.firstHeatText = $null
                    $row = [ordered]@{ batch = $batchNo; attempt = $attempt; status = 'THERMAL_HOT_SKIPPED'; outcome = 'NOT_RUN'; class = 'THERMAL_HOT_SKIPPED'; counted = $false
                        thermalWaitSec = $gs.waitSec; thermalWaitOvershootSec = [int][Math]::Max(0, $gs.waitSec - $ThermalWaitCapSec); heatAtProbe = $skipFirstHeat; heatAtProbeText = $skipFirstHeatText; heatAtSkip = $q.heatText; skips = $th.skips; requeued = $requeue }
                    $b.legs.Add([pscustomobject]$row); Add-PlanIdentity $b.legs[$b.legs.Count - 1] $leg; $b.thermalSkips++
                    $pending.RemoveAt(0)
                    if ($requeue) { $pending.Add($leg) } else { Add-Result $leg 'THERMAL_HOT_SKIPPED' $row; if ($exitCode -eq 0) { $exitCode = 7 } }
                    L "LEG $($leg.name) THERMAL_HOT_SKIPPED batch=$batchNo heat=hot ($($q.heatText)) waitSec=$($gs.waitSec) capSec=$ThermalWaitCapSec overshootSec=$([int][Math]::Max(0, $gs.waitSec - $ThermalWaitCapSec)) softBudget=cap+oneProbe$(if ($expiredBeforeProbe) { ' expiredBeforeProbe=1' }) skips=$($th.skips) requeued=$requeue (not run: never run and discarded)"
                    continue
                }
                # adversary r4 A1: the wait ends here (the reading was clear, or the gate is off): a retry of this leg after VENUE_NOT_QUIESCENT starts from no wait, and a hot
                # reading then starts a fresh one. Left set, the finished wait's deadline would govern the retry's probe (no admission, a quiet wait clamped to 0).
                # adversary r4 pass 2 A5: what that wait cost stays in the leg's receipt totals (a retry's fresh gate overwrote waitSec with 0 and the receipt lost it)
                $th.doneWaitSec = [int]($th.doneWaitSec + $th.waitSec); $th.doneOvershootSec = [int]($th.doneOvershootSec + [Math]::Max(0, $th.waitSec - $ThermalWaitCapSec)); $th.waitSec = 0
                $th.firstHotUtc = $null; $th.slowProbeSec = 0; $th.reprobePending = $false
                # item 11: the gate's decision for this leg, on its receipt row (startHeat*) and as one log line; only -ThermalWaitCapSec 0 leaves a leg with none
                $th.startGate = $null
                if ($null -ne $startDec) {
                    $th.startGate = [pscustomobject]@{ decision = $startDec.decision; uncounted = $startDec.uncounted; verdict = $startVerdict; meanC = $q.heatMeanC; throttled = $q.heatThrottled; waitSec = [int]$th.doneWaitSec }
                    $sgMean = $(if ($q.heatMeanC -is [double] -and -not [double]::IsNaN($q.heatMeanC) -and -not [double]::IsInfinity($q.heatMeanC)) { $q.heatMeanC.ToString('0.0##', [Globalization.CultureInfo]::InvariantCulture) } else { 'unreadable' })
                    # r2 (fable r1 H2): the class no longer changes the gate, so the line names it (unpaced-cpu | other: #936's class, by the backend the leg RUNS) for the bench analysis that splits by it;
                    # it is read only here, once per decided leg (opus r1: no longer on every leg pass, nor at -ThermalWaitCapSec 0)
                    $sgClass = $(if (Test-LegUnpacedCpu $leg) { 'unpaced-cpu' } else { 'other' })
                    L "START_HEAT_GATE leg=$($leg.name) batch=$batchNo decision=$($startDec.decision) verdict=$startVerdict meanC=$sgMean throttled=$(if ($null -ne $q.heatThrottled) { $q.heatThrottled } else { 'unreadable' }) maxMeanC=$StartMaxMeanC maxThrottledRows=$StartMaxThrottledRows waitSec=$([int]$th.doneWaitSec) capSec=$ThermalWaitCapSec uncounted=$($startDec.uncounted) legClass=$sgClass"
                }
                # QUIET under the lease: the leg, on the same lease (r5b, Grok G1: while the claim is still this run's).
                $cl = Get-VenueClaimKeeperLoss -Keeper $claimKeeper -ClaimExpiresUtc $claim.expiresUtc
                if ($cl) { $b.endReason = 'CLAIM_LOST'; $b.endDetail = "before leg $($leg.name): $($cl.detail)"; L "CLAIM_LOST batch=$batchNo leg=$($leg.name) phase=leg $($cl.detail)"; break }
                $out = Join-Path $RunDir "leg-$($leg.name)-b$('{0:00}' -f $batchNo)-a$attempt.out.txt"
                if (-not (Test-RunDirWrite $out)) { Stop-BatchOnSuppression $b; break }   # r7: the leg's output is asked about before the leg starts, and again right before it is written
                $b.legsAttempted++
                $lArgs = @('-NoProfile', '-NonInteractive', '-File', $LegScript, '-Venue', $Venue, '-LegSpec', $leg.spec, '-SourceCommit', $leg.sourceCommit, '-BuildManifestSha256', $leg.buildManifestSha256, '-LeaseBatch', $token)
                if ($leg.backend) { $lArgs += @('-Backend', $leg.backend) }
                # r19 (sol r18 B1): the leg itself compares the bytes IT reads with the ones the export-budget preflight judged, and refuses before anything is generated or submitted
                # r3 (adversary pass 2 A2 class): THIS entry's own judged sha256 (every form carries it, and the plan check above proved it is the one its path was bound to)
                # R10 (key r10 B1): unconditional. Get-UnjudgedSpecRefusal refused an entry with no digest before any claim; a leg is never launched without the bound hash (an empty one fails the leg's own 64-hex pattern)
                $lArgs += @('-ExpectSpecSha256', [string]$leg.specSha256)
                if ($SheetCopyDir) { $lArgs += @('-SheetCopyDir', $SheetCopyDir) }
                if ($ReceiptRoot) { $lArgs += @('-ReceiptRoot', $ReceiptRoot) }   # LEASE-BATCH-RECEIPT-ROOT-1: the one leg call site, so an in-lease retry forwards it too; empty adds no argument
                L "LEG $($leg.name) RUN batch=$batchNo lease=$($b.leaseId) quietMean=$(Format-Mean $q.mean) roomSec=$room legBudgetSec=$legBudget spec=$($leg.spec) backend=$(if ($leg.backend) { $leg.backend } else { 'spec' })$(if ($legPlanMode) { " arm=$($leg.arm) sourceCommit=$($leg.sourceCommit) buildManifestSha256=$($leg.buildManifestSha256)" })"
                if ($script:RunOutputAliased) { $b.legsAttempted--; Stop-BatchOnSuppression $b; break }   # r7: the RUN line itself was refused: the leg is not started
                # r8 pass 3 (adversary r8 pass 2 A3): the launch is the leg's dispatch. The guards since the checks above (the output's, the RUN line's) can block on a share, so the
                # claim and the lease's room are asked again HERE: a lost claim, or less room than the leg's budget, starts nothing (the leg goes to the next batch)
                $cl = Get-VenueClaimKeeperLoss -Keeper $claimKeeper -ClaimExpiresUtc $claim.expiresUtc
                $roomAtLaunch = [int](($leaseEnd - [DateTime]::UtcNow).TotalSeconds) - $LeaseMarginSec
                # LEASE-BATCH-IDLE-END-UNSEEN-1 (adversary A1): and the run's deadline, so the receipt read after the probe (or any slow guard) cannot carry the run past it into a launch
                if ([DateTime]::UtcNow -ge $deadline) {
                    $b.legsAttempted--; $b.endReason = 'DEADLINE'; $b.endDetail = "at the launch of leg $($leg.name): the run deadline passed (deadline=$($deadline.ToString('o'))): no leg launched"
                    Set-Stop 'DEADLINE' 3; LogBest "DEADLINE batch=$batchNo leg=$($leg.name) phase=launch (the run deadline passed after the probe: no leg launched)"   # r2 (adversary r2 A1): typed first, logged best effort
                    break
                }
                if ($cl -or $roomAtLaunch -lt $legBudget) {
                    $b.legsAttempted--; $launchShort = -not $cl
                    if ($cl) { $b.endReason = 'CLAIM_LOST'; $b.endDetail = "at the launch of leg $($leg.name): $($cl.detail)"; L "CLAIM_LOST batch=$batchNo leg=$($leg.name) phase=launch $($cl.detail)" }
                    else { $b.endReason = 'LEASE_REMAINING_SHORT'; $b.endDetail = "at the launch of leg $($leg.name): roomSec=$roomAtLaunch < legBudgetSec=$legBudget (leaseMarginSec=$LeaseMarginSec): it goes to the next batch" }
                    break
                }
                $tLeg = [DateTime]::UtcNow; $tLegTs = [Diagnostics.Stopwatch]::GetTimestamp()
                # r3 (sol r2 B2): the leg runs only while the lease does. It is a bounded child: still running at the lease's end, it is killed with its whole
                # process tree (Kill($true), Invoke-VenueBoundedProcess) and typed LEASE_EXPIRED below. The agent stops its job at the same bound (lease-batch r3).
                $legBoundSec = [int][Math]::Max(1, [Math]::Floor(($leaseEnd - [DateTime]::UtcNow).TotalSeconds))
                # adversary r7 A2: Process.Start failing (a command line past 32767 characters, a missing exe) throws a Win32Exception before any child exists: the leg stays NOT_RUN.
                $inFlightLeg = $leg   # adversary r5 pass 2 A2: marked at the launch itself, so a throw while the RUN line was logged leaves a leg that never started NOT_RUN
                try { $lp = Invoke-VenueBoundedProcess -FilePath $pwshExe -ArgumentList $lArgs -TimeoutSec $legBoundSec } catch {
                    if ($_.Exception -is [ComponentModel.Win32Exception] -or $_.Exception.InnerException -is [ComponentModel.Win32Exception]) { $inFlightLeg = $null }
                    throw
                }
                # R2-RESIDUE-2 r1 (adversary A2 on 36c22ed2): a call whose process listing used the whole allowance launched NOTHING (started=$false): the leg is not consumed (no LEASE_EXPIRED row, no
                # cancel, nothing removed from pending) and goes to the next batch, exactly as a launch with too little room does above
                if ($lp.started -eq $false) {
                    $b.legsAttempted--; $launchShort = $true; $inFlightLeg = $null
                    $b.endReason = 'LEASE_REMAINING_SHORT'; $b.endDetail = "at the launch of leg $($leg.name): the process listing before its launch used the whole $legBoundSec s allowance (nothing was launched): it goes to the next batch"
                    L "LEG $($leg.name) NOT_LAUNCHED batch=$batchNo boundSec=$legBoundSec (the process listing before the launch used the whole allowance; nothing was launched, so nothing was killed)"
                    break
                }
                $legReturnTs = [Diagnostics.Stopwatch]::GetTimestamp()   # r6 (adversary-848f6559.json A1): the child's return; the idle anchor is placed from the leg job's own result below
                $text =[string]$lp.stdout + [string]$lp.stderr   # r7: read from the child, never back from the file, whose write the guard may refuse
                if (Test-RunDirWrite $out) { [IO.File]::WriteAllText($out, $text, [Text.UTF8Encoding]::new($false)) }
                $legCode = $lp.exit
                $legSec = [int]([DateTime]::UtcNow - $tLeg).TotalSeconds
                # a leg killed at the lease's end says nothing about how long a leg takes
                if (-not $lp.timedOut -and $legSec -gt $legBudget) { $legBudget = [Math]::Min(2700, $legSec) }
                $legLines = @($text -split "`r?`n")
                $o = $legLines | Where-Object { $_ -match '^DVE_OUTCOME=(\S+)' } | Select-Object -Last 1
                $outcome = $(if ($o -and $o -match '^DVE_OUTCOME=(\S+)') { $Matches[1] } else { 'NONE' })
                # R2-NARROW-1 r2 (adversary-7c5bfe86.json A5, adversary-baf2e69a.json A3): the receipt PATH and its sha256 are read from the child's STDOUT alone (as Invoke-VenueChain does), the same stream, so a line on
                # stderr can neither replace the hash the leg published nor name another receipt to pair with it
                $legStdoutLines = @(([string]$lp.stdout) -split "`r?`n")
                $pl = $legStdoutLines | Where-Object { $_ -match '^DVE_RECEIPT_PATH=(.+)$' } | Select-Object -Last 1
                $receipt = $(if ($pl -and $pl -match '^DVE_RECEIPT_PATH=(.+)$') { $Matches[1].Trim() } else { $null })
                # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A5): the sha256 of the receipt bytes the child wrote ('' when it printed none: the read is unknown)
                $rs = $legStdoutLines | Where-Object { $_ -cmatch '^DVE_RECEIPT_SHA256=[0-9A-Fa-f]{64}$' } | Select-Object -Last 1
                $receiptSha = $(if ($rs) { $rs.Substring('DVE_RECEIPT_SHA256='.Length) } else { '' })
                $dl = $legLines | Where-Object { $_ -match '^DVE_DETAIL=' } | Select-Object -Last 1
                $detail = $(if ($dl) { ($dl -replace '^DVE_DETAIL=', '').Trim() } else { '' })
                $legJobId = @(Get-VenueRemoteJobIds -Text $text | Where-Object { $_ -and $_ -cnotmatch '-health$' }) | Select-Object -Last 1
                if ($lp.timedOut) {
                    # Still running at the lease's end: killed with its tree. Never counted and never re-run (a leg that outlives a whole lease is not retried lease
                    # after lease). Its agent job is asked to cancel too, in case the agent's own bound has not stopped it yet. The batch ends: its lease is over.
                    $cx = $(if ($legJobId) { Request-VenueJobCancel -AgentShare $AgentShare -JobId $legJobId } else { [pscustomobject]@{ state = 'UNKNOWN'; error = 'the leg printed no job id' } })
                    # VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1: the kill is CONFIRMED only when Invoke-VenueBoundedProcess says so (killConfirmed: the boolean $true). An unconfirmed kill (a tree
                    # member seen alive, or no proof inside the cleanup budget) keeps status LEASE_EXPIRED (uncounted, never re-run, exit 7) but is its own class, LEASE_EXPIRED_KILL_UNCONFIRMED,
                    # and every line that reads the row (the row's killConfirmed, the batch's endDetail, the LEG line, the result's leaseExpiredKillUnconfirmed) says so; a confirmed kill reads as before.
                    $killOk = ($lp.killConfirmed -is [bool]) -and $lp.killConfirmed
                    $expiredClass = $(if ($killOk) { 'LEASE_EXPIRED' } else { 'LEASE_EXPIRED_KILL_UNCONFIRMED' })
                    $killWords = $(if ($killOk) { 'killed with its process tree' } else { 'killed with its process tree, kill UNCONFIRMED (a process of its tree may still be running)' })
                    $row = [ordered]@{ batch = $batchNo; attempt = $attempt; status = 'LEASE_EXPIRED'; outcome = 'INVALID'; class = $expiredClass; counted = $false; printedOutcome = $outcome; jobId = $legJobId; legSec = $legSec; legBoundSec = $legBoundSec; killConfirmed = $killOk; cancel = $cx.state; heatAtProbe = $th.firstHeat; heatAtProbeText = $th.firstHeatText }   # r6 (adversary r6 A2): a launched row keeps the reading the spread measures heavy keys from
                    $b.legs.Add([pscustomobject]$row); Add-Result $leg 'LEASE_EXPIRED' $row; $pending.RemoveAt(0)
                    Add-PlanIdentity $b.legs[$b.legs.Count - 1] $leg
                    $b.endReason = 'LEASE_EXPIRED'; $b.endDetail = "leg $($leg.name) was still running at the lease's end ($legSec s, bound $legBoundSec s): $killWords; job $legJobId cancel=$($cx.state)$(if ($cx.error) { " ($($cx.error))" })"
                    L "LEG $($leg.name) $expiredClass batch=$batchNo legSec=$legSec boundSec=$legBoundSec outcome=INVALID counted=False killConfirmed=$killOk jobId=$legJobId cancel=$($cx.state) ($killWords at the lease's end)"
                    if ($exitCode -eq 0) { $exitCode = 7 }
                    break
                }
                # Did it run on THIS batch's lease? Read by name, bounded.
                # r6 (adversary-848f6559.json A1): read BEFORE the exit code is judged, so a child that exits nonzero after its agent job ended (the real Invoke-VenueLeg.ps1:314 exits 2
                # when its receipt write is denied) still has the idle anchor moved to that job's end: its own work since is spent from the allowance. The anchor moves only on
                # the leg job's own result: with none (the child died before its job landed one, or the read failed) nothing shows the agent's idle clock restarted, so it stays.
                $jr = Get-VenueJobResult -AgentShare $AgentShare -JobId $legJobId
                # r10 (sol r9b 9a56fa7a-A1): from the leg's launch, never from the job's endedUtc/startedUtc (agent wall-clock stamps a step during the job moves)
                if ($jr.state -ceq 'FOUND' -and $null -ne $jr.result) { $idleAnchorTs = Get-AgentJobEndTs $legReturnTs $tLegTs }
                if ($legCode -ne 0) {
                    # Invoke-VenueLeg exits 0 whenever it wrote a receipt; non-zero means it died without one. Not evidence: LEG_FAILED, the run goes on.
                    # r6 (adversary r6 A2): the row keeps heatAtProbe. r7: this note sits on its own line, because the failing-action body pin
                    # (test_playback_receipt_run_binding.CONSUMER_FAILING_ACTION) reads the row's closing brace straight into $b.legs.Add.
                    $row = [ordered]@{ batch = $batchNo; attempt = $attempt; status = 'LEG_FAILED'; outcome = 'INVALID'; printedOutcome = $outcome; legExit = $legCode; jobId = $legJobId; counted = $false; legSec = $legSec; heatAtProbe = $th.firstHeat; heatAtProbeText = $th.firstHeatText }
                    $b.legs.Add([pscustomobject]$row); Add-Result $leg 'LEG_FAILED' $row; $pending.RemoveAt(0)
                    Add-PlanIdentity $b.legs[$b.legs.Count - 1] $leg
                    L "LEG $($leg.name) LEG_FAILED batch=$batchNo exit=$legCode outcome=INVALID printedOutcome=$outcome (the leg exited non-zero: no usable receipt)"
                    if ($exitCode -eq 0) { $exitCode = 7 }
                    continue
                }
                # r5b (hub 13:21Z B2 clause, dot 242171b3): no agent result for the leg's job (um-run said UNRESOLVED, um-run.ps1:480-501, or the read failed) means
                # the agent may still hold it. It is WITHDRAWN (its cancel file) before the batch goes on or closes, never left in place for a parked lease to launch.
                $withdraw = $null
                if ($jr.state -cne 'FOUND') {
                    $wx = $(if ($legJobId) { Request-VenueJobCancel -AgentShare $AgentShare -JobId $legJobId } else { [pscustomobject]@{ state = 'UNKNOWN'; error = 'the leg printed no job id' } })
                    $withdraw = $wx.state
                    L "LEG_WITHDRAWN leg=$($leg.name) batch=$batchNo jobId=$legJobId result=$($jr.state) printedOutcome=$outcome cancel=$($wx.state)$(if ($wx.error) { " error=$($wx.error)" })"
                }
                $ja = $(if ($jr.state -ceq 'FOUND') { $jr.result.admission } else { $null })
                # r5 (adversary r4 pass 3 A1 sibling): one leaseBatch object or none; an array-wrapped one names no lease, so the leg is not on this batch's lease (never counted)
                $jaLb = $(if ($jr.state -ceq 'FOUND') { (Get-AdmissionLeaseBatch $jr.result).value } else { $null })   # r5 pass 3: from the result ($ja above is unrolled)
                $jobLease = $(if ($null -ne $jaLb) { [string]$jaLb.leaseId } else { $null })
                # r12 (adversary r11 A2): the lease id is compared ORDINALLY (-ceq is case-sensitive but culture-aware: a soft hyphen made another lease the batch's own); blank is no lease
                # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 r9 (adversary-da922c67.json A4): and the leaseBatch is THIS batch's: its token too (one JSON string, ordinal), as the
                # agent writes both (Get-LeaseBatchAdmission); a block naming this lease id under another token is no admission on this batch's lease
                $jobLeaseOwn = ($null -ne $jobLease -and -not [string]::IsNullOrWhiteSpace([string]$b.leaseId) -and [string]::Equals($jobLease, [string]$b.leaseId, [StringComparison]::Ordinal) -and
                    $jaLb.token -is [string] -and [string]::Equals([string]$jaLb.token, [string]$token, [StringComparison]::Ordinal))
                # r9 (adversary-da922c67.json A4): ONE leaseStop object whose reason is one JSON string (member access on an array enumerated [{reason: demoted}] into "demoted")
                # (assigned directly, never through $(...), which unrolls a one-element array into its element; Test-JsonObject: a PSCustomObject or a dictionary)
                $lsv = $null
                if (Test-JsonObject $ja) { $lsv = $ja.leaseStop }
                $agentStop = $null
                # r11 (adversary-e1b95135.json A3): and the reason is one the agent writes, exactly (Get-LeaseBatchJobStop: lease-lost, lease-end, demoted; ordinal). "de<U+00AD>moted"
                # or " " was a non-empty string, so the stop counted as usable and the switch below (culture-aware) typed it LEASE_DEMOTED / LEASE_LOST over this lease's receipt
                # r15 (adversary-f3ceeda6.json A4): and the stop is one the agent writes, whole (Test-LegLeaseStopWritten: exit 124, guardSec 10, stoppedUtc, the reason's own
                # why): "demoted" with "0s between successful renews > 120s", guard 0 and exit 0 outranked this lease's genuine closed receipt and ended the batch LEASE_DEMOTED
                if ((Test-JsonObject $lsv) -and $lsv.reason -is [string] -and (@('lease-lost', 'lease-end', 'demoted') | Where-Object { [string]::Equals($_, [string]$lsv.reason, [StringComparison]::Ordinal) }) -and
                    (Test-LegLeaseStopWritten $jr.result $lsv ([string]$jr.text))) { $agentStop = [string]$lsv.reason }
                # r10 (adversary-eadb2531.json A1): a leaseStop that is THERE but is no usable stop (an array, a reason that is not one non-empty string) still says the agent stopped
                # the job at a lease bound, so the leg cannot be read as on this lease: it goes the off-lease way (this lease's own receipt, else LEASE_LOST), never counted.
                # The base enumerated a one-element array into its reason and kept the leg uncounted; r9 dropped the stop and, with slotContinuity absent, counted the leg
                # r11 (adversary-e4237b5d.json A3): a stop is THERE when the member is (Test-JsonObjectHasMember), whatever its value: "leaseStop": null read $null like no member,
                # yet the agent adds the member only to a job it stopped (Invoke-QueuedJob), so a present null is an unusable stop as an array is: never counted
                $stopUnusable = ((Test-JsonObjectHasMember $ja 'leaseStop') -and $null -eq $agentStop)
                $onLease = ($jobLeaseOwn -and [string]$ja.slotContinuity -cne 'lost' -and -not $stopUnusable)
                if ($onLease) { $e2 = Get-LeaseEndUtc $jr.result; if ($null -ne $e2 -and $e2 -lt $leaseEnd) { $leaseEnd = $e2; $b.leaseEndUtc = $leaseEnd.ToString('o') } }
                # CAPS e: the longest gap between the lease's successful renews up to this leg's end (the agent's own measure). Over -RenewGapMaxSec heavy-slot.py
                # demoted the lease, so this leg and every later one did not have it exclusively: never counted, and the batch ends.
                $gap = $(if ($null -ne $ja -and $null -ne $ja.leaseRenew -and $null -ne $ja.leaseRenew.okMaxGapSec) { [double]$ja.leaseRenew.okMaxGapSec } else { $null })
                if ($null -ne $gap -and ($null -eq $b.renewOkMaxGapSec -or $gap -gt $b.renewOkMaxGapSec)) { $b.renewOkMaxGapSec = $gap }
                # r3: the agent's own bound (lease-batch r3) stopped the job at its lease's end, on a demoted lease or a lost one: typed as such, never counted.
                # ($agentStop and $stopUnusable are read above, before $onLease)
                # r4 (adversary r4 A2 sibling): the idle record is kept, so the batch end below types it through Set-BatchLeaseIdleEnded (the clamp and the log line too)
                # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1: any agent end of the batch lease (Get-LeaseAgentEndClass): idle, other-job (FOREIGN_JOB_IN_LEASE) or another (LEASE_AGENT_ENDED)
                # r5 (adversary-dcf55b69.json A1): a leaseStop is the stop of the lease the leg's JOB held. It says how THIS batch's lease ended only when that is this batch's
                # lease (ordinal, as $onLease): a stop of a fresh lease the leg took after the agent ended this one (another job's end, then the leg's own lease demoted) says
                # nothing of it, so this lease's own receipt is read and, when it is evidence, types the end (FOREIGN_JOB_IN_LEASE, LEASE_AGENT_ENDED, LEASE_IDLE_ENDED)
                $stopOnBatchLease = ($agentStop -and $jobLeaseOwn)
                $legIe = $(if (-not $stopOnBatchLease -and -not $onLease) { Get-LeaseAgentEnd $token ([string]$b.leaseId) } else { $null })
                # r6 (adversary-18da6038.json A1): the stop types THIS lease only when it is a stop of this lease ($stopOnBatchLease). A stop of another lease with no usable receipt of
                # this one (absent, unreadable, no evidence) is no news of how this lease ended: the leg ran off it, the base off-lease class (LEASE_LOST, the branch below). The
                # RETRY and RAN consumers below read only $leaseClass, so both take it from here.
                $leaseClass = $(if ($null -ne $legIe) { Get-LeaseAgentEndClass $legIe }
                    elseif ($stopOnBatchLease) { switch ($agentStop) { 'lease-end' { 'LEASE_EXPIRED' } 'demoted' { 'LEASE_DEMOTED' } default { 'LEASE_LOST' } } }
                    elseif (-not $onLease) { $(if ($null -ne $legIe) { Get-LeaseAgentEndClass $legIe } else { 'LEASE_LOST' }) } elseif ($null -eq $gap) { 'LEASE_RENEW_UNKNOWN' } elseif ($gap -gt $RenewGapMaxSec) { 'LEASE_DEMOTED' } else { $null })
                $leaseWhy = "jobId=$legJobId result=$($jr.state)$(if ($withdraw) { " withdraw=$withdraw" }) jobLease=$jobLease slotContinuity=$(if ($ja) { $ja.slotContinuity }) renewOkMaxGapSec=$(if ($null -ne $gap) { $gap } else { 'UNKNOWN' })$(if ($agentStop) { " leaseStop=$agentStop" })$(if ($jr.error) { " error=$($jr.error)" })" -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?'   # r4 (sol r3b A4): the leg result's raw leaseId, slotContinuity and error stay on one line in every event that prints it (the end detail, LEG RAN, RETRY_IN_LEASE)
                # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1 (adversary-3e8ec199.json A5, adversary-3bfddea5.json A2, adversary-48823ce9.json A2): the detail states what is KNOWN of the
                # leg's job, never more: its agent result's state and label and um-run's outcome, and that the agent's end was found at the leg's off-lease check. It names no order
                # of the end and the leg's admission (an unreadable result, UNKNOWN, proves neither). The leg goes the base off-lease way (RAN uncounted, as LEASE_LOST does).
                $aeLegTail = "found at leg $($leg.name)'s off-lease check (result=$($jr.state)$(if ($ja) { " label=$($ja.label)" }) dveOutcome=$outcome$(if ($withdraw) { " withdraw=$withdraw" })): the leg is uncounted" -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?'   # r3 (adversary-96f443ea.json A4): one line, as Set-BatchLeaseAgentEnded's fields
                # r3 (fable r2): a leg whose job took a fresh lease under this token carries that request's exit-75 refusals; the batch receipt counts them too.
                $legRef = $(if ($null -ne $ja) { @(@($ja.leaseRefusals) | Where-Object { $null -ne $_ -and [string]$_.rc -eq '75' }).Count } else { 0 })
                if ($legRef -gt 0) { $b.legExit75Refusals += $legRef; $b.exit75Refusals += $legRef; $b.exit75Class = 'WAIT_RETRY' }
                if ($outcome -ceq 'VENUE_NOT_QUIESCENT') {
                    # The leg's own <= 20 % re-check at its start failed: it never played. Retry INSIDE the same lease (on a lost or demoted lease, in the next batch).
                    $b.retries++; $b.legRetries++
                    $b.legs.Add([pscustomobject][ordered]@{ batch = $batchNo; attempt = $attempt; status = 'RETRY'; outcome = $outcome; thermalWaitSec = $th.doneWaitSec; receipt = $receipt; jobId = $legJobId; jobLease = $jobLease; onLease = $onLease; renewOkMaxGapSec = $gap; counted = $false; legSec = $legSec; exit75Refusals = $legRef; withdraw = $withdraw; heatAtProbe = $th.firstHeat; heatAtProbeText = $th.firstHeatText })   # r6 (adversary r6 A2)
                    Add-PlanIdentity $b.legs[$b.legs.Count - 1] $leg
                    LogBest "RETRY_IN_LEASE leg=$($leg.name) batch=$batchNo reason=LEG_NOT_QUIESCENT receipt=$receipt onLease=$onLease $leaseWhy"
                    if ($leaseClass -ceq 'LEASE_IDLE_ENDED') { $b.endDetail = $leaseWhy; Set-BatchLeaseIdleEnded $b $legIe $leg.name "before leg $($leg.name)'s job was admitted: it ran off the lease, uncounted" 'a leg ran off the lease: uncounted' -AppendDetail; break }
                    if ($leaseClass -cin 'FOREIGN_JOB_IN_LEASE', 'LEASE_AGENT_ENDED') { $b.endDetail = $leaseWhy; Set-BatchLeaseAgentEnded $b $legIe $leg.name $aeLegTail 'the leg goes to the next batch: uncounted' -AppendDetail; break }
                    if ($leaseClass) { $b.endReason = $leaseClass; $b.endDetail = $leaseWhy; break }
                    continue
                }
                # BACHELOR-QUIET-PRELOAD-UNKNOWN-1 r2 (adversary A1/A2/A4 on 682bf7e7): the pre-load sample is read ONCE; the class and the count gate below both use it
                # r2 fix 1 (adversary A1/A2 on 0e2657ae): bound to the receipt bytes the child published (the same sha the host-load read below binds) and its summary hash
                # r2 fix 2 (adversary A2 on 5bd81413): its receipt and um-run.json reads are bounded like the host-load read's (20 s or what is left before -DeadlineUtc)
                $preLoadSample = Get-VenueLegPreLoadSample -ReceiptPath $receipt -ExpectReceiptSha256 $receiptSha -ReadTimeoutSec 20.0 -CallDeadlineUtc $deadline; $preLoad = $preLoadSample.mean
                # Only a QUIET probe reaches here, so the class is the lease, then the leg's sticky foreign floor (r5, V-01: a FOREIGN_FLOOR in ANY probe of this
                # leg, an earlier attempt or batch included, leaves it contended: COOLDOWN_UNMET, never counted), then the pre-load.
                $legFF = $legForeign.ContainsKey($leg.name)
                # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: the smoke's own host-load verdict (result.json hostLoad). A leg whose host load was provisional or not collected
                # (2026-11-21 a134532e: CimException, state unknown) is recorded as RAN but is never a counted class: HOSTLOAD_PROVISIONAL, with its typed line.
                # r6 (sol r5 B2): the export exemption comes only from the leg's PLANNED type (its spec's legType, bound to the bytes the preflight judged when it
                # recorded them), never from the receipt's shape
                $plannedTypeKey = Get-SpecDigestKey ([string]$leg.spec)   # the one key the budget preflight wrote under (master's ordinal digest key; one file under two spellings is one key)
                $plannedType = $(if ($script:SpecPlannedLegType.ContainsKey($plannedTypeKey)) { [string]$script:SpecPlannedLegType[$plannedTypeKey] } else { 'unknown' })
                # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A5): read only from the receipt bytes the child wrote (a receipt and result.json swapped in together read unknown)
                # (adversary-7efea617.json A4: each file read is bounded by 20 s or what is left before -DeadlineUtc, whichever is less; under 1 s left it is not started and the standing is unknown, uncounted)
                $hl = Get-VenueLegHostLoad -ReceiptPath $receipt -PlannedLegType $plannedType -ExpectReceiptSha256 $receiptSha -ReadTimeoutSec 20.0 -CallDeadlineUtc $deadline
                # R2-RESIDUE-1 r2 (adversary-f1221390.json A2): a standing this caller sees after its own -DeadlineUtc is never acted on, whatever the reader returned (the caller can be suspended after the reader's last check)
                # R2-NARROW-1 r7 (sol r7 A3): the guard is VenueChain.psm1's one Limit-VenueHostLoadToDeadline (the baseline applies the same one)
                $hl = Limit-VenueHostLoadToDeadline -Standing $hl -DeadlineUtc $deadline
                $hlRefusal = Get-VenueReferenceHostLoadRefusal -LegId $(if ($receipt) { [IO.Path]::GetFileNameWithoutExtension($receipt) } else { "leg:$($leg.name)" }) -Standing $hl
                $class = $(if ($leaseClass) { $leaseClass } elseif ($legFF) { 'COOLDOWN_UNMET' } elseif ($th.startGate -and $th.startGate.uncounted) { 'THERMAL_WARM_UNMET' } elseif ($null -eq $preLoad) { $(if ($hlRefusal -and $preLoadSample.unverifiedQuiet) { 'HOSTLOAD_PROVISIONAL' } else { 'QUIET_PRELOAD_UNKNOWN' }) } elseif ($preLoad -le 30.0) { $(if ($hlRefusal) { 'HOSTLOAD_PROVISIONAL' } else { 'QUIET_PRELOAD_OK' }) } else { 'QUIET_PRELOAD_HIGH' })
                # BACHELOR-QUIET-PRELOAD-UNKNOWN-1 (adversary A1 on c42da8ac / 047211cd; r2: the one sample, no second read): a pre-load read from a PRESENTMON_UNAVAILABLE terminal counts only with a PASS/FAIL receipt
                if ($class -ceq 'QUIET_PRELOAD_OK' -and -not (Test-VenueLegTerminalSampleCountable -Sample $preLoadSample -Outcome $outcome)) { $class = 'QUIET_PRELOAD_NO_VERDICT' }
                $counted = ($class -ceq 'QUIET_PRELOAD_OK')
                $row = [ordered]@{ batch = $batchNo; attempt = $attempt; status = 'RAN'; outcome = $outcome; class = $class; counted = $counted; quietVerdict = $q.verdict; quietMean = $q.mean; preLoadMean = $preLoad
                    hostLoadState = [string]$hl.state; hostLoadProvisional = [bool]$hl.provisional
                    receipt = $receipt; jobId = $legJobId; jobLease = $jobLease; onLease = $onLease; renewOkMaxGapSec = $gap; legSec = $legSec; legExit = $legCode; exit75Refusals = $legRef; foreignFloor = $legFF }
                if ($legFF) { $row['foreignFloorLine'] = $legForeign[$leg.name] }
                if ($detail) { $row['outcomeDetail'] = $detail }
                # item 10: the thermal gate's receipt per leg: how long it waited for heat, the first and the launch reading, and the agent's own at grant
                $row['thermalWaitSec'] = $th.doneWaitSec; $row['thermalWaitOvershootSec'] = $th.doneOvershootSec; $row['thermalSkips'] = $th.skips; $row['heatAtProbe'] = $th.firstHeat; $row['heatAtProbeText'] = $th.firstHeatText; $row['heatAtLaunch'] = $q.heat
                # BACHELOR-THERMAL-GATE-AGENT-THRESHOLD-PARITY-1: where the gate's thresholds came from at the launch probe: 'agent' (the running agent's published rule), 'default' (nothing
                # published: an agent that predates it) or 'invalid' (published but unusable: heat is unknown, heatReasonAtLaunch is THERMAL_THRESHOLDS_INVALID)
                $row['thresholds_source'] = $(if ($q.PSObject.Properties['thresholdsSource'] -and $q.thresholdsSource) { [string]$q.thresholdsSource } else { 'default' })
                if ($q.PSObject.Properties['heatReason'] -and $q.heatReason) { $row['heatReasonAtLaunch'] = [string]$q.heatReason }
                # item 11 (BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r1): the start-heat gate's typed decision and the reading it judged. On every RAN leg (r2: an unreadable reading too, tagged CAP_HIT_UNKNOWN), unless -ThermalWaitCapSec is 0.
                if ($null -ne $th.startGate) {
                    $row['startHeatGate'] = $th.startGate.decision; $row['startHeatVerdict'] = $th.startGate.verdict; $row['startHeatMeanC'] = $th.startGate.meanC; $row['startHeatThrottled'] = $th.startGate.throttled
                    $row['startHeatMaxMeanC'] = $StartMaxMeanC; $row['startHeatMaxThrottledRows'] = $StartMaxThrottledRows; $row['startHeatWaitSec'] = $th.startGate.waitSec
                }
                $row['heatAtGrant'] = $(if ($null -ne $ja -and $ja.PSObject.Properties['heat'] -and $ja.heat) { [string]$ja.heat } else { 'unknown' })
                if ($agentStop) { $row['leaseStop'] = $agentStop }
                if ($withdraw) { $row['withdraw'] = $withdraw }
                $b.legs.Add([pscustomobject]$row); Add-Result $leg 'RAN' $row; $pending.RemoveAt(0)
                Add-PlanIdentity $b.legs[$b.legs.Count - 1] $leg
                $b.legsRan++; if ($counted) { $b.legsCounted++ }
                LogBest "LEG $($leg.name) RAN batch=$batchNo exit=$legCode outcome=$outcome class=$class counted=$counted quietMean=$(Format-Mean $q.mean) preLoadMean=$(Format-Mean $preLoad) hostLoadState=$($hl.state) hostLoadProvisional=$([bool]$hl.provisional) legSec=$legSec receipt=$receipt $leaseWhy$(if ($legFF) { ' foreignFloor=1' })"
                if ($hlRefusal -and $receipt) { LogBest $hlRefusal }   # r1 (adversary-b0c05520.json A5): whatever the class (a high or unknown pre-load too)
                if ($leaseClass -ceq 'LEASE_IDLE_ENDED') { $b.endDetail = $leaseWhy; Set-BatchLeaseIdleEnded $b $legIe $leg.name "before leg $($leg.name)'s job was admitted: it ran off the lease, uncounted" 'a leg ran off the lease: uncounted' -AppendDetail; break }
                if ($leaseClass -cin 'FOREIGN_JOB_IN_LEASE', 'LEASE_AGENT_ENDED') { $b.endDetail = $leaseWhy; Set-BatchLeaseAgentEnded $b $legIe $leg.name $aeLegTail 'found at the off-lease check: uncounted' -AppendDetail; break }
                if ($leaseClass) { $b.endReason = $leaseClass; $b.endDetail = $leaseWhy; break }
                if ($pending.Count -gt 0 -and $CooldownSec -gt 0) {
                    # r5 pass 2 (adversary r5 A2 sibling): the cooldown sleeps inside the lease with no agent job, so it never runs past what is left of the agent's idle allowance (the
                    # leg child's own time after its job ended is already spent from it, Get-AgentJobEndTs). A cut is logged; the next probe still measures quiet and heat first.
                    $cdSec = [int][Math]::Min([long]$CooldownSec, [Math]::Max(0L, [long](Get-IdleAllowanceSec)))
                    L "COOLDOWN ${CooldownSec} s (inside the lease)$(if ($cdSec -lt $CooldownSec) { " cut to ${cdSec} s by the agent's idle allowance" })"
                    $cdSec = [int][Math]::Min([long]$cdSec, [Math]::Max(0L, [long](Get-IdleAllowanceSec)))   # read again after the log write, which may have stalled
                    if ($cdSec -gt 0) { Start-Sleep -Seconds $cdSec }
                }
            }
            if ($null -eq $b.endReason -and $pending.Count -eq 0) { $b.endReason = 'ALL_LEGS_DONE' }
            # r3 adversary pass 2 A2: a room-short end can come before the next probe's receipt read (a busy sleep that woke past the idle release). If the agent released this
            # lease as idle, that is the end (LEASE_IDLE_ENDED, and it counts toward -IdleEndedZeroLegMax), never a room-short one that hides it.
            if ($b.endReason -ceq 'LEASE_REMAINING_SHORT') {
                # BACHELOR-BATCH-LEASE-FOREIGN-JOB-ADMIT-1: any agent end, not idle only (an other-job end is FOREIGN_JOB_IN_LEASE, another LEASE_AGENT_ENDED: neither counts as churn)
                $ieS = Get-LeaseAgentEnd $token ([string]$b.leaseId)
                # r4 (Grok G9): typed through the one helper, so this end clamps leaseEndUtc and logs LEASE_IDLE_ENDED exactly as the in-loop end does
                if ($null -ne $ieS -and (Get-LeaseAgentEndClass $ieS) -ceq 'LEASE_IDLE_ENDED') { Set-BatchLeaseIdleEnded $b $ieS $(if ($pending.Count -gt 0) { $pending[0].name } else { '' }) 'before the batch ended room-short: the end is the idle release' 'found at the batch end: the room-short end came after the idle release' -AppendDetail }
                # r2 (adversary-48823ce9.json A4): a FRESH lease with no room for even one leg (the stop just below) stays that stop whoever ended it: a non-idle agent end does not
                # replace it, or the run would open and charge lease after lease that cannot hold the leg
                elseif ($null -ne $ieS -and -not ($b.legsAttempted -eq 0 -and $b.probeRetries -eq 0 -and $b.thermalWaits -eq 0 -and $b.thermalSkips -eq 0 -and -not $launchShort)) { Set-BatchLeaseAgentEnded $b $ieS $(if ($pending.Count -gt 0) { $pending[0].name } else { '' }) 'found at the room-short batch end: the end is the agent''s (the order of the two is not known)' 'found at the room-short batch end' -AppendDetail }
            }
            # A FRESH lease with no room for even one leg can never run it: stop rather than open lease after lease.
            # adversary r1 A1: a batch that ran out of room WAITING FOR HEAT (or skipping hot legs) had room for a leg: not a leg budget no lease can hold
            # r8 pass 3 (#704): nor is room the guards ate at the launch
            if ($b.endReason -ceq 'LEASE_REMAINING_SHORT' -and $b.legsAttempted -eq 0 -and $b.probeRetries -eq 0 -and $b.thermalWaits -eq 0 -and $b.thermalSkips -eq 0 -and -not $launchShort) {
                $b.endReason = 'LEG_BUDGET_EXCEEDS_LEASE'; Set-Stop 'LEG_BUDGET_EXCEEDS_LEASE' 2
            }
            # r3 (Grok G1 on #817): a venue that stays busy past the agent's idle bound ends batch after batch LEASE_IDLE_ENDED with no leg, each one a fresh lease (a ledger and
            # budget charge). -IdleEndedZeroLegMax such batches IN A ROW stop the run typed; a batch that launched a leg, or ended any other way, starts the count again.
            if ($b.endReason -ceq 'LEASE_IDLE_ENDED' -and $b.legsAttempted -eq 0) { $idleZeroLegRun++ } else { $idleZeroLegRun = 0 }
            if ($idleZeroLegRun -ge $IdleEndedZeroLegMax) {
                $b.endDetail = "$($b.endDetail); $idleZeroLegRun consecutive batches ended LEASE_IDLE_ENDED with no leg launched (-IdleEndedZeroLegMax $IdleEndedZeroLegMax): the run stops LEASE_IDLE_CHURN"
                Set-Stop 'LEASE_IDLE_CHURN' 14; LogBest "LEASE_IDLE_CHURN batch=$batchNo zeroLegIdleEnds=$idleZeroLegRun max=$IdleEndedZeroLegMax (no further lease is opened)"
            }
        }
    } catch {
        # r7 pass 2: the refusal before the open is its own typed stop, never BATCH_ERROR. r8: whichever check refused it (Get-OpenDispatchRefusal), nothing was sent
        if ($script:openRefusal) {
            $rf = $script:openRefusal; $script:openRefusal = $null
            $b.endReason = $rf.reason; $b.endDetail = "$($rf.detail) (the open was not submitted: nothing ran, nothing counted)"; Set-Stop $rf.reason $rf.code
        } else {
        # r5 (key3 F1): an unexpected throw anywhere in the batch is a typed stop, not an unhandled exit 1 that skips the summary. The finally below runs first; 12 replaces every code.
        $b.endReason = 'BATCH_ERROR'; $b.endDetail = ($_.Exception.Message -replace '\s+', ' ')
        $script:stopReason = 'BATCH_ERROR'; $script:exitCode = 12
        # adversary r5 A1: a leg whose child had started but whose result was not recorded yet RAN (or may have): LEG_FAILED / reason BATCH_ERROR, outcome unknown,
        # uncounted, never NOT_RUN. Only the legs never started stay pending for the NOT_RUN loop below.
        try {
            if ($null -ne $inFlightLeg -and $pending.Contains($inFlightLeg)) {
                $row = [ordered]@{ batch = $batchNo; attempt = $attempt; status = 'LEG_FAILED'; outcome = 'INVALID'; reason = 'BATCH_ERROR'; detail = $b.endDetail; counted = $false }
                $ith = $legThermal[$inFlightLeg.name]; if ($null -ne $ith) { $row['heatAtProbe'] = $ith.firstHeat; $row['heatAtProbeText'] = $ith.firstHeatText }   # r6 (adversary r6 A2)
                $b.legs.Add([pscustomobject]$row); Add-Result $inFlightLeg 'LEG_FAILED' $row; $null = $pending.Remove($inFlightLeg)
                Add-PlanIdentity $b.legs[$b.legs.Count - 1] $inFlightLeg
            }
        } catch { }
        LogBest "BATCH_ERROR batch=$batchNo $($b.endDetail)"   # a batch.log another process holds must not turn the typed stop back into an unhandled throw
        }
    } finally {
        # (4) END: release the lease now (a light close job), read the agent's receipt for it, release the claim, write the batch receipt.
        # r3 (sol r2 B1): an open with no result in hand (um-run gave up on it, the deadline came while its result was awaited, or this batch threw) may still
        # be in the agent's admission gate, re-asking for a lease. It is CANCELLED and reconciled BY NAME first, so it can never take a lease once this runner
        # lets go: the agent reads the cancel file at the top of every gate loop, before any request. A RETRACTED open never reached the agent.
        # r5b: an open never submitted (NOT_SUBMITTED) has nothing to cancel and no lease to close. r3: "never submitted" is not "$op is null", so a throw before the
        # call (op still null) is also never sent, while a throw or timeout once um-run was called (op null or not) stays a maybe-sent open. r16 (sol r15 B1): submitted means
        # um-run.ps1 was called for the open ($script:umRunCalled), so a job file that could not be created or written here (JOB_WRITE_FAILED) is never sent either.
        $openSent = [bool]($b.openJobId -and $script:umRunCalled.ContainsKey([string]$b.openJobId))
        if ($openSent -and ($null -eq $op -or ($op.outcome -cne 'RECEIPT' -and $op.outcome -cne 'RECEIPT_BY_NAME' -and $op.outcome -cne 'RETRACTED'))) {
            $cx = Request-VenueJobCancel -AgentShare $AgentShare -JobId $b.openJobId
            LogBest "BATCH_OPEN_CANCEL batch=$batchNo job=$($b.openJobId) requested=$($cx.state)$(if ($cx.error) { " error=$($cx.error)" }) (read by name for up to ${CancelReconcileSec}s before the lease is closed and the claim released)"
            # r9 (Grok G14 prevention, mixed-clock lint): the reconcile window is timed on the MONOTONIC clock (a step back of the wall clock stretched it, the claim held meanwhile)
            $tcTs = [Diagnostics.Stopwatch]::GetTimestamp(); $cPoll = [Math]::Min($ClaimPollSec, 5); $cr = $null
            while ($true) {
                $cr = Get-VenueJobResult -AgentShare $AgentShare -JobId $b.openJobId
                if ($cr.state -ceq 'FOUND' -or (([Diagnostics.Stopwatch]::GetTimestamp() - $tcTs) / [double][Diagnostics.Stopwatch]::Frequency) + $cPoll -ge $CancelReconcileSec) { break }
                Start-Sleep -Seconds $cPoll
            }
            $ca = $(if ($cr.state -ceq 'FOUND') { $cr.result.admission } else { $null })
            # CANCELLED: it left the gate with no lease. RAN_BEFORE_CANCEL: its lease turned active first, so it is this batch's lease and the close below releases it.
            # ENDED: it ended some other way, with no lease. UNRECONCILED: no answer in time (exit 11): its cancel file stays, and the ledger counts a full lease.
            # r5 (adversary r4 pass 3 A1 sibling): RAN_LEASE_UNNAMED: its admission or leaseBatch is there but is not ONE object (member access would enumerate it), so it may have
            # taken a lease this run cannot name: charged from the open's submit to the close with no lease id, never read as CANCELLED or ENDED from inside an array.
            $cLb = $(if ($cr.state -ceq 'FOUND') { Get-AdmissionLeaseBatch $cr.result } else { Get-AdmissionLeaseBatch $null })   # r5 pass 3: from the result ($ca above is unrolled)
            # r10 (adversary-49bf0ddc.json A1): a leaseBatch that is THERE is read before the label, so a cancelled-in-gate result carrying one (the agent's post-admission cancel
            # relabels an admitted job, whose lease it held) is charged as the lease it names, or unnamed: CANCELLED is only a cancel that carries no leaseBatch at all
            $cState = $(if ($cr.state -cne 'FOUND') { 'UNRECONCILED' } elseif ($cLb.state -ceq 'MALFORMED') { 'RAN_LEASE_UNNAMED' }
                elseif ($cLb.state -ceq 'OBJECT' -and $cLb.value.leaseId) { 'RAN_BEFORE_CANCEL' } elseif ($cLb.state -ceq 'OBJECT') { 'RAN_LEASE_UNNAMED' }   # r5 pass 2 (adversary r5 A1): a leaseBatch with no usable lease id
                elseif ($null -ne $ca -and [string]$ca.label -ceq 'cancelled-in-gate') { 'CANCELLED' } else { 'ENDED' })
            if ($cState -ceq 'RAN_BEFORE_CANCEL' -and -not $b.leaseId) { $b.leaseId = [string]$cLb.value.leaseId; $leaseStartUtc = $openSubmitUtc }
            if ($cState -ceq 'RAN_LEASE_UNNAMED') { $openLeaseUnnamed = $true }
            $b.openCancel = [ordered]@{ requested = $cx.state; state = $cState; resultState = $cr.state; resultLabel = $(if ($null -ne $ca) { [string]$ca.label } else { $null }); waitedSec = [int](([Diagnostics.Stopwatch]::GetTimestamp() - $tcTs) / [double][Diagnostics.Stopwatch]::Frequency); error =$(if ($cx.error) { $cx.error } else { $cr.error }) }
            LogBest "BATCH_OPEN_RECONCILED batch=$batchNo state=$cState result=$($cr.state) label=$($b.openCancel.resultLabel) requested=$($cx.state) waitedSec=$($b.openCancel.waitedSec)"
            if ($cState -ceq 'UNRECONCILED') { $stopReason = 'OPEN_CANCEL_UNRECONCILED'; $exitCode = 11 }
        }
        # r5: this run lets go of the open here. Reconciled: its sidecar goes. Unreconciled (or the batch threw first): it is rewritten lapsed and left, so an agent
        # still holding the open ends it at its next check. Idempotent when the open's result was in hand already.
        if ($null -ne $openLive) {
            $b.openLiveness = Stop-VenueJobLiveness $openLive -Remove:($null -ne $cr -and $cr.state -ceq 'FOUND')
            LogBest "BATCH_OPEN_LIVENESS_END batch=$batchNo job=$($b.openJobId) end=$($b.openLiveness.end) writes=$($b.openLiveness.writes) writeFailures=$($b.openLiveness.writeFailures) lastAliveUntilUtc=$($b.openLiveness.lastAliveUntilUtc)"
        }
        if ($openSent) {
            $b.closeJobId = "lease-batch-close-$stamp-lb$token"
            $cl = Submit-AgentJob $b.closeJobId "Write-Output 'LEASE_BATCH_CLOSE token=$token'" 60 300
            $b.closeOutcome = $cl.outcome
            # r5 (adversary-1af4fe24.json A4): a batch whose end was typed from an agent record attaches THAT record, never a second read of the receipt: a file that changed
            # in between (gone: ABSENT; another usable line first: demoted) attached evidence that contradicted the typed end
            if ($null -ne $script:agentEndTyped) { $b.agent = $script:agentEndTyped }
            elseif ($b.leaseId) {
                # r4 (adversary-dbbb696e.json A2): the attached record is the first line Test-LeaseAgentEndUsable accepts (the one the batch's end was typed from), else the
                # first line, as on base
                $ar = Read-VenueLeaseBatchReceipt -AgentShare $AgentShare -Token $token -LeaseId $b.leaseId -All
                $agentUse = $null
                if ($ar.state -ceq 'FOUND') { foreach ($c in @($ar.records)) { $agentUse = Test-LeaseAgentEndUsable $c.record ([string]$c.line) $token; if ($null -ne $agentUse) { break } } }
                $b.agent = $(if ($null -ne $agentUse) { $agentUse } elseif ($ar.state -ceq 'FOUND') { $ar.record } else { [pscustomobject]@{ state = $ar.state; error = $ar.error } })
            }
            # CAPS b and c: the lease this batch held, into the venue's ledger, conservatively wide: from its start to the close's return (a leg that took a
            # fresh lease under this token is inside that span too). An open whose cancel was never reconciled may yet take one: counted as a full lease from now.
            $row = $null
            if ($b.leaseId) { $row = [ordered]@{ venue = $Venue; token = $token; leaseId = $b.leaseId; startUtc = $leaseStartUtc.ToString('o'); endUtc = [DateTime]::UtcNow.ToString('o'); runDir = $RunDir; basis = 'open-to-close' } }
            elseif ($null -ne $b.openCancel -and $b.openCancel.state -ceq 'UNRECONCILED') { $n0 = [DateTime]::UtcNow; $row = [ordered]@{ venue = $Venue; token = $token; leaseId = $null; startUtc = $n0.ToString('o'); endUtc = $n0.AddSeconds($LeaseCapSec).ToString('o'); runDir = $RunDir; basis = 'open-unreconciled' } }
            # r5 (adversary r4 pass 3 A1): an open whose leaseBatch was not one object may hold a lease this run cannot name: charged open to close, with no lease id
            elseif ($openLeaseUnnamed) { $row = [ordered]@{ venue = $Venue; token = $token; leaseId = $null; startUtc = $openSubmitUtc.ToString('o'); endUtc = [DateTime]::UtcNow.ToString('o'); runDir = $RunDir; basis = 'open-lease-unnamed' } }
            if ($null -ne $row) {
                $b.ledger = $row
                # r7: the ledger (the claim dir's output) is asked about right before the append, like every -RunDir writer
                if ($script:RunOutputAliased -or -not (Test-RunDirWrite (Get-VenueLeaseLedgerPath -Venue $Venue -ClaimDir $ClaimDir))) { LogBest "LEDGER_NOT_WRITTEN batch=$batchNo (an accepted input is a runner output) row=$($row | ConvertTo-Json -Compress)" }
                else { try { Add-VenueLeaseLedger -Venue $Venue -ClaimDir $ClaimDir -Row ([pscustomobject]$row) } catch { LogBest "LEDGER_WRITE_FAILED batch=$batchNo $($_.Exception.Message)" } }
                $leases.Add([pscustomobject]@{ startUtc = $row.startUtc; endUtc = $row.endUtc; leaseId = $row.leaseId })
            }
        }
        $ckInTime = $(if ($script:keeperStoppedEarly) { $script:keeperStoppedInTime } else { Stop-VenueKeeper -Keeper $claimKeeper })   # r14: stopped at the alias already
        $script:keeperLive = $false
        $cks = $claimKeeper.state
        $b.claimRenew = [ordered]@{ renewSec = $ClaimRenewSec; ttlSec = $ClaimTtlSec; renews = $cks.renews; errors = $cks.errors; lastError = $cks.lastError; lost = $cks.lost; lastExpiresUtc = $cks.expiresUtc; stoppedInTime = $ckInTime }
        LogBest "CLAIM_RENEW batch=$batchNo renews=$($cks.renews) errors=$($cks.errors) lost=$(if ($cks.lost) { $cks.lost } else { 'no' }) lastExpiresUtc=$($cks.expiresUtc)"
        # r6 (Dot r5 B5): the release no longer follows a log call that can throw, and a release that throws is a result, not a skipped receipt.
        $relResult = try { Release-VenueClaim -Venue $Venue -Nonce $claim.nonce -ClaimDir $ClaimDir } catch { "ERROR: $($_.Exception.Message -replace '\s+', ' ')" }
        LogBest "CLAIM_RELEASED batch=$batchNo result=$relResult"
        # r7 (sol r6b): BATCH_END is logged BEFORE the receipt snapshots logWriteFailures, so a failure logging it is counted in the receipt written for that batch.
        LogBest "BATCH_END batch=$batchNo token=$token lease=$(([string]$b.leaseId) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?') reason=$($b.endReason) attempted=$($b.legsAttempted) ran=$($b.legsRan) counted=$($b.legsCounted) retries=$($b.retries) probeRetries=$($b.probeRetries) legRetries=$($b.legRetries) refusals=$(@($b.refusals).Count) exit75=$($b.exit75Refusals)/$($b.exit75Class) renewOkMaxGapSec=$($b.renewOkMaxGapSec) preOpenWait=$($b.preOpenWait.reason):$($b.preOpenWait.waitSec)s close=$($b.closeOutcome) agentEnd=$(if ($b.agent) { ([string]$b.agent.endReason) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?' })$(if ($b.endDetail) { " detail=$(([string]$b.endDetail) -replace '[\p{Cc}\p{Zl}\p{Zp}]', '?')" })"   # r4 (sol r3b A4 and its hardening, pass 7 A5): one physical line
        $b.logWriteFailures = $script:logWriteFailures
        if ($script:outputRedirect) { $b.outputRedirect = $script:outputRedirect }   # r16 (sol r15 B2): MADE, or FAILED with its error (the close job then had no folder)
        Write-BatchReceipt $b
    }
}
Write-RunSummary
Complete-VenueProcess -ExitCode $exitCode   # a share read abandoned at its timeout would otherwise keep this process alive until it ends
exit $exitCode
