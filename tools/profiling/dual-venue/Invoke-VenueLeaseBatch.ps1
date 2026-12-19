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
#      and an in-lease probe's wait is cut below the agent's idle bound, AGENT_IDLE_BOUND_UNKNOWN exit 10 when the agent script gives none), the deadline passed (DEADLINE), or a probe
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
#         BUILD_MANIFEST_MISMATCH | BUILD_ARTIFACT_MISSING | BUILD_ARTIFACT_MISMATCH | SHARE_UNREACHABLE | LEG_SPEC_INVALID> item=<n> (or LEG_PLAN_UNREADABLE | LEG_PLAN_INVALID), exit 2: nothing is submitted, so no lease ever fails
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
$here = $PSScriptRoot
Import-Module (Join-Path $here 'VenueChain.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $here 'VenueThermalGate.psm1') -Force
Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force -DisableNameChecking   # LEASE-BATCH-RECEIPT-ROOT-1: Test-DvUnderClaudeState, the leg's own receipt-root rule
# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the leg-spec preflight shared with Invoke-VenueChain.ps1 (the bounded spec read and the leg's own refusals: Read-SpecBytesWithin, Get-BytesSha256,
# Get-LegSpecRefusal and Get-ScalarLegShapeRefusal below call it; the claim-guard worker imports it too)
Import-Module (Join-Path $here 'VenueLegSpecPreflight.psm1') -Force -DisableNameChecking
# VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r10 (adversary pass 17 A5): the native spec reader THAT module compiled from its own source (never a type that merely holds the name,
# which an older checkout loaded earlier in this process may own); Read-SpecBytesWithin reads through it, and Invoke-InputGuard hands it to the claim-guard worker
$script:VenueLegSpecNativeType = VenueLegSpecPreflight\Get-VenueLegSpecNativeType
# VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1 r1 fix 1 (adversary A2): the bounded child's job type compiles on a background runspace from here, long before the first leg (non-blocking).
# r2: after the DualVenueRunner import, so the warm-up holds that module (its Start-DvGitInJob starts each leg suspended in its job) instead of importing a second copy.
[void](& (Get-Module VenueChain) { Initialize-VenueBoundedJobType })
# r9 (sol r8 B2): every thermal-helper call passes its optional parameters explicitly (the dispatch grace below, the Stopwatch now), so an ambient $PSDefaultParameterValues
# entry can never widen the one-second dispatch grace (a probe admitted 50 s past the deadline) or freeze the thermal clock
$ThermalDispatchGraceSec = 1

$script:summaryBeforeExit = $null   # r3: set once a refusal ends a run that already has a batch receipt; the typed refusal prints the summary just before its exit 2
# LEASE-BATCH-CLAIM-WAIT-GUARD-READ-REFUSAL-1 r3 (fable r2): a claim wait can go on past a read given up on, so a later usage stop must not wait out that stuck read, as Stop-PlanRefused does not
function Stop-Usage([string]$Message) { [Console]::Error.WriteLine("BATCH_USAGE $Message"); if ($script:summaryBeforeExit) { & $script:summaryBeforeExit }; try { Complete-VenueProcess -ExitCode 2 } catch { }; exit 2 }
# VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r8 (adversary pass 14 A3): the deadline passed while the run was still being planned (the leg-set planner's DVE_LEGSET_DEADLINE):
# DEADLINE before every leg ran, exit 3, nothing claimed or submitted; never the usage refusal (exit 2) a malformed set gets
function Stop-PlanDeadline([string]$Message) { [Console]::Error.WriteLine("BATCH_DEADLINE $Message"); if ($script:summaryBeforeExit) { & $script:summaryBeforeExit }; try { Complete-VenueProcess -ExitCode 3 } catch { }; exit 3 }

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
$script:SpecJudgedText = [Collections.Hashtable]::new([StringComparer]::Ordinal)   # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1: spec digest key -> the judged bytes as the leg decodes them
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
    # (VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2: 'sheet' is the post-plan sheet/strip copy-folder check's guard, before any claim)
    if ($GuardReadDelay -cnotmatch '^(claim|open|sheet):(?!rundir=[0-9]+x)(existence|identity|spec|rundir)=([0-9]{1,4})(?:x([0-9]{1,2}))?\z') { Stop-Usage "-GuardReadDelay '$GuardReadDelay' is not <claim|open|sheet>:<existence|identity|spec|rundir>=<sec>[x<n>]" }
    $script:guardDelaySeam = [pscustomobject]@{ guard = $Matches[1]; read = $Matches[2]; ms = [int]$Matches[3] * 1000; left = $(if ($Matches[4]) { [hashtable]::Synchronized(@{ n = [int]$Matches[4] }) } else { $null }) }
}
$cooldownExplicit = $PSBoundParameters.ContainsKey('LeaseCooldownSec'); $budgetExplicit = $PSBoundParameters.ContainsKey('LeaseBudgetSec')
if ($ClaimRenewSec -eq 0) { $ClaimRenewSec = [int][Math]::Max(1, [Math]::Min(600, [Math]::Floor($ClaimTtlSec / 4))) }
if (2 * $ClaimRenewSec -gt $ClaimTtlSec) { Stop-Usage "-ClaimRenewSec $ClaimRenewSec is over half of -ClaimTtlSec ${ClaimTtlSec}: one late renewal would let the claim expire" }
if (2 * $LivenessRenewSec -gt $LivenessWindowSec) { Stop-Usage "-LivenessRenewSec $LivenessRenewSec is over half of -LivenessWindowSec ${LivenessWindowSec}: one late write would lapse a live runner" }
$legPlanMode = ($PSCmdlet.ParameterSetName -ceq 'Plan')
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

function Get-PhysicalPath([string]$Path, [switch]$NativeType) {
    # r10 (adversary r9 A1): the path the file system opens for $Path, every junction, symlink, subst and 8.3 spelling resolved (GetFinalPathNameByHandle), so two spellings
    # of one file compare equal. THE one resolver of every comparison below. Throws when the path cannot be opened (the caller refuses: an unknown location is not a safe one).
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r10 (adversary pass 17 A5): the native type is THE one compiled from the source below, never one that merely has its name. A
    # process that loaded an older checkout's batch first kept a VenueLeaseBatchFinalPath with no OpenForIdentity / FinalPathOf / IdentityOf, Add-Type cannot replace a
    # loaded type, and every guarded open threw on a missing method. The source names its class __NATIVE_TYPE__ and carries its own sha256 (SourceSha256); the plain name
    # is used when it is free or holds THIS source, otherwise the class is compiled under VenueLeaseBatchFinalPath_<first 16 hex of the sha256>, a name only this source
    # takes. -NativeType returns that type, and every other caller (Get-FileIdentity, the TEMP walk, Get-SpecDigestKey, the name-length read) calls through it. It lives in
    # this body, which the claim-guard worker already receives by name ($script:GuardWorkerFunctions), so the worker needs no other function or variable to find it.
    $fpNative = $script:FinalPathNativeType
    if ($fpNative -isnot [type]) {
    $src = @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
public static class __NATIVE_TYPE__ {
    public const string SourceSha256 = "__NATIVE_SHA__";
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
    // VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r7 (pass 11 A6): Identity's two steps apart, so a guarded caller checks its read window between the open and the query
    public static SafeFileHandle OpenForIdentity(string path) {
        SafeFileHandle h = CreateFileW(path, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero);
        if (h.IsInvalid) { int err = Marshal.GetLastWin32Error(); h.Dispose(); throw new Win32Exception(err); }
        return h;
    }
    // r7 (pass 12 A3 = pass 13 A1): Resolve's query apart from its open, ONE GetFinalPathNameByHandleW per call: 0 and the path, or the buffer size the next call needs, so a
    // guarded caller checks its read window before each query (the first, and a resize retry)
    public static uint FinalPathOf(SafeFileHandle h, uint size, out string path) {
        path = null;
        StringBuilder sb = new StringBuilder((int)size);
        uint n = GetFinalPathNameByHandleW(h, sb, size, 0);
        if (n == 0) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
        if (n >= size) { return n + 1; }
        string s = sb.ToString();
        if (s.StartsWith(@"\\?\UNC\", StringComparison.Ordinal)) { path = @"\\" + s.Substring(8); }
        else if (s.StartsWith(@"\\?\", StringComparison.Ordinal)) { path = s.Substring(4); }
        else { path = s; }
        return 0;
    }
    public static string IdentityOf(SafeFileHandle h, out uint links) {
        ByHandleFileInformation info;
        if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
        links = info.Links;
        return info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
    }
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
        $sha = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($src))).ToLowerInvariant()
        $addErr = ''
        foreach ($n in @('VenueLeaseBatchFinalPath', "VenueLeaseBatchFinalPath_$($sha.Substring(0, 16))")) {
            $t = $n -as [type]
            # r10 (adversary pass 20 A1): another checkout in this process can compile the name between the lookup and the compile; its duplicate-type error is not the
            # end: the name is looked up again and, holding another source, the versioned name is tried
            if ($null -eq $t) { try { Add-Type -TypeDefinition ($src.Replace('__NATIVE_TYPE__', $n).Replace('__NATIVE_SHA__', $sha)) -ErrorAction Stop } catch { $addErr = " (last compile: $($_.Exception.Message -replace '\s+', ' '))" }; $t = $n -as [type] }
            $f = $(if ($null -ne $t) { $t.GetField('SourceSha256') } else { $null })
            if ($null -ne $f -and [string]$f.GetValue($null) -ceq $sha) { $fpNative = $t; break }
        }
        if ($fpNative -isnot [type]) { throw "the native type VenueLeaseBatchFinalPath of this source (sha256 $sha) could not be loaded: another type holds both of its names$addErr" }
        $script:FinalPathNativeType = $fpNative
    }
    if ($NativeType) { return $fpNative }
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r7 (pass 12 A3 = pass 13 A1): the open and each final-path query are separate steps, and every query (the first and a resize
    # retry) starts only inside the guard's read window (Test-GuardReadStart; a no-op with no guard budget, or where the function is not defined): an open that returned past
    # the window started GetFinalPathNameByHandleW with no check between them
    # VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1 (adversary pass 20 A4, sibling Get-FileIdentity): the OPEN is a read too: it starts only inside the window, checked after the
    # native-type setup above (which can take its own time), so CreateFileW never starts past it
    if (${function:Test-GuardReadStart}) { Test-GuardReadStart "the open of $Path" }
    $fh = $fpNative::OpenForIdentity([IO.Path]::GetFullPath($Path))
    try {
        $fpSize = [uint32]1024
        while ($true) {
            if (${function:Test-GuardReadStart}) { Test-GuardReadStart "the final path of $Path" }
            $fp = $null
            $fpNeed = $fpNative::FinalPathOf($fh, $fpSize, [ref]$fp)
            if ($fpNeed -eq 0) { return $fp }
            $fpSize = [uint32]$fpNeed
        }
    } finally { $fh.Dispose() }
}

function Get-FileIdentity([string]$Path) {
    # r10 (adversary r10 A1): a hard link has its own final path but is the SAME file, so a path comparison cannot see it; the volume + file index can. links > 1 = the file has another name.
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r7 (pass 11 A6): the open and the identity query are two steps, and the query starts only inside the guard's read window
    # (Test-GuardReadStart, a no-op with no guard budget): an open that returned past the window started the query with no check between them.
    [uint32]$links = 0
    $fpNative = Get-PhysicalPath -NativeType   # r10 (pass 17 A5): this source's type, never a stale one of the same name
    if (${function:Test-GuardReadStart}) { Test-GuardReadStart "the open of $Path" }   # (VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1, pass 20 A4 sibling: the open starts inside the window)
    $h = $fpNative::OpenForIdentity([IO.Path]::GetFullPath($Path))
    try {
        if (${function:Test-GuardReadStart}) { Test-GuardReadStart "the identity query of $Path" }
        $key = $fpNative::IdentityOf($h, [ref]$links)
    } finally { $h.Dispose() }
    [pscustomobject]@{ key = $key; links = [int]$links }
}

function Get-GuardedTreeItems([string]$Root, [switch]$FilesOnly) {
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r7 (pass 10 A3): what Get-ChildItem -Force -Recurse lists under $Root (-FilesOnly: its -File list), walked ONE folder at a time, and
    # each folder's listing starts inside the guard's read window (Test-GuardReadStart throws GUARD_END past it; a no-op with no guard budget). The eager recursive cmdlet passed
    # one check and then opened and listed every nested folder, past the window. As -Recurse without -FollowSymlink, a folder that is a link is listed, never walked into.
    $items = [System.Collections.Generic.List[object]]::new()
    $todo = [System.Collections.Generic.Stack[string]]::new()
    $todo.Push($Root)
    while ($todo.Count -gt 0) {
        $dir = $todo.Pop()
        Test-GuardReadStart "the listing of $dir"
        foreach ($c in @(Get-ChildItem -LiteralPath $dir -Force -ErrorAction Stop)) {
            if ($c.PSIsContainer) {
                if (-not ($c.Attributes -band [IO.FileAttributes]::ReparsePoint)) { $todo.Push($c.FullName) }
                if ($FilesOnly) { continue }
            }
            $items.Add($c)
        }
    }
    $items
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
# (r2 adversary pass 2 A2: the visual strip, strip-<legId>-<venue>-<backend>-<commit>-<stamp>.png, too)
# VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 (#1000 pass-6 A4, pass-7 A6): '^(sheet|strip)-.+\.png\z' refused every such name, those of legs that can write neither file and those of a
# legId that merely starts with a planned one. The names are now the ones the PLANNED legs can write (VenueLegSpecPreflight.psm1 Get-VenueSheetStripLeafPattern, the chain's rule),
# known only once the plan is built: they stay empty while it is built and are set, and every input checked against them, after it (Set-SheetStripLeafPatterns), before any claim.
$script:SheetCopyDirOutputLeafPatterns = @()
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
$script:DefaultStripDirOutputLeafPatterns = @()   # (strip names only, set with the -SheetCopyDir ones once the plan is built)
$script:SheetZonesOnly = $false   # (Get-OutputZones lists only those two zones while it is set: the post-plan re-check)
$script:CopyZonesOff = $false   # (r7 pass 12 A6: Get-OutputZones lists NO copy zone while it is set: the -LegSet route's inline re-check, after the bounded copy-zone pass)
$script:AcceptedCensusOff = $false   # (r5 pass 9 A3: set only around a -LegSet's inline re-check, whose census already ran on the bounded post-plan worker)
# (r3, pass 6 A4: the input's path AS SPELLED -> the file identity Get-RunDirOutputRefusal first saw there; pass 7 A1, A2: keyed by the spelled path, ordinal, never the resolved
# path case-folded: a junction retargeted after the first check keeps its record, and two case-distinct files in a case-sensitive folder keep two)
$script:FirstSeenInputIds = [hashtable]::new([StringComparer]::Ordinal)
# (r6, pass 9 A5: the input's path AS SPELLED -> every file identity a JUDGING read answered from its own handle, Add-JudgedInputId; the acceptance compares it with the accepted one)
$script:JudgedInputIds = [hashtable]::new([StringComparer]::Ordinal)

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
    if (-not $script:SheetZonesOnly) { Wait-GuardReadSeam 'rundir' }   # (r4: the seam stalls reads of -RunDir, which the copy-zone-only listing never makes)
    # (VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r1 adversary pass 2 A1: the post-plan re-check, $script:SheetZonesOnly, lists the two copy zones alone and never opens -RunDir or the claim dir)
    # (r4 pass 8 A4: and no zone's read starts past a guard's read window: Test-GuardReadStart throws GUARD_END, typed by the caller)
    Test-GuardReadStart 'the resolution of the output zones'
    $zones = @($(if (-not $script:SheetZonesOnly) { [pscustomobject]@{ label = '-RunDir'; root = (Remove-TrailingSeparator (Get-PhysicalPath $RunDir)); leaf = $script:RunDirOutputLeafPatterns; dirs = $script:RunDirOutputDirs; linked = @(); rootId = $null; ownedIds = @{} } }))
    if (-not $script:SheetZonesOnly) { Test-GuardReadStart 'the resolution of the claim dir' }
    if (-not $script:SheetZonesOnly -and $script:ClaimDirPath -and (Test-Path -LiteralPath $script:ClaimDirPath -PathType Container)) {
        Test-GuardReadStart 'the physical path of the claim dir'   # (r5 pass 9 A2: each read of a zone starts inside the window, the one after a Test-Path too)
        $zones +=[pscustomobject]@{ label = '-ClaimDir'; root = (Remove-TrailingSeparator (Get-PhysicalPath $script:ClaimDirPath)); leaf = $script:ClaimDirOutputLeafPatterns; dirs = $script:ClaimDirOutputDirs; linked = @(); rootId = $null; ownedIds = @{} }
    }
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r7 (pass 12 A6): the -LegSet route's INLINE re-check (no budget) lists no copy zone: the bounded copy-zone pass before it already
    # checked them inside the room before -DeadlineUtc, and an inline listing of a stalled copy folder held the batch past the deadline with no typed refusal
    if ($script:CopyZonesOff) { return $zones }
    Test-GuardReadStart 'the resolution of the sheet/strip copy folders'
    if ($script:SheetCopyDirPath -and (Test-Path -LiteralPath $script:SheetCopyDirPath -PathType Container)) {   # (r2: the sheet copies, when that folder already exists)
        # r3 (adversary-95105816.json A2): leafDirsDeep, because the leg COPIES to these names: an existing directory at one receives the copy inside it, so Get-RunDirOutputRefusal
        # treats every such directory as an owned directory of this zone (links below it, files hard-linked into it, inputs inside it)
        Test-GuardReadStart 'the physical path of -SheetCopyDir'   # (r5 pass 9 A2)
        $zones +=[pscustomobject]@{ label = '-SheetCopyDir'; root = (Remove-TrailingSeparator (Get-PhysicalPath $script:SheetCopyDirPath)); leaf = $script:SheetCopyDirOutputLeafPatterns; dirs = @(); linked = @(); rootId = $null; ownedIds = @{}; leafDirsDeep = $true }
    }
    Test-GuardReadStart 'the resolution of the default strip folder'
    if ($script:DefaultStripDirPath -and (Test-Path -LiteralPath $script:DefaultStripDirPath -PathType Container)) {   # (r10, pass 13 A3: the leg's default strip folder)
        Test-GuardReadStart 'the physical path of the leg''s default strip folder'   # (r5 pass 9 A2)
        $zones +=[pscustomobject]@{ label = 'the leg''s default strip folder'; root = (Remove-TrailingSeparator (Get-PhysicalPath $script:DefaultStripDirPath)); leaf = $script:DefaultStripDirOutputLeafPatterns; dirs = @(); linked = @(); rootId = $null; ownedIds = @{}; leafDirsDeep = $true }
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
    # r4 (pass 8 A4): $script:refusalGuardEnded says a read of this check would have started past the guard's read window (Test-GuardReadStart threw GUARD_END), so it was not
    # started: the caller (Get-InputOutputRefusal) returns the no-answer end hit, never an alias or an unresolved output
    $script:refusalGuardEnded = $false
    try {
        try { $full = Get-PhysicalPath $Path } catch { $script:refusalInputUnopened = $true; throw }
        $zones = @(Get-OutputZones)
        foreach ($z in $zones) {
            Test-GuardReadStart "the listing of $($z.label)"   # (r4 pass 8 A4)
            # r3 (adversary-95105816.json A2): in a zone whose leaf names are copy destinations (leafDirsDeep: -SheetCopyDir), a DIRECTORY at such a name (a link to one included)
            # is an owned directory: the copy writes inside it. Listed once here, it then takes every owned-directory check below (nested links, hard links, inputs inside it).
            if ($z.PSObject.Properties['leafDirsDeep'] -and $z.leafDirsDeep) {
                $leafDirs = @(Get-ChildItem -LiteralPath $z.root -Force -Directory -ErrorAction Stop | Where-Object { $n = $_.Name; @($z.leaf | Where-Object { [regex]::IsMatch($n, $_, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant) }).Count -gt 0 } | ForEach-Object { $_.Name })
                $z.dirs = @(@($z.dirs) + $leafDirs)
            }
            # a runner-owned name inside the zone that is itself a link: what the runner writes under that name lands at the link's target, so the target is the output
            $linked = @()
            Test-GuardReadStart "the link listing of $($z.label)"   # (r5 pass 9 A2: the second enumeration starts inside the window too)
            foreach ($c in @(Get-ChildItem -LiteralPath $z.root -Force -ErrorAction Stop | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint })) {
                $owned = ($c.Name -iin $z.dirs)
                foreach ($p in $z.leaf) { if ([regex]::IsMatch($c.Name, $p, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)) { $owned = $true } }
                if ($owned) { Test-GuardReadStart "the target of $($c.FullName)"; $linked +=[pscustomobject]@{ name = $c.Name; isDir = [bool]$c.PSIsContainer; physical = (Get-PhysicalPath $c.FullName) } }
            }
            # r12 pass 2 (adversary r12 A1'): and a link BELOW an owned directory (quiet\x.job.ps1 -> a spec, or a junction in it) writes through just the same, whatever the target's link count:
            # anything under an owned directory is a runner output, so every reparse point found there is listed with its physical target. A link that cannot be resolved points at nothing.
            foreach ($d in $z.dirs) {
                $dp = Join-Path $z.root $d
                $top = @($linked | Where-Object { $_.isDir -and $_.name -ieq $d })
                if ($top.Count -gt 0) { $dp = $top[0].physical }
                Test-GuardReadStart "the existence of $dp"   # (r5 pass 9 A2)
                if (-not (Test-Path -LiteralPath $dp -PathType Container)) { continue }
                Test-GuardReadStart "the listing of $dp"   # (r5 pass 9 A2)
                foreach ($c in @(Get-GuardedTreeItems $dp | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint })) {   # (r7 pass 10 A3: one folder at a time, each inside the window)
                    Test-GuardReadStart "the target of $($c.FullName)"   # (r5 pass 9 A2)
                    $target =$(try { Get-PhysicalPath $c.FullName } catch { if ([string]$_.Exception.Message -clike 'GUARD_END*') { throw }; $null })   # (r8 pass 15 A3 sibling: the window's end is not "no target")
                    if ($target) { $linked += [pscustomobject]@{ name = $c.Name; isDir = [bool]$c.PSIsContainer; physical = $target; nested = $true } }
                }
            }
            $z.linked = $linked
            Test-GuardReadStart "the identities of $($z.label)"   # (r4 pass 8 A4)
            # r13 (Dot A2''): a final path has more than one SPELLING (\\localhost\C$\run\gate.log and C:\run\gate.log are one file, one link, no reparse point), so every location
            # below is also compared by identity (volume serial + file index), which no spelling changes. One that cannot be read refuses the input (the catch).
            $z.rootId = (Get-FileIdentity $z.root).key
            # (r5 pass 9 A2: each owned directory's existence and identity, and each link's identity, start inside the window, one read at a time)
            foreach ($d in $z.dirs) { $dp = Join-Path $z.root $d; Test-GuardReadStart "the existence of $dp"; if (Test-Path -LiteralPath $dp -PathType Container) { Test-GuardReadStart "the identity of $dp"; $z.ownedIds[$d] = (Get-FileIdentity $dp).key } }
            foreach ($l in $z.linked) { Test-GuardReadStart "the identity of $($l.physical)"; $l | Add-Member -NotePropertyName id -NotePropertyValue (Get-FileIdentity $l.physical).key }
        }
        # r10 (adversary r10 A1): and a HARD link is a second name for the same file, with its own final path, so the paths differ while the file is the one the runner writes. Compare file
        # identity: only an input with more than one name can be one, and then only the outputs that already exist can be its other name.
        Test-GuardReadStart "the identity of $full"   # (r4 pass 8 A4)
        try { $id = Get-FileIdentity $full } catch { $script:refusalInputUnopened = $true; throw }
        # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r3 (pass 6 A4): the identity FIRST seen at each physical path (the preflight's alias check, before the planning reads), never overwritten;
        # the acceptance refuses an input whose identity changed since. Main thread only: the guard worker carries no such table.
        if ($script:FirstSeenInputIds -is [hashtable] -and $Path -and -not $script:FirstSeenInputIds.ContainsKey($Path)) { $script:FirstSeenInputIds[$Path] = [string]$id.key }
        # r13 (Dot A2''): the identity of every directory above the input, nearest first, for the zone and owned-directory comparisons below
        $aboveIds = [System.Collections.Generic.List[string]]::new()
        $a = [IO.Path]::GetDirectoryName($full)
        # (r5 pass 9 A2: each folder's identity read starts inside the window; a GUARD_END is not an input that did not open, so it goes past the catch's typing)
        try { while ($a) { Test-GuardReadStart "the identity of $a"; $aboveIds.Add((Get-FileIdentity $a).key); $a = [IO.Path]::GetDirectoryName($a) } } catch { if (-not ($_.Exception -is [TimeoutException] -and $_.Exception.Message.StartsWith('GUARD_END'))) { $script:refusalInputUnopened = $true }; throw }   # r6: the input's own folders
        if ($id.links -gt 1) {
            foreach ($z in $zones) {
                Test-GuardReadStart "the hard-link scan of $($z.label)"   # (r4 pass 8 A4)
                $scan = [System.Collections.Generic.List[object]]::new()
                foreach ($c in @(Get-ChildItem -LiteralPath $z.root -Force -File -ErrorAction Stop)) {
                    foreach ($p in $z.leaf) { if ([regex]::IsMatch($c.Name, $p, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)) { $scan.Add($c); break } }
                }
                foreach ($d in $z.dirs) {
                    $dp = Join-Path $z.root $d
                    $lk = @($z.linked | Where-Object { $_.isDir -and -not $_.nested -and $_.name -ieq $d })
                    if ($lk.Count -gt 0) { $dp = $lk[0].physical }
                    Test-GuardReadStart "the existence of $dp"   # (r5 pass 9 A2)
                    if (Test-Path -LiteralPath $dp -PathType Container) { Test-GuardReadStart "the listing of $dp"; foreach ($c in @(Get-GuardedTreeItems $dp -FilesOnly)) { $scan.Add($c) } }   # (r7 pass 10 A3)
                }
                foreach ($c in $scan) {
                    Test-GuardReadStart "the identity of $($c.FullName)"   # (r4 pass 8 A4)
                    if (((Get-FileIdentity $c.FullName).key -ceq $id.key) -and ((Test-GuardReadStart "the physical path of $($c.FullName)") -or $true) -and ((Get-PhysicalPath $c.FullName) -ine $full)) { $hardLinkOf = $c.FullName; $hardLinkZone = $z; break }
                }
                if ($hardLinkOf) { break }
            }
        }
    } catch {
        $m = $_.Exception.Message -replace '\s+', ' '
        # (r4 pass 8 A4: a read that would have started past the read window: no answer about this input; Get-InputOutputRefusal returns the end hit)
        if ($_.Exception -is [TimeoutException] -and $_.Exception.Message.StartsWith('GUARD_END')) { $script:refusalGuardEnded = $true; $script:refusalInputUnopened = $false; return "'$Path' was not checked: $m" }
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
        try { $n = (Get-PhysicalPath -NativeType)::MaxComponent([IO.Path]::GetPathRoot((Get-PhysicalPath $RunDir))); if ($n -gt 0) { $script:MaxNameComponent = $n } } catch { }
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
    # r5 (pass 9 A2): under a guard budget each of these reads starts inside its read window (Test-GuardAskRoom 0), one at a time; one that would start past it is not started and
    # this answers GUARD_END (no answer about the input), which each guard caller types: the end hit, or after a listing miss the miss that stands. Inline (no budget) never.
    try {
        if (-not (Test-GuardAskRoom 0)) { return 'GUARD_END' }
        $null = Get-PhysicalPath $Path
        if (-not (Test-GuardAskRoom 0)) { return 'GUARD_END' }
        $null = Get-FileIdentity $Path
        if (-not (Test-GuardAskRoom 0)) { return 'GUARD_END' }
        if ([IO.Directory]::Exists($Path)) { return 'INPUT_UNREADABLE' }
        if (-not $SkipRead) { if (-not (Test-GuardAskRoom 0)) { return 'GUARD_END' }; $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)); $fs.Dispose() }
        # VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1 (adversary pass 21 A1, the pass 18 A2 class): an open that ANSWERED past the read window (started at 29.80 s of 30, back at
        # 30.10 s) is no answer either: GUARD_END, so the caller keeps the last answered classification instead of taking back its answer and returning the no-answer end hit
        if (-not (Test-GuardAskRoom 0)) { return 'GUARD_END' }
        return ''
    } catch { if ([string]$_.Exception.Message -clike 'GUARD_END*') { return 'GUARD_END' } }   # r8 (pass 15 A3 sibling): a query the window cut is no answer about the input
    # r6 (adversary r6 A1): only "not found" is gone; an input whose lookup is DENIED is there and will not open (Test-NothingAtName)
    if (-not (Test-GuardAskRoom 0)) { return 'GUARD_END' }
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r8 (adversary pass 15 A3): Get-PhysicalPath and Get-FileIdentity throw GUARD_END when the read window closed under an open that
    # answered late (r7 pass 11 A6, pass 12 A3); that is NO answer about the input, never INPUT_UNREADABLE (an answered refusal that skipped the claim-wait retry, exit 2)
    if (Test-NothingAtName $Path) { if (-not (Test-GuardAskRoom 0)) { return 'GUARD_END' }; try { $null = Get-PhysicalPath ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($Path))); return 'INPUT_VANISHED' } catch { if ([string]$_.Exception.Message -clike 'GUARD_END*') { return 'GUARD_END' } } }
    'INPUT_UNREADABLE'
}

function Test-NothingAtName([string]$Path) {
    # r6 (adversary r6 A1): $true only when the file system says nothing is at $Path (file or folder not found). Access denied, a sharing violation or any other error is an entry
    # that is there but will not answer, never "gone" (Get-Item and Test-Path said gone for a lookup that was denied). A link is the entry itself: its target is not followed.
    try { $null = [IO.File]::GetAttributes($Path); $false } catch [IO.FileNotFoundException] { $true } catch [IO.DirectoryNotFoundException] { $true } catch { $false }
}

function Test-GuardAskRoom([double]$AheadSec = 0.2) {
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2 (pass 5 A3): may the guard ask once more (a 200 ms pause, then one more read) inside its budget? Always, with no budget (an inline guard).
    # r3 (pass 6 A1): and before the budget's ABSOLUTE end (endUtc, on a fresh UTC read), not only its Stopwatch, which a caller stalled before it started reads late. Called with 0
    # AFTER the pause as well: a pause that overshot either end starts no more reads (the miss stands, fail closed).
    # r4 (hosted CI on a2b7122d): the read window ends at $guardReadEndSec on the budget's clock when Invoke-InputGuard handed its worker one: the budget's sec, or, for a budget
    # with NO room (a short lease's post-open guard), the legacy 2 s window in which the location checks still run (the content check then refuses with the budget's code). Unset
    # (inline, or a lifted test) it is the budget's sec. A budget with an absolute end never takes the no-room window (its worker is not started under the floor).
    $gb = $script:guardBudget
    if ($null -eq $gb) { return $true }
    $endSec = $(if ($null -ne $script:guardReadEndSec) { [double]$script:guardReadEndSec } else { [double]$gb.sec })
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r7 (pass 11 A5): the UTC clock is read FIRST and the budget's clock LAST, so a caller paused inside the UTC read is seen on the
    # budget's clock (it was sampled before the UTC call: 119.9 s, a pause to 120.3 s, and a read was admitted past a 120 s window)
    # r7 (pass 12 A5): and the UTC read is BRACKETED by two reads of the budget's clock, so a pause on either side of it is measured: the absolute end is judged on the UTC
    # sample plus the time the budget's clock saw pass after the first read (an upper bound on UTC at the second read), the relative end on the second read. One decision, at
    # one instant, on both clocks: a pause between the UTC read and the relative read can no longer leave a stale UTC sample admitting a read past the absolute end.
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r9 (adversary pass 16 A5): an absolute end this budget was SEEN past (a UTC sample at or past endUtc) is final for the budget: a
    # UTC clock stepped back afterwards never admits another read on it (the sample said the end had come)
    if ($null -ne $script:guardCutSeenFor -and [object]::ReferenceEquals($script:guardCutSeenFor, $gb)) { return $false }
    $askC1 = $gb.clock.Elapsed.TotalSeconds
    if ($gb.PSObject.Properties['endUtc'] -and $null -ne $gb.endUtc) {
        # r8 (pass 13 A2): which side of the UTC read a pause fell on is unknown, so a pause BEFORE it (already inside the UTC sample) was charged twice.
        # r9 (adversary pass 15 A1 = pass 16 A2): r8's re-sample above a 1 ms threshold still charged a pause under it twice (0.4 ms of room read as -0.4 ms). TWO UTC reads,
        # each bracketed (C1 U1 C2 U2 C3), give two upper bounds on UTC at C3: U1 + (C3 - C1) and U2 + (C3 - C2). ONE pause anywhere is charged once by at least one of them
        # (before U1: U2's; between U1 and C2: both; between C2 and U2: U1's; after U2: both), so their minimum is exact for one pause and never below the real UTC (fail
        # closed). Each raw sample is a lower bound on now too: a sample at or past the end is the end, whatever a later sample says (pass 16 A5).
        $askU1 = Get-GuardUtcNow
        $askC2 = $gb.clock.Elapsed.TotalSeconds
        $askU2 = Get-GuardUtcNow
        $askC3 = $gb.clock.Elapsed.TotalSeconds
        $askB1 = $askU1.AddSeconds([Math]::Max(0.0, $askC3 - $askC1)); $askB2 = $askU2.AddSeconds([Math]::Max(0.0, $askC3 - $askC2))
        $askAt = $(if ($askB1 -le $askB2) { $askB1 } else { $askB2 })
        foreach ($u in @($askU1, $askU2)) { if ($u -gt $askAt) { $askAt = $u } }
        if ($askAt -ge [DateTime]$gb.endUtc) { $script:guardCutSeenFor = $gb; return $false }
        if ($askAt.AddSeconds($AheadSec) -ge [DateTime]$gb.endUtc) { return $false }
        $askC2 = $askC3
    } else { $askC2 = $askC1 }
    $askC2 + $AheadSec -lt $endSec
}

function Get-GuardUtcNow {
    # r3 (pass 6 A1, A2): the one UTC read of the guard's absolute-end checks (a seam the timing sweeps replace with a fake clock)
    [DateTime]::UtcNow
}

function Get-GuardWaitSliceSec([double]$WaitSec, [double]$ElapsedSec, $EndUtc, [DateTime]$NowUtc, $CutLeftSec = $null) {
    # r3 (pass 6 A2): the next slice of Invoke-InputGuard's wait: what is left of its relative wait and of the absolute end plus the 0.5 s grace (from a FRESH UTC read), at most
    # 0.1 s, so a UTC clock that moves past the end while the guard waits is seen within one slice; 0 ends the wait.
    # r5 (pass 9 A1): and of the cutoff on the BUDGET'S clock ($CutLeftSec: $waitCutSec less the budget clock now, read fresh for each slice), so a caller stalled between
    # its wait sample and the start of $waitClock (whose fresh Stopwatch reads 0 on resume) never waits past the budget's end plus the grace while its worker is pending
    $rem = $WaitSec - $ElapsedSec
    if ($null -ne $CutLeftSec) { $rem = [Math]::Min([double]$rem, [double]$CutLeftSec) }
    if ($null -ne $EndUtc) { $rem = [Math]::Min([double]$rem, ([DateTime]$EndUtc).AddSeconds(0.5).Subtract($NowUtc).TotalSeconds) }
    if ($rem -le 0) { return 0.0 }
    [Math]::Min([double]$rem, 0.1)
}

function Get-GuardEndHit([object]$Input_, [string]$Read, [switch]$Ended) {
    # r3 (pass 7 A4): $null while the guard's budget and its absolute end leave room to START a read (always, with no budget); else the typed refusal. No fresh read starts after
    # either end: the 0.5 s grace only lets a read already started answer. Called before each input's first read and before each later read of it in Get-InputOutputRefusal.
    # r4 (pass 8 A6): the hit is a NO-ANSWER one (noAnswer, as a worker given up on at the bound is): a claim poll whose budget ended asks again on its next poll, and an answered
    # failure the pass already holds outranks it (Select-GuardEndAnswer). -Ended: a read inside already found the end (Test-GuardReadStart threw), so no new check is made.
    if (-not $Ended -and (Test-GuardAskRoom 0)) { return $null }
    [pscustomobject]@{ kind = 'content'; item = [int]$Input_.item; code = 'SHARE_UNREACHABLE'; locationUnknown = $true; noAnswer = $true; readAbandoned = $false
        why ="the guard's budget ended before $Read of the $($Input_.kind) input $($Input_.path) could start, so it was not started; an input whose location is unknown is refused, and nothing more is written into -RunDir" }
}

function Test-GuardReadStart([string]$What) {
    # r4 (pass 8 A4, A8): every fresh file-system read of a guard pass starts inside its read window (Test-GuardAskRoom 0) or not at all: past it this throws a GUARD_END
    # TimeoutException, which Get-RunDirOutputRefusal and the accepted-identity census turn into the no-answer end hit (the 0.5 s grace is for a read already started).
    # Inline (no budget) it never throws.
    if (-not (Test-GuardAskRoom 0)) { throw [TimeoutException]::new("GUARD_END the guard's budget ended before $What could start") }
}

function Select-GuardEndAnswer($OutputUnresolved, $Unresolved, $GoneBuild, $EndHit) {
    # r4 (pass 8 A6): what a guard pass whose budget ended returns: an answered failure it already holds (an output that would not resolve, an input that would not open, a
    # staged build manifest found gone: sticky, as at the pass's own end), else the no-answer end hit, which a claim poll asks again
    if ($OutputUnresolved) { return $OutputUnresolved }
    if ($Unresolved) { return $Unresolved }
    if ($GoneBuild) {
        return [pscustomobject]@{ kind = 'content'; item = $GoneBuild.item; code = 'BUILD_NOT_STAGED'
            why = "the staged build manifest $($GoneBuild.path) was gone when this guard pass looked for it, and the pass's budget then ended before it finished, so the pass does not vouch for it; refused on this poll (fail closed), and no leg runs on it" }
    }
    $EndHit
}

function Find-AcceptedIdentityInCopyZones([string]$Key) {
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2 (pass 5 A4): '' unless a file at a sheet/strip name the planned legs copy to (or inside a directory at such a name, which the copy
    # writes into) IS the file of identity $Key; else that file and its zone. Lists the copy zones only ($script:SheetZonesOnly); a read that fails throws (the guard refuses).
    # r4 (pass 8 A5): the claim and open guards run it too, so it keeps only the copy zones (leafDirsDeep: -SheetCopyDir and the default strip folder) of Get-OutputZones.
    # r4 (pass 8 A4): no listing or identity read starts past the read window (Test-GuardReadStart throws GUARD_END); the caller types every throw (pass 8 A8).
    if (-not $Key) { return '' }
    foreach ($z in @(Get-OutputZones | Where-Object { $_.PSObject.Properties['leafDirsDeep'] -and $_.leafDirsDeep })) {
        Test-GuardReadStart "the listing of $($z.label)"
        foreach ($c in @(Get-ChildItem -LiteralPath $z.root -Force -ErrorAction Stop)) {
            $own = $false
            foreach ($p in $z.leaf) { if ([regex]::IsMatch($c.Name, $p, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)) { $own = $true; break } }
            if (-not $own) { continue }
            Test-GuardReadStart "the listing of $($c.FullName)"
            $files = $(if ($c.PSIsContainer) { @(Get-GuardedTreeItems $c.FullName -FilesOnly) } else { @($c) })   # (r7 pass 10 A3: one folder at a time, each listing inside the window)
            foreach ($f in $files) { Test-GuardReadStart "the identity of $($f.FullName)"; if ((Get-FileIdentity $f.FullName).key -ceq $Key) { return "$($f.FullName), a file this run writes under $($z.label)" } }
        }
    }
    ''
}

function Get-InputOutputRefusal {
    # r11 (sol r10 blocker 3): the first validated input (the plan file, then each leg spec) that is now a file this run writes; $null when none is. Defined once the plan is built;
    # the very guard the preflight uses (Get-RunDirOutputRefusal), run again once the claim is held, because an alias can appear while the batch waits for a foreign claim.
    # r4 (sol r3 B1): once a claim or a lease is held this runs on Invoke-InputGuard's bounded worker; $script:guardProgress tells that caller which read was still running at its bound
    # r5: an input that cannot be opened any more is its own hit (kind unresolved, Get-InputUnresolvedCode), never "an input is a runner output", and a real alias outranks it.
    # r6 (sol r5b B1 = Dot A1; RPF-06): an output that could not be inspected is its own hit (kind output, OUTPUT_ZONE_UNRESOLVED), never an alias; a real alias outranks it, and it
    # outranks an unresolved input and a content hit (an output zone nobody inspected is never hidden behind them: the receipt guard asks file by file when it sees one)
    $unresolved = $null; $outputUnresolved = $null; $goneBuild = $null
    # VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1 (adversary pass 18 A2 = pass 19 A3 = pass 20 A2): the input's LAST ANSWERED classification (INPUT_VANISHED or
    # INPUT_UNREADABLE) is published to the guard's caller the moment it answers (answeredFailure), so a later read of the same input that hangs past the worker's bound
    # (a re-listing, a retry) never turns it into the no-answer abandonment and a claim re-poll; an answer that later clears (the input opened) takes back only what it
    # published itself, never an earlier input's answer or an output this pass could not inspect
    $noteAnswer = { param([string]$Code) $gp = $script:guardProgress; if (-not $gp -or $ans.held -or $Code -ceq 'GUARD_END') { return }
        if ($Code) { $ans.mine = "$Code $($g.path)"; $gp.answeredFailure = $ans.mine } elseif ($null -ne $ans.mine -and [string]$gp.answeredFailure -ceq $ans.mine) { $gp.answeredFailure = $null; $ans.mine = $null } }
    foreach ($g in $script:guardedInputs) {
        $ans = @{ held = $(if ($script:guardProgress) { [string]$script:guardProgress.answeredFailure } else { '' }); mine = $null }
        Set-GuardProgress $g "the location of the $($g.kind) input $($g.path)" 'location'
        # a staged build manifest that is gone has no location to compare; Get-InputContentRefusal types that (BUILD_NOT_STAGED). r5b (adversary r5b A1): a folder at its name is not gone.
        # r6 (adversary r6 A1 sibling): gone means not found; a manifest whose lookup is denied is still there (Test-Path said gone)
        if ($g.kind -ceq 'build') { Wait-GuardReadSeam 'existence' }
        # (r3 pass 7 A4: no read of this input starts once the budget or its absolute end has passed; a sticky earlier answer outranks the refusal, as it would any content hit)
        $eh = Get-GuardEndHit $g 'the first read'; if ($eh) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild $eh) }   # (r4 pass 8 A6: the sticky answers, then the end hit)
        # (VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2: a manifest found gone is NOT asked again, unlike a spec: the r5 hub ruling below makes a gone-then-back manifest that pass's
        # refusal, fail closed; r2 pass 5 A5's build half is DISTINGUISHED on it)
        if ($g.kind -ceq 'build' -and (Test-NothingAtName $g.path)) {
            if ($script:guardProgress) { $script:guardProgress.answeredFailure = "BUILD_NOT_STAGED $($g.path)" }   # r3 adversary pass 2 A1, r4: read by Invoke-InputGuard if a later read stalls or the pass ends with no room
            if (-not $goneBuild) { $goneBuild = $g }   # r5 (sol r4 B1): sticky, below
            continue
        }
        # the step above is this input's own share alone; the one below also walks -RunDir and -ClaimDir on this host, so guardReads tells a stalled share from a slow host
        if ($g.kind -ceq 'build') { Set-GuardProgress $g "the location of the $($g.kind) input $($g.path)" 'location' ':path' }
        Wait-GuardReadSeam 'identity'
        $eh = Get-GuardEndHit $g 'the listing'; if ($eh) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild $eh) }   # (r4 pass 8 A6: the sticky answers, then the end hit)   # (r3 pass 7 A4)
        # r5b (adversary r5b A2): only a refusal reached with the input itself open is an alias. An input that did not open while the guard ran got no answer from it (a save-as-rename's
        # moment): the guard is asked again, at most three times, and an input that never stays open is unresolved, never a runner output.
        # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2 (adversary A5): a first answer of INPUT_VANISHED or INPUT_UNREADABLE no longer ends the asking: the rename may be restored
        # a moment later, so each of the three asks lists again, 200 ms apart (inside the guard worker's bound, which gives up on the whole pass), and the LAST answer stands
        # (pass 5 A3: and no ask starts once the guard's budget is spent: an answer reached in the 0.5 s grace by an ask started after it would authorize a late pass)
        $code = ''
        # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r9 (adversary pass 16 A3, siblings :1031 :1059): a classification the window cut (not started, or a GUARD_END inside it) is NO
        # answer about the input. On the first ask nothing has answered yet, so the pass returns the no-answer end hit (the sticky answers first) and a claim poll asks
        # again; it was INPUT_UNREADABLE, an answered refusal that skipped the claim-wait retry (exit 2). On a later ask the last ANSWERED classification stands.
        # r9 (adversary pass 17 A2): a later listing the window CUT (refusalGuardEnded) answers nothing, so an earlier ask's answered classification stands ($keptAnswer);
        # r9 (pass 17 A1): a re-ask the room cut ($askRoomCut) after a classification that OPENED the input leaves the alias listing unanswered: the end hit, below
        $keptAnswer = $false; $askRoomCut = $false
        for ($ask = 1; $ask -le 3; $ask++) {
            $why = Get-RunDirOutputRefusal $g.path
            if ($why -and $script:refusalGuardEnded -and $code) { $keptAnswer = $true; break }
            if (-not $why -or -not $script:refusalInputUnopened) { $code = ''; break }
            $answered = $code
            if (-not (Test-GuardAskRoom 0)) {   # (r3 pass 7 A4: the classification read is a read too; none starts past the end)
                if (-not $answered) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'the classification read' -Ended)) }
                break
            }
            $code = Get-InputUnresolvedCode $g.path
            & $noteAnswer $code   # (VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1, pass 19 A3: published as it answers)
            if ($code -ceq 'GUARD_END') {   # (r5 pass 9 A2: a classification read past the window was not started, or the window closed inside it)
                if (-not $answered) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'the classification read' -Ended)) }
                $code = $answered; break
            }
            # (r3 pass 6 A1: and checked again AFTER the pause, which can overshoot: no listing starts past the budget or its absolute end)
            if ($ask -lt 3) { if (-not (Test-GuardAskRoom)) { $askRoomCut = $true; break }; [Threading.Thread]::Sleep(200); if (-not (Test-GuardAskRoom 0)) { $askRoomCut = $true; break } }
        }
        # (r4 pass 8 A4: a listing whose next read would have started past the read window answered nothing about this input: the sticky answers, then the end hit)
        if ($why -and $script:refusalGuardEnded -and -not $keptAnswer) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'a read of the listing' -Ended)) }
        if ($why -and $script:refusalInputUnopened -and -not $code) {
            # (r9 pass 17 A1: the input OPENED on its last classification and the room cut the re-listing: no answer about an alias, the end hit; not INPUT_UNREADABLE from the stale listing)
            if ($askRoomCut) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'the re-listing' -Ended)) }
            # VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1 (adversary pass 18 A3): the input OPENED on the THIRD classification, after the last listing, so no listing ever
            # completed with it open: it is listed once more, inside the window (a listing the window cuts, or no room to start one, is the no-answer end hit), and only a
            # listing that still cannot open it is INPUT_UNREADABLE; the stale miss before the open was made an answered refusal (no claim re-poll)
            if (-not (Test-GuardAskRoom 0)) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'the re-listing' -Ended)) }
            $why = Get-RunDirOutputRefusal $g.path
            if ($why -and $script:refusalGuardEnded) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'a read of the listing' -Ended)) }
            if ($why -and $script:refusalInputUnopened) { $code = 'INPUT_UNREADABLE'; & $noteAnswer $code }
        }
        if ($why -and $script:refusalOutputUnresolved) {
            # r12 (#704 merge): an output zone that will not resolve (-RunDir itself, a junction to it gone) under a guard budget is a location left unknown too (#705 r5 adversary
            # pass 2 A2), so -RunDir is not read again unbounded on the main thread (test_artifact_preflight_r5_adv_p2_a2_a_rundir_junction_removed_after_the_open_...)
            if (-not $outputUnresolved) { $outputUnresolved = [pscustomobject]@{ kind = 'output'; input = $g.kind; item = $g.item; code = 'OUTPUT_ZONE_UNRESOLVED'; path = $g.path; why = $why; locationUnknown = ($null -ne $script:guardBudget) } }
            if ($script:guardProgress) { $script:guardProgress.answeredFailure = "OUTPUT_ZONE_UNRESOLVED $($g.path)" }   # r3 adversary A2: read by Invoke-InputGuard if a later read stalls
            $why = ''   # no answer about this input: it is still checked as an input below
        }
        # r5b (adversary r5b A1): no output, but the input may be a folder now (it opens, and reads as nothing)
        if (-not $why) {
            $eh = Get-GuardEndHit $g 'the data open'; if ($eh) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild $eh) }   # (r4 pass 8 A6: the sticky answers, then the end hit)   # (r3 pass 7 A4)
            $code = Get-InputUnresolvedCode $g.path -SkipRead:($g.kind -ceq 'build')
            & $noteAnswer $code
            # (r2 pass 5 A5: a data open that failed for a moment after the listing is asked again as well, 200 ms apart, at most three times, inside the budget)
            # (r3 pass 6 A1: the budget is checked again after the pause; pass 6 A3: an open that recovered on a re-ask is a file this pass never LISTED, so it is listed once more,
            # inside the budget, and its alias stands; with no room left for that listing it stays unresolved, fail closed)
            $retried = $false; $openAnswered = $(if ($code -cne 'GUARD_END') { $code } else { '' })
            for ($k = 2; $code -and $code -cne 'GUARD_END' -and $k -le 3 -and (Test-GuardAskRoom); $k++) {
                [Threading.Thread]::Sleep(200); if (-not (Test-GuardAskRoom 0)) { break }; $retried = $true; $code = Get-InputUnresolvedCode $g.path -SkipRead:($g.kind -ceq 'build')
                & $noteAnswer $code; if ($code -cne 'GUARD_END') { $openAnswered = $code }
            }
            # (r5 pass 9 A2: a data-open read that would have started past the window was not started: no answer about this input, so the sticky answers, then the end hit)
            # VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1 (adversary pass 18 A2 = pass 20 A2): a RETRY the window cut answered nothing, so the last answered data open
            # (INPUT_UNREADABLE at 29.70 s of a 30 s guard) stands, as a cut re-listing keeps the listing loop's answer; only a FIRST open the window cut is the end hit
            if ($code -ceq 'GUARD_END' -and $openAnswered) { $code = $openAnswered }
            if ($code -ceq 'GUARD_END') { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'a read of the data open' -Ended)) }
            if ($retried -and -not $code) {
                # (r9 pass 16 A3 sibling: an open that recovered on a re-ask, with no room left to LIST it again, got no answer about an alias: the no-answer end hit, not INPUT_UNREADABLE)
                if (-not (Test-GuardAskRoom 0)) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'the re-listing' -Ended)) }
                else {
                    $why = Get-RunDirOutputRefusal $g.path
                    if ($why -and $script:refusalGuardEnded) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'a read of the listing' -Ended)) }   # (r4 pass 8 A4)
                    if ($why -and $script:refusalOutputUnresolved) {
                        if (-not $outputUnresolved) { $outputUnresolved = [pscustomobject]@{ kind = 'output'; input = $g.kind; item = $g.item; code = 'OUTPUT_ZONE_UNRESOLVED'; path = $g.path; why = $why; locationUnknown = ($null -ne $script:guardBudget) } }
                        if ($script:guardProgress) { $script:guardProgress.answeredFailure = "OUTPUT_ZONE_UNRESOLVED $($g.path)" }
                        $why = ''
                    } elseif ($why -and $script:refusalInputUnopened) { $code = 'INPUT_UNREADABLE'; $why = '' }
                }
            }
        }
        if (-not $code) {
            & $noteAnswer ''   # (r1 pass 19 A3: this input holds no input failure; a provisional one it published is taken back)
            if ($why) { return [pscustomobject]@{ kind = $g.kind; item = $g.item; why = $why } }
            # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2 (pass 5 A4): the post-plan copy-folder pass also compares the file the input was ACCEPTED as (its identity at acceptance)
            # with every name the planned legs copy to: an accepted spec renamed aside after the plan, its path refilled with a one-link copy, would otherwise stay hard-linked
            # under a sheet or strip name and be overwritten by the leg's forced copy
            # r4 (pass 8 A5): and the claim and open guards run it too, once the plan set the copy names: a copy alias of the ACCEPTED file that appears while the batch waits
            # (the input's path refilled meanwhile with a byte-identical one-link file) is refused there as the post-plan pass refuses it, never left to the leg's forced copy
            $copyNames = (@($script:SheetCopyDirOutputLeafPatterns | Where-Object { $_ }).Count + @($script:DefaultStripDirOutputLeafPatterns | Where-Object { $_ }).Count) -gt 0
            # (r4: not once the pass holds an output it could not inspect: that answer is the pass's, fail closed, and the census would only spend the budget on it)
            # (r5 pass 9 A3: not in a -LegSet's inline re-check, $script:AcceptedCensusOff: its census ran on the bounded post-plan worker; the worker never sets it)
            # (r6 pass 10 A4: nor in the receipt guard, Test-ReceiptWriteSuppressed, which runs inline on the caller with no bound: the base ran no census there)
            if (-not $script:AcceptedCensusOff -and -not $script:receiptGuardActive -and -not $outputUnresolved -and ($script:SheetZonesOnly -or $copyNames) -and $g.PSObject.Properties['accepted'] -and $g.accepted) {
                $eh = Get-GuardEndHit $g 'the accepted-identity census'; if ($eh) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild $eh) }   # (r4 pass 8 A6: the sticky answers, then the end hit)   # (r3 pass 7 A4)
                # r4 (pass 8 A4, A8): a census read past the window is the no-answer end hit; any other census read that fails (a copy-zone file gone between its listing and its
                # identity read, a folder that will not list) is an output that could not be inspected, OUTPUT_ZONE_UNRESOLVED, never the worker's generic LEG_PLAN_INVALID
                # (r4: the census lists the two copy zones ALONE, as the post-plan pass does: in a claim or open guard it never resolves -RunDir or the claim dir again, whose own
                # answer for this pass, sticky in $outputUnresolved, stands; and an answer the pass already holds outranks a census failure)
                $acceptedAt = ''; $sheetZonesWas = $script:SheetZonesOnly
                try { $script:SheetZonesOnly = $true; $acceptedAt = Find-AcceptedIdentityInCopyZones ([string]$g.accepted.key) }
                catch {
                    if ($outputUnresolved) { return $outputUnresolved }
                    if ($_.Exception -is [TimeoutException] -and $_.Exception.Message.StartsWith('GUARD_END')) { return (Select-GuardEndAnswer $outputUnresolved $unresolved $goneBuild (Get-GuardEndHit $g 'a read of the accepted-identity census' -Ended)) }
                    if ($script:guardProgress) { $script:guardProgress.answeredFailure = "OUTPUT_ZONE_UNRESOLVED $($g.path)" }
                    return [pscustomobject]@{ kind = 'output'; input = $g.kind; item = $g.item; code = 'OUTPUT_ZONE_UNRESOLVED'; path = $g.path; locationUnknown = ($null -ne $script:guardBudget)
                        why = "'$($g.path)' cannot be checked against the sheet/strip names this run copies to: a copy-folder entry could not be listed or identified ($($_.Exception.Message -replace '\s+', ' ')); outputs whose location is unknown are refused" }
                } finally { $script:SheetZonesOnly = $sheetZonesWas }
                if ($acceptedAt) { return [pscustomobject]@{ kind = $g.kind; item = $g.item; why = "'$($g.path)' was accepted as the file now at $acceptedAt" } }
            }
            continue
        }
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
# VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2 (r1 adversary pass 3 A1): the post-plan sheet/strip copy-folder check's bound: the room before -DeadlineUtc less this reserve (the typed
# refusal's own end, as the export-budget preflight keeps 2 s) and less Invoke-InputGuard's 0.5 s grace, under this cap (the preflight child's own 120 s)
$script:SheetZoneCheckReserveSec = 2
$script:SheetZoneCheckMaxSec = 120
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
    'Test-GuardAskRoom', 'Find-AcceptedIdentityInCopyZones',   # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2 (pass 5 A3, A4, A5)
    'Get-GuardUtcNow', 'Get-GuardEndHit',   # r3 (pass 6 A1, pass 7 A4): Test-GuardAskRoom's UTC read of the absolute end; no read starts past it
    'Test-GuardReadStart', 'Select-GuardEndAnswer',   # r4 (pass 8 A4, A6): no zone or census read starts past the window; the sticky answers outrank the end hit
    'Get-GuardedTreeItems',   # r7 (pass 10 A3): the zone and census tree walks, one folder listing at a time inside the window
    'Get-SpecReadBoundSec', 'Read-SpecBytesWithin', 'Get-BytesSha256', 'Add-JudgedInputId')   # r19 (sol r18 B1, B2): the bounded spec read and its binding to the judged bytes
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
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r6 (pass 10 A4): with no budget in force the pass runs inline on the caller with no bound, so the accepted-identity census (a listing
    # of each copy folder, which this card added) is off there, as in the base; it runs only on a bounded pass
    if ($null -eq $gb) { $censusWas = $script:AcceptedCensusOff; $script:AcceptedCensusOff = $true; try { return Get-InputOutputRefusal } finally { $script:AcceptedCensusOff = $censusWas } }
    $script:lastGuardSeam = $gb.seam
    $left = $gb.sec - $gb.clock.Elapsed.TotalSeconds
    # no room to read in (a short lease, no leg can start on it): the location checks still run, for the write suppression, inside 2 s (r4 adversary pass 2 A1: not 10, which ran
    # far past such a room); the content check then refuses with $gb.code before any content read. A location check still running then fails closed, typed $gb.code.
    $noRoom = $left -lt $script:GuardReadMinSec
    $bound = $(if ($noRoom) { 2 } else { $left + 0.5 })
    $prog = [hashtable]::Synchronized(@{ locationsDone = $false; item = 0; at = 'the start of the guard'; steps = [Collections.ArrayList]::Synchronized([Collections.ArrayList]::new()) })
    $vars = @{ guardedInputs = $script:guardedInputs; guardBudget = $gb; guardReadEndSec = $null; guardProgress = $prog; GuardReadMinSec = $script:GuardReadMinSec; guardDelaySeam = $script:guardDelaySeam; legPlanMode = $legPlanMode; AgentShare = $AgentShare
        stagedBuildProbe = $stagedBuildProbe; artifactProbe = $artifactProbe; RunDir = $RunDir; Venue = $Venue; ClaimDir = $ClaimDir; here = $here; ClaimDirPath = $script:ClaimDirPath
        RunDirOutputLeafPatterns = $script:RunDirOutputLeafPatterns; RunDirOutputDirs = $script:RunDirOutputDirs; ClaimDirOutputLeafPatterns = $script:ClaimDirOutputLeafPatterns; ClaimDirOutputDirs = $script:ClaimDirOutputDirs
        SheetCopyDirPath = $script:SheetCopyDirPath; SheetCopyDirOutputLeafPatterns = $script:SheetCopyDirOutputLeafPatterns
        DefaultStripDirPath = $script:DefaultStripDirPath; DefaultStripDirOutputLeafPatterns = $script:DefaultStripDirOutputLeafPatterns
        SheetZonesOnly = [bool]$script:SheetZonesOnly   # (VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2: the post-plan copy-folder check runs here too, its two zones alone)
        VenueLegSpecNativeType = $script:VenueLegSpecNativeType }   # (r10 pass 17 A5: the spec reader of THIS checkout's source, never one that merely holds the name)
    $ps = $null; $abandoned = $false
    try {
        $iss = [initialsessionstate]::CreateDefault()
        foreach ($n in $script:GuardWorkerFunctions) { $iss.Commands.Add([Management.Automation.Runspaces.SessionStateFunctionEntry]::new($n, (Get-Item -LiteralPath "function:$n").Definition)) }
        $ps = [powershell]::Create($iss)
        [void]$ps.AddScript($script:GuardWorker.ToString())
        [void]$ps.AddArgument(@{ chainModule = (Join-Path $here 'VenueChain.psm1'); runnerModule = $(if ($legPlanMode) { Join-Path $here 'DualVenueRunner.psm1' } else { '' }); preflightModule = $(if ($legPlanMode) { Join-Path $here 'VenueLegSpecPreflight.psm1' } else { '' }); vars = $vars })
        # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2 (pass 5 A2): a budget with an absolute end (endUtc: the post-plan copy-folder check's, -DeadlineUtc less its reserve and
        # grace) starts no worker once that end has passed (a caller stalled between its room read and here), and its wait never runs past it plus the grace
        $endUtc = $(if ($gb.PSObject.Properties['endUtc'] -and $null -ne $gb.endUtc) { [DateTime]$gb.endUtc } else { $null })
        if ($null -ne $endUtc -and [DateTime]::UtcNow -ge $endUtc) {
            return [pscustomobject]@{ kind = 'output'; input = 'plan'; item = 0; code = 'OUTPUT_ZONE_UNRESOLVED'; path = ''; locationUnknown = $true
                why = "the inputs could not be checked: $($gb.what) had reached its end ($($endUtc.ToString('o'))) before its worker could start, so no listing was started; nothing was claimed" }
        }
        # r3 (pass 7 A5): a budget with an absolute end never takes the legacy 2 s no-room window, and starts no worker under $script:GuardReadMinSec of room left NOW (a caller
        # stalled after its budget clock started can reach here under the floor its admission checked)
        if ($null -ne $endUtc -and ($noRoom -or ($gb.sec - $gb.clock.Elapsed.TotalSeconds) -lt $script:GuardReadMinSec)) {
            return [pscustomobject]@{ kind = 'output'; input = 'plan'; item = 0; code = 'OUTPUT_ZONE_UNRESOLVED'; path = ''; locationUnknown = $true
                why = "the inputs could not be checked: $($gb.what) had under the $($script:GuardReadMinSec) s a listing starts with left when its worker was to start, so no listing was started; nothing was claimed" }
        }
        # r4 (hosted CI on a2b7122d): the end of the worker's read window on the budget's clock, read by Test-GuardAskRoom and Get-GuardEndHit (no read starts past it): with no
        # room, NOW plus the 2 s window (so never later than this thread's own 2 s cutoff, whose clock starts after BeginInvoke); otherwise the budget's sec. The worker reads
        # $A.vars when it runs, so this value, set after AddArgument and before BeginInvoke, is the one it sees.
        # r4 (pass 8 A3): and on the ABSOLUTE clock: a caller stalled before New-GuardBudget started its Stopwatch reaches here with the relative floor met and under
        # $script:GuardReadMinSec left before endUtc; no worker starts then either
        if ($null -ne $endUtc -and ($endUtc - (Get-GuardUtcNow)).TotalSeconds -lt $script:GuardReadMinSec) {
            return [pscustomobject]@{ kind = 'output'; input = 'plan'; item = 0; code = 'OUTPUT_ZONE_UNRESOLVED'; path = ''; locationUnknown = $true
                why = "the inputs could not be checked: $($gb.what) had under the $($script:GuardReadMinSec) s a listing starts with left before its absolute end ($($endUtc.ToString('o'))) when its worker was to start, so no listing was started; nothing was claimed" }
        }
        $vars['guardReadEndSec'] = $(if ($noRoom) { $gb.clock.Elapsed.TotalSeconds + [double]$bound } else { [double]$gb.sec })
        # r5 (pass 9 A6): the LAST statement before the launch samples BOTH clocks again, after every other check: a caller suspended after the relative floor above (or after
        # the absolute one) reaches here with under $script:GuardReadMinSec left on either clock, and no worker starts then
        # r6 (pass 10 A2): the UTC read FIRST and the budget's clock LAST (read again after the UTC read), so a caller suspended while the UTC read ran is seen on the budget's
        # clock (it had been read before the UTC call, and a 3.1 s stall there launched at 121 s of 120)
        # r7 (pass 12 A5): the UTC read is bracketed by two reads of the budget's clock; the UTC room is charged the time seen to pass between them, so a pause on either side
        # of the UTC read is spent from BOTH ends (a stale UTC sample launched a worker 0.1 s past the absolute end)
        $launchC1 = $gb.clock.Elapsed.TotalSeconds
        $launchUtcLeft = [double]::PositiveInfinity
        $launchC3 = $launchC1
        if ($null -ne $endUtc) {
            # r9 (adversary pass 15 A1 = pass 16 A2 sibling :1440): as Test-GuardAskRoom, TWO bracketed UTC reads (C1 U1 C2 U2 C3) and the smaller of the two upper bounds on UTC
            # at C3: one pause anywhere is charged once (r8's 1 ms re-sample threshold still charged a pause under it twice: 2.0004 s of room read as 1.9996 s); and a raw sample
            # at or past the end is the end, whatever the other sample says (pass 16 A5 sibling :1437: a UTC clock stepped back never hides an expiry a sample showed)
            $launchU1 = Get-GuardUtcNow
            $launchC2 = $gb.clock.Elapsed.TotalSeconds
            $launchU2 = Get-GuardUtcNow
            $launchC3 = $gb.clock.Elapsed.TotalSeconds
            $launchB1 = $launchU1.AddSeconds([Math]::Max(0.0, $launchC3 - $launchC1)); $launchB2 = $launchU2.AddSeconds([Math]::Max(0.0, $launchC3 - $launchC2))
            $launchAt = $(if ($launchB1 -le $launchB2) { $launchB1 } else { $launchB2 })
            foreach ($u in @($launchU1, $launchU2)) { if ($u -gt $launchAt) { $launchAt = $u } }
            $launchUtcLeft = ($endUtc - $launchAt).TotalSeconds
        }
        $launchRelLeft = $gb.sec - $launchC3
        if ($null -ne $endUtc -and ($launchRelLeft -lt $script:GuardReadMinSec -or $launchUtcLeft -lt $script:GuardReadMinSec)) {
            return [pscustomobject]@{ kind = 'output'; input = 'plan'; item = 0; code = 'OUTPUT_ZONE_UNRESOLVED'; path = ''; locationUnknown = $true
                why = "the inputs could not be checked: $($gb.what) had under the $($script:GuardReadMinSec) s a listing starts with left on its own clock or before its absolute end ($($endUtc.ToString('o'))) at its worker's launch, so no listing was started; nothing was claimed" }
        }
        $async = $ps.BeginInvoke()
        # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r2 (adversary A4): the wait is what is left of the budget NOW, on its own clock, plus the 0.5 s grace: the worker's setup above
        # (its session state, its runspace) is spent from the budget, never added after it ($bound, sampled before the setup, stays the no-room window's 2 s)
        # r4 (pass 8 A2): ONE sample of the budget's clock; the wait and its cutoff ON THE BUDGET'S CLOCK ($waitCutSec) both count from it, so a stall of this thread before
        # $waitClock starts below is spent from the budget, never added after it (the answer is refused past the cutoff, after the $done line)
        # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r7 (pass 11 A4): the remaining wait and its cutoff both come from this ONE sample of the budget's clock (a second read
        # shortened the cutoff). VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1 (pass 18 A5): no UTC sample is taken here any more (see the cutoff below).
        $waitAtSec = $gb.clock.Elapsed.TotalSeconds
        # r6 (pass 10 A1): the grace is inside the clamp: a caller paused past the budget got a fresh 0.5 s after the clamp to 0 (a 122.5 s cutoff for a 120 s budget). The
        # cutoff ($waitAtSec plus this) is now exactly max($waitAtSec, sec + 0.5), never later than the budget's end plus its grace and never earlier while the budget has room.
        $waitSec = $(if ($noRoom) { $bound } else { [Math]::Max(0.0, $gb.sec + 0.5 - $waitAtSec) })
        # VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1 (adversary pass 18 A5 = pass 19 A2 = pass 20 A3): the absolute end is NOT folded into this relative wait any more. One UTC
        # sample (here, before the first slice) made the room it read a permanent cutoff on the budget's monotonic clock, so a sample a corrected clock had put 0.1 s before
        # the end abandoned a worker that answered inside both real cutoffs. The absolute end plus the grace is judged on FRESH UTC reads only: each slice
        # (Get-GuardWaitSliceSec, which grants a caller already past it no wait at all, r3 pass 6 A2) and the acceptance bracket below
        $waitCutSec = $waitAtSec + [double]$waitSec   # (r4 pass 8 A2)
        # r3 (pass 6 A2): the wait is SLICED (Get-GuardWaitSliceSec, at most 0.1 s), each slice sized from a fresh UTC read, so a UTC clock that moves past the absolute end while
        # the guard waits ends the wait within one slice (one relative WaitOne never looked); and an answer is taken only while UTC is not past the end plus the grace (re-checked
        # before it is used, as VenueChain.psm1's absolute wait does): a late answer is given up on like a stalled one
        $waitClock = [Diagnostics.Stopwatch]::StartNew()
        # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r9 (adversary pass 16 A5): a cutoff the wait OBSERVED (a slice of 0: the relative wait, the budget's cutoff or the absolute end
        # plus the grace seen spent) is final: the worker's answer is never taken after it, even when it completes and a fresh UTC sample (a clock stepped back) reads earlier
        $waitCutSeen = $false
        while (-not $async.IsCompleted) {
            # VENUE-CHAIN-SHEET-STRIP-OPEN-INTRODUCED-1 r1 (adversary pass 20 A3): the slice's UTC read is bracketed by the budget's clock as the ask and the acceptance are
            # (C1 U1 C2 U2 C3: the smaller upper bound on UTC at C3, never below a raw sample), and both cutoffs are judged at C3, the LAST read: a pause after the UTC read
            # started a 10 ms slice 50 ms past the absolute end plus the grace
            $sliceAt = $null; $sliceC3 = $gb.clock.Elapsed.TotalSeconds
            if ($null -ne $endUtc) {
                $sliceC1 = $sliceC3; $sliceU1 = Get-GuardUtcNow; $sliceC2 = $gb.clock.Elapsed.TotalSeconds; $sliceU2 = Get-GuardUtcNow; $sliceC3 = $gb.clock.Elapsed.TotalSeconds
                $sliceB1 = $sliceU1.AddSeconds([Math]::Max(0.0, $sliceC3 - $sliceC1)); $sliceB2 = $sliceU2.AddSeconds([Math]::Max(0.0, $sliceC3 - $sliceC2))
                $sliceAt = $(if ($sliceB1 -le $sliceB2) { $sliceB1 } else { $sliceB2 })
                foreach ($u in @($sliceU1, $sliceU2)) { if ($u -gt $sliceAt) { $sliceAt = $u } }
            } else { $sliceAt = Get-GuardUtcNow }
            $waitSecSlice = Get-GuardWaitSliceSec $waitSec $waitClock.Elapsed.TotalSeconds $endUtc $sliceAt ($waitCutSec - $sliceC3)   # (r5 pass 9 A1)
            if ($waitSecSlice -le 0) { $waitCutSeen = $true; break }
            [void]$async.AsyncWaitHandle.WaitOne([TimeSpan]::FromSeconds($waitSecSlice))
        }
        # (r3 pass 7 A3: and only inside the RELATIVE wait too: a thread descheduled past it that wakes to a completed worker, or a worker that completed between the last slice and
        # here, is past its cutoff all the same)
        # r9 (adversary pass 17 A4): the acceptance read UTC and THEN the budget's clock, so a caller suspended between them took an answer past the absolute cutoff on a UTC
        # sample inside it. It brackets two UTC reads with the budget's clock now (C1 U1 C2 U2 C3, as Test-GuardAskRoom): the smaller upper bound on UTC at C3 (never below
        # a raw sample) must be inside the end plus the grace, and C3, the LAST read, inside the cutoff on the budget's clock (r4 pass 8 A2)
        $done = -not $waitCutSeen -and $async.IsCompleted -and $waitClock.Elapsed.TotalSeconds -le $waitSec
        $doneC1 = $gb.clock.Elapsed.TotalSeconds
        if ($done -and $null -ne $endUtc) {
            $doneU1 = Get-GuardUtcNow; $doneC2 = $gb.clock.Elapsed.TotalSeconds; $doneU2 = Get-GuardUtcNow; $doneC3 = $gb.clock.Elapsed.TotalSeconds
            $doneB1 = $doneU1.AddSeconds([Math]::Max(0.0, $doneC3 - $doneC1)); $doneB2 = $doneU2.AddSeconds([Math]::Max(0.0, $doneC3 - $doneC2))
            $doneAt = $(if ($doneB1 -le $doneB2) { $doneB1 } else { $doneB2 })
            foreach ($u in @($doneU1, $doneU2)) { if ($u -gt $doneAt) { $doneAt = $u } }
            if ($doneAt -gt $endUtc.AddSeconds(0.5)) { $done = $false }
            $doneC1 = $doneC3
        }
        if ($done -and $null -ne $waitCutSec -and $doneC1 -gt $waitCutSec) { $done = $false }
        if (-not $done) {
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
            $fpNative = Get-PhysicalPath -NativeType   # r10 (pass 17 A5): this source's type, never a stale one of the same name
            $walkClock = [Diagnostics.Stopwatch]::StartNew()
            $walk = $fpNative::StartWalk($tempFull, $ancestors.ToArray(), $tempSeam[0], $tempSeam[1])
            $d = $script:guardDelaySeam
            $seamMs = $(if ($null -ne $d -and $d.read -ceq 'rundir' -and $d.guard -ceq $script:lastGuardSeam) { $d.ms } else { 0 })
            $ph = $null; $ik = $null
            # r7 (sol r6 B2 = adversary r6 A1): a re-read that does not answer (or fails) leaves where -RunDir IS NOW unknown. Never the preflight's location in its place: a
            # junction re-pointed at TEMP since then had the redirect made inside the current -RunDir while the run said it wrote nothing more there. The redirect fails closed.
            if (-not $fpNative::LocateWithin([IO.Path]::GetFullPath($RunDir), $seamMs, 2000, [ref]$ph, [ref]$ik)) {
                throw "-RunDir ($RunDir) did not answer within 2 s once the guard gave up on a location: where it is now is unknown, so TEMP is not known to be outside it"
            }
            $runLoc = [pscustomobject]@{ physical = $ph; idKey = $ik }
            Assert-TempOutsideRunDir $runLoc.physical $tempFull $tempDir
            $walked = $null; $walkError = $null
            if (-not $fpNative::Finish($walk, [int](2000 - $walkClock.ElapsedMilliseconds), [ref]$walked, [ref]$walkError)) {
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
    [pscustomobject]@{ clock = [Diagnostics.Stopwatch]::StartNew(); sec = $Sec; what = $What; code = $Code; contentOff = $ContentOff; seam = $Seam; artifactsOff = $ArtifactsOff }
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
            # r5 (pass 9 A2 sibling): the spec read starts inside the guard's read window too (its absolute end included), or not at all: no answer, as a read past its bound
            if (-not (Test-GuardAskRoom 0)) { $noAnswerHit.readAbandoned = $false; return $noAnswerHit }
            if ($legPlanMode) {
                # r20 (hosted CI on 41f4ffd9, test_r12_a2b_a_leg_spec_the_leg_would_throw_on_after_the_wait_is_refused_before_the_lease): master's typed refusals come FIRST, so a spec
                # changed in the wait into one the leg would throw on is LEG_SPEC_INVALID (or BAD_BACKEND) as on master; only a spec that is still runnable but is not the judged bytes
                # is SPEC_CHANGED_AFTER_PREFLIGHT. Both come from ONE bounded read (Get-LegSpecRefusal answers '' with the sha256 of the bytes it judged), so no second read can differ.
                $sr = @(Get-LegSpecRefusal $g.path $g.backend $specBound)
                if ([string]$sr[0] -ceq 'SPEC_READ_TIMEOUT') { return $noAnswerHit }
                if ($sr[0]) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = [string]$sr[0]; why = [string]$sr[1] } }
                if ($g.specSha256 -and [string]$sr[2] -cne [string]$g.specSha256) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SPEC_CHANGED_AFTER_PREFLIGHT'; why = "the leg spec $($g.path) changed after the export budget preflight judged it (sha256 $($sr[2]), judged $($g.specSha256)); no lease is spent on bytes the budget did not judge" } }
                # r6 (pass 9 A5 sibling): byte-identical bytes from ANOTHER file are not the accepted file's (the census protects the accepted identity, not this one)
                if ($g.accepted -and [string]$sr[3] -and [string]$sr[3] -cne [string]$g.accepted.key) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SPEC_CHANGED_AFTER_PREFLIGHT'; why = "the leg spec $($g.path) was read through file identity $($sr[3]), not the accepted $($g.accepted.key): another file now sits at its path; no lease is spent on a file the checks did not judge" } }
            } elseif ($g.specSha256) {
                $specRead = Read-SpecBytesWithin $g.path $specBound
                if ($specRead.state -ceq 'TIMEOUT') { return $noAnswerHit }
                if ($specRead.state -cne 'OK') { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SPEC_READ_FAILED'; why = "the leg spec $($g.path) could not be read again after the preflight ($($specRead.error -replace '\s+', ' ')), so its bytes cannot be compared with the ones the export budget judged; no leg runs on it" } }
                $nowSha = Get-BytesSha256 $specRead.bytes
                if ($nowSha -cne [string]$g.specSha256) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SPEC_CHANGED_AFTER_PREFLIGHT'; why = "the leg spec $($g.path) changed after the export budget preflight judged it (sha256 $nowSha, judged $($g.specSha256)); no lease is spent on bytes the budget did not judge" } }
                if ($g.accepted -and $specRead.identity -and [string]$specRead.identity -cne [string]$g.accepted.key) { return [pscustomobject]@{ kind = 'content'; item = $g.item; code = 'SPEC_CHANGED_AFTER_PREFLIGHT'; why = "the leg spec $($g.path) was read through file identity $($specRead.identity), not the accepted $($g.accepted.key): another file now sits at its path; no lease is spent on a file the checks did not judge" } }   # r6 (pass 9 A5 sibling)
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
            $st = Get-VenueStagedBuildManifest -AgentShare $AgentShare -SourceCommit $g.commit -TimeoutSec $share -VerifyArtifacts:$verifyArtifacts -ArtifactMinSec $script:GuardReadMinSec -ProbeScript $stagedBuildProbe -ArtifactProbeScript $artifactProbe -CallBudgetClock $shareClock0 -CallBudgetEndSec $shareEndSec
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
    $legId = try { $specRead = Read-SpecBytesWithin $Path (Get-SpecReadBoundSec); Add-JudgedInputId $Path $specRead.identity; if ($specRead.state -cne 'OK') { '' } else { [string](([IO.StreamReader]::new([IO.MemoryStream]::new([byte[]]$specRead.bytes), $true).ReadToEnd() | ConvertFrom-Json).legId) } } catch { '' }
    # \z, not $: '$' also matches before a final LF, which would ride into the leg name and then into file names (sol r3 A3)
    if ($legId -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,80}\z') { $legId = [IO.Path]::GetFileNameWithoutExtension($Path) }
    $legId
}

function Get-SpecReadBoundSec {
    # r19 (sol r18 B2 = pass20-A2): the longest a spec read may take now: what is left before -DeadlineUtc less the refusal's reserve, under the preflight child's own cap (120 s). A guard
    # worker (no -DeadlineUtc in its scope) has the cap: the worker is itself given up on at its guard budget, and its callers pass that budget's remainder instead.
    $dl = Get-Variable -Name deadline -ValueOnly -ErrorAction Ignore
    $cap = 120.0
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r9 (adversary pass 17 A3): which limit set THIS bound is recorded, so a caller tells a deadline-bounded timeout from a cap one by
    # the bound the read had, never by a wall-clock re-read after it (a UTC clock stepped back during the read made a deadline-bounded timeout a usage refusal)
    $script:SpecReadBoundByDeadline = $false
    if ($dl -isnot [datetime]) { return $cap }
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r10 (adversary pass 18 A1): ONE UTC sample sets both the bound and which limit set it. Two samples (one for the flag, one for the
    # bound) disagreed across the 122 s point: 122.25 s left at the first and 121.75 s at the second recorded "cap" for a 119.75 s deadline-bound read, and its timeout
    # became a usage refusal
    $room = ($dl - [DateTime]::UtcNow).TotalSeconds - 2.0
    $script:SpecReadBoundByDeadline = $room -lt $cap
    # adversary pass 22 A1 (on d8ad4c8d): no floor. A 1 s floor let a read that started with 0.25 s left end 0.75 s past the deadline; a room under the reserve is a bound of 0, and
    # Read-SpecBytesWithin starts no read on it (TIMEOUT at once), so every caller's typed refusal lands before -DeadlineUtc
    # r20 (hosted CI on 41f4ffd9, test_artifact_preflight_r10_no_dual_venue_math_min_or_max_rounds_a_double_through_an_integer_first_operand): the first operand is a double in its own text
    [Math]::Min([double]$cap, $room)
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
    $fpNative = try { Get-PhysicalPath -NativeType } catch { $null }   # r10 (pass 17 A5): this source's type, never a stale one of the same name
    if ($null -eq $fpNative) { return $digestFull }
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
        $located = try { $fpNative::LocateWithin($digestFull, $keyDelayMs, $waitMs, [ref]$ph, [ref]$ik) } catch { $false }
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
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r10 (adversary pass 17 A5): the reader is the type the preflight module beside VenueChain.psm1 compiled from ITS source (its
    # Get-VenueLegSpecNativeType), handed in as $script:VenueLegSpecNativeType (the batch sets it at import; Invoke-InputGuard passes it to the claim-guard worker), never
    # whatever type holds the name VenueLegSpecNative: one an older checkout loaded first has no nine-argument ReadWithin, and the read threw on the missing overload
    $vlsNative = $script:VenueLegSpecNativeType
    if ($vlsNative -isnot [type]) {
        # a body lifted alone (a worker, an offline probe): the module beside VenueChain.psm1 when VenueChain is loaded (imported here when it is not yet), else the
        # preflight module the caller imported itself
        $vlsChain = @(Get-Module VenueChain) | Select-Object -First 1
        $vlsMod = $(if ($null -ne $vlsChain) { [IO.Path]::GetFullPath((Join-Path $vlsChain.ModuleBase 'VenueLegSpecPreflight.psm1')) } else { '' })
        $vlsLoaded = @(Get-Module -All -Name VenueLegSpecPreflight | Where-Object { $_.ExportedFunctions.ContainsKey('Get-VenueLegSpecNativeType') -and (-not $vlsMod -or ($_.Path -and [string]::Equals([IO.Path]::GetFullPath($_.Path), $vlsMod, [StringComparison]::OrdinalIgnoreCase))) }) | Select-Object -First 1
        if ($null -eq $vlsLoaded -and $vlsMod) { $vlsLoaded = Import-Module $vlsMod -DisableNameChecking -Global -PassThru }
        if ($null -ne $vlsLoaded) { $vlsNative = & $vlsLoaded { Get-VenueLegSpecNativeType } }
    }
    # (r7, adversary c329548b A10 sibling: a NaN bound is no room at all, 0 ms and TIMEOUT, never an [int] cast that throws; inline, because this body travels alone to the worker)
    if ([double]::IsNaN($BoundSec)) { $BoundSec = 0.0 }
    $ms = [int][Math]::Floor([Math]::Max(0.0, [Math]::Min(3600.0, $BoundSec)) * 1000.0)
    $b = $null; $e = $null
    $full = try { [IO.Path]::GetFullPath($Path) } catch { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = ($_.Exception.Message -replace '\s+', ' ') } }
    # (r1 adversary A8 sibling: the run's -DeadlineUtc, when this scope has one, is the absolute end: no read starts at or after it and no answer is taken after it; a guard worker,
    # which has no deadline in scope, keeps its budget's relative bound)
    $notAfterTicks = $(if ($script:deadline -is [datetime]) { [long]$script:deadline.ToUniversalTime().Ticks } else { [long]0 })
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r7 (pass 10 A8): under a guard budget (a claim or open guard's worker, which has no -DeadlineUtc in scope) the read ALSO gets an absolute
    # end: the end of the guard's read window, turned into a UTC instant from a UTC sample taken FIRST and the budget's clock read LAST, and its absolute endUtc when it has one.
    # A relative bound alone restarted on the native pool thread, so a caller paused after sizing it (or a pool callback that ran late) opened the spec past the window.
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r8 (pass 12 A4, pass 13 A2): the window's end goes over ON THE BUDGET'S OWN CLOCK (its Stopwatch and the end on it), never as a
    # UTC instant: r7 projected it from a UTC sample and a budget-clock sample, so a wall-clock step moved it (back: a read opened past the window; forward: a healthy spec
    # was TIMEOUT with most of the budget left) and a pause between the two samples manufactured an earlier end (a ready spec refused SHARE_UNREACHABLE). No wall-clock read
    # sits between two monotonic clocks now. endUtc, a real wall-clock end (-DeadlineUtc less its reserve), stays an absolute end, read fresh by the native bound.
    $rgb = $script:guardBudget
    $rClock = $null; $rEndSec = [double]0.0
    if ($null -ne $rgb) {
        $rEndSec = $(if ($null -ne $script:guardReadEndSec) { [double]$script:guardReadEndSec } else { [double]$rgb.sec })
        $rClock = $rgb.clock -as [Diagnostics.Stopwatch]
        # (a budget clock that is no Stopwatch, an offline probe's fake: its room NOW, sampled once, on a fresh Stopwatch; New-GuardBudget's clock is always a Stopwatch)
        if ($null -eq $rClock) { $rEndSec = $rEndSec - [double]$rgb.clock.Elapsed.TotalSeconds; $rClock = [Diagnostics.Stopwatch]::StartNew() }
        if ($rgb.PSObject.Properties['endUtc'] -and $null -ne $rgb.endUtc) {
            $rTicks = [Math]::Max([long]1, [long]([DateTime]$rgb.endUtc).ToUniversalTime().Ticks)   # (an end at or before tick 0 is past, never "no end")
            $notAfterTicks = $(if ($notAfterTicks -gt 0) { [Math]::Min([long]$notAfterTicks, [long]$rTicks) } else { [long]$rTicks })
        }
    }
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r6 (pass 9 A5): and the file identity of the very handle the bytes were read through ('' off Windows), so a caller records the file it
    # JUDGED (Add-JudgedInputId), never one sampled by another open before or after the read
    $id = $null
    $rc = $vlsNative::ReadWithin($full, $DelayMs, $ms, $notAfterTicks, $rClock, $rEndSec, [ref]$b, [ref]$e, [ref]$id)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT')[$rc]; bytes = $b; error = $e; identity = [string]$id }
}

function Add-JudgedInputId([string]$Path, [string]$Identity) {
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r6 (pass 9 A5): every distinct file identity a judging read answered for an input, under the path AS SPELLED (ordinal, as
    # $script:FirstSeenInputIds). The acceptance refuses reads that disagree and a judged identity that is not the accepted one. No table (a guard worker, a body lifted alone),
    # no path or no identity (off Windows) records nothing.
    if ($script:JudgedInputIds -isnot [hashtable] -or -not $Path -or -not $Identity) { return }
    if (-not $script:JudgedInputIds.ContainsKey($Path)) { $script:JudgedInputIds[$Path] = [System.Collections.Generic.List[string]]::new() }
    if (-not $script:JudgedInputIds[$Path].Contains($Identity)) { $script:JudgedInputIds[$Path].Add($Identity) }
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
    Add-JudgedInputId $Path $specRead.identity   # r6 (pass 9 A5): the file these bytes came from
    if ($specRead.state -ceq 'TIMEOUT') { return 'SPEC_READ_TIMEOUT',"'$Path' cannot be run: the leg spec could not be read within the time left before -DeadlineUtc (or the guard's budget); no claim or lease is taken on it" }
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
    # (r6, pass 9 A5 sibling: and the identity of the file these bytes came from, so the content guard knows the bytes it compared are the accepted file's)
    return '', '', [string]$rf.sha256, [string]$specRead.identity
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
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r10 (adversary pass 17 A3 sibling): whether THIS call's EXPORT_BUDGET_PREFLIGHT_TIMEOUT came from the spec read (whose bound's source
    # Get-SpecReadBoundSec records in $script:SpecReadBoundByDeadline), so the -LegSet caller routes a deadline-bounded read by that bound, never by the wall clock after it
    $script:ExportBudgetSpecReadTimedOut = $false
    try {
        if ($ExportBudgetSpecReadFault) { throw [IO.IOException]::new("EXPORT_BUDGET_SPEC_READ_FAULT seam: the process cannot access the file '$Path' because it is being used by another process") }
        $readBound = Get-SpecReadBoundSec
        $specRead = Read-SpecBytesWithin $Path $readBound ($ExportBudgetSpecReadDelaySec * 1000)
        Add-JudgedInputId $Path $specRead.identity   # r6 (pass 9 A5): the file the budget judged
        if ($specRead.state -ceq 'TIMEOUT') { $script:ExportBudgetSpecReadTimedOut = $true; return 'EXPORT_BUDGET_PREFLIGHT_TIMEOUT', "'$Path' cannot be run: the export budget preflight's read of the leg spec did not answer within $([Math]::Round([Math]::Max(0.0, $readBound), 1)) s (the time left before -DeadlineUtc, less 2 s, under a 120 s cap), so its job budget is unchecked; no claim or lease is taken on it" }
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
    $script:SpecJudgedText[$digestKey] = [Text.Encoding]::UTF8.GetString($specBytes)   # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1: the sheet/strip names come from these bytes (the leg runs no other)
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
    Add-JudgedInputId $Path $specRead.identity   # r6 (pass 9 A5): the file the shape check judged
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
        Add-JudgedInputId $planPath $planRead.identity   # r6 (pass 9 A5): the plan file these bytes came from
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
            if ($be -notin @('cuda', 'cpu')) { Stop-PlanRefused 'BAD_BACKEND' $n "backend '$be' is not cuda or cpu" }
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
        $builds = [ordered]@{}
        foreach ($it in $items) {
            if (-not $builds.Contains($it.sourceCommit)) { $builds[$it.sourceCommit] = Get-VenueStagedBuildManifest -AgentShare $AgentShare -SourceCommit $it.sourceCommit -ProbeScript $stagedBuildProbe -ArtifactProbeScript $artifactProbe -TimeoutSec 30 -VerifyArtifacts -ArtifactTimeoutSec 300 }
            $st = $builds[$it.sourceCommit]
            $short = $it.sourceCommit.Substring(0, 12)
            # #705 r14 (adversary r14 pass 2 A1): a manifest that WAS read, whose cached artifacts could not be hashed (artifactsUnhashed: a locked or stalled artifact), is refused only
            # after the manifest's own run-output guard below, so a manifest that is batch.log is never appended to by that refusal's log line (the order master had before the hash)
            if ($st.state -ceq 'UNREACHABLE' -and -not $st.artifactsUnhashed) { Stop-PlanRefused 'SHARE_UNREACHABLE' $it.item "the staged build manifest for $short could not be read at $($st.path): $($st.error)" }
            if ($st.state -cne 'STAGED' -and -not $st.artifactsUnhashed) { Stop-PlanRefused 'BUILD_NOT_STAGED' $it.item "no staged build manifest for $short at $($st.path); the runner stages and builds nothing" }
            # r12 (adversary r12 A1): the manifest is an input the legs read, so it gets the guard the plan and the specs get: a hard link or a link that makes it one of the files this run writes
            # (leg-plan.json, a batch receipt, ...) would have it overwritten after the lease opened. r16 (adversary r16 A1): BEFORE its digest and content refusals, as the specs' guard
            # comes before theirs: a manifest that is batch.log was appended to by the BUILD_MANIFEST_MISMATCH refusal's own log line.
            $outputRefusal = Get-RunDirOutputRefusal $st.path
            if ($outputRefusal) { Stop-PlanRefused (Get-OutputRefusalCode 'BUILD_MANIFEST_IS_RUN_OUTPUT') $it.item "the staged build manifest for $short $outputRefusal" }
            if ($st.artifactsUnhashed) { Stop-PlanRefused 'SHARE_UNREACHABLE' $it.item "the staged build manifest for $short could not be read at $($st.path): $($st.error)" }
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
    # (r6 pass 10 A5: the planner's reads stop at -DeadlineUtc) r8 (adversary pass 14 A3): and the planner's DVE_LEGSET_DEADLINE is the deadline's, exit 3 (DEADLINE before
    # every leg ran, as the chain routes it), never a usage refusal (exit 2)
    $sp = try { Get-DvLegSetPlan -LegSetPath (Join-Path $here "legsets\$LegSet.json") -Repeats $Repeats -Backend $(if ($Backend) { $Backend } else { '' }) -NotAfterUtc $deadline }
    catch { if ([string]$_.Exception.Message -clike 'DVE_LEGSET_DEADLINE *') { Stop-PlanDeadline $_.Exception.Message }; Stop-Usage $_.Exception.Message }
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r9 (adversary pass 16 A4): a plan this route RECEIVES at or past -DeadlineUtc is the deadline's (exit 3), however complete
    if ($deadline -is [datetime] -and [DateTime]::UtcNow -ge $deadline) { Stop-PlanDeadline "DVE_LEGSET_DEADLINE the leg-set plan for '$LegSet' answered at or past the run's deadline ($($deadline.ToString('o'))); nothing was claimed" }
    foreach ($e in $sp.plan) {
        Add-JudgedInputId ([string]$e.specPath) ([string]$e.specIdentity)   # r6 (pass 9 A5): the file the leg-set planner judged (its own read's handle)
        $shapeRefusal = Get-ScalarLegShapeRefusal ([string]$e.specPath) ([string]$e.backend)   # (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the entry's own backend) CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r8 (adversary r8 A3): before the lease, as -LegPlan does
        # r9 (adversary pass 16 A4): a shape read the DEADLINE cut (no room past the 2 s refusal reserve: Get-SpecReadBoundSec) is the deadline's, exit 3, as the chain routes
        # it (only a read that used its whole cap with the deadline still beyond the reserve is the usage refusal SPEC_READ_TIMEOUT); it was exit 2 here
        # (r9 pass 17 A3: decided by the bound the read HAD, $script:SpecReadBoundByDeadline, not by the wall clock re-read after it; or by no room left now)
        $shapeBoundByDeadline = [bool]$script:SpecReadBoundByDeadline
        if ($shapeRefusal -clike 'SPEC_READ_TIMEOUT *' -and $deadline -is [datetime] -and ($shapeBoundByDeadline -or ($deadline - [DateTime]::UtcNow).TotalSeconds -le 2.0)) { Stop-PlanDeadline "DVE_LEGSET_DEADLINE the run's deadline cut the shape read of a planned leg: $shapeRefusal (planned_sha256=$($e.specSha256)); nothing was claimed" }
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
        # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r10 (adversary pass 17 A3 sibling): a budget SPEC READ the deadline cut is the deadline's, exit 3, as the shape read above:
        # decided by the bound that read had ($script:SpecReadBoundByDeadline), not by the wall clock re-read after it, or by no room left now. The budget child's own
        # timeouts keep their usage refusal (exit 2).
        if ($budgetRefusal[0] -ceq 'EXPORT_BUDGET_PREFLIGHT_TIMEOUT' -and $script:ExportBudgetSpecReadTimedOut -and $deadline -is [datetime] -and ([bool]$script:SpecReadBoundByDeadline -or ($deadline - [DateTime]::UtcNow).TotalSeconds -le 2.0)) { Stop-PlanDeadline "DVE_LEGSET_DEADLINE the run's deadline cut the export budget read of a planned leg: $($budgetRefusal[0]) $($budgetRefusal[1]) (planned_sha256=$($e.specSha256)); nothing was claimed" }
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
    # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r3 (pass 6 A4): the identity is sampled HERE, after the planning reads, so an input replaced in between by a byte-identical one-link copy
    # left the file its alias check saw (and the planning judged), still linked under a copy name the post-plan pass now lists, out of every later check. The identity its first
    # alias check saw (Get-RunDirOutputRefusal, $script:FirstSeenInputIds) must still be the one at its path, or the input is refused before any claim (fail closed).
    $seenKey = $(if ($script:FirstSeenInputIds -is [hashtable] -and $script:FirstSeenInputIds.ContainsKey([string]$g.path)) { $script:FirstSeenInputIds[[string]$g.path] } else { $null })
    if ($null -ne $seenKey -and [string]$seenKey -cne [string]$acc.key) {
        Stop-InputIsOutput ([pscustomobject]@{ kind = $g.kind; item = $g.item; why = "'$($g.path)' is no longer the file its alias check saw (file identity $seenKey then, $($acc.key) now): the file the checks judged may still sit under a name this run writes, so it is refused; nothing was claimed" })
    }
    # r6 (pass 9 A5): the first-seen record and the acceptance above are both sampled OUTSIDE the judging reads, so A at the path for the alias check, a byte-identical B
    # there for the shape and budget reads, then A put back compared A with A, and the census searched for A while B (the file judged) sat under a copy name. Every judging
    # read answered the identity of the handle it read through (Add-JudgedInputId): reads that disagree, or a judged file that is not the accepted one, are refused here, before
    # any claim; the census then searches for the identity that was judged. A spec or the plan with no judged identity on Windows (where every judging read answers one) is
    # refused too (fail closed). A staged build manifest is read by no judging spec read (its digest binds it), so it needs no record.
    if ($script:JudgedInputIds -is [hashtable] -and $g.kind -cne 'build') {
        $judged = @($(if ($script:JudgedInputIds.ContainsKey([string]$g.path)) { $script:JudgedInputIds[[string]$g.path] }))
        $judgedWhy = $null
        if ($judged.Count -gt 1) { $judgedWhy = "'$($g.path)' was judged through more than one file (file identities $($judged -join ', ')): the reads that judged it did not read the same file, so it is refused; nothing was claimed" }
        elseif ($judged.Count -eq 1 -and [string]$judged[0] -cne [string]$acc.key) { $judgedWhy = "'$($g.path)' is not the file its checks judged (file identity $($judged[0]) judged, $($acc.key) accepted): the judged file may sit under a name this run writes, so it is refused; nothing was claimed" }
        elseif ($judged.Count -eq 0 -and $IsWindows) { $judgedWhy = "'$($g.path)' has no file identity from the reads that judged it, so the file judged cannot be told from the one accepted; it is refused; nothing was claimed" }
        if ($judgedWhy) { Stop-InputIsOutput ([pscustomobject]@{ kind = $g.kind; item = $g.item; why = $judgedWhy }) }
    }
}
# VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1: the sheet/strip names this plan's legs can write, from each entry's JUDGED bytes (the leg's -ExpectSpecSha256 runs no other) and its backend;
# an entry with no judged text keeps the broad pattern (fail closed). Every input is then checked against them here, before any claim, as a -LegSet's always is.
$sheetStripLegs = @($plan | ForEach-Object { $k = Get-SpecDigestKey ([string]$_.spec); [pscustomobject]@{ specText = $(if ($script:SpecJudgedText.ContainsKey($k)) { [string]$script:SpecJudgedText[$k] } else { '' }); backend = [string]$_.backend
        commit = $(if ($legPlanMode) { [string]$_.sourceCommit } else { [string]$SourceCommit }) } })   # (r1 adversary pass 2 A3: the strip carries THIS leg's -SourceCommit)
if ($script:SheetCopyDirPath) { $sl = Get-VenueSheetStripLeafPattern -Legs $sheetStripLegs -Venues @($Venue) -SheetCopy; $script:SheetCopyDirOutputLeafPatterns = @($(if ($sl) { $sl })) }
# (r4 pass 8 A7: -SheetCopy:$false spelled out, so a caller's $PSDefaultParameterValues['Get-VenueSheetStripLeafPattern:SheetCopy'] never gives the default folder sheet names)
if ($script:DefaultStripDirPath) { $sl = Get-VenueSheetStripLeafPattern -Legs $sheetStripLegs -Venues @($Venue) -SheetCopy:$false;$script:DefaultStripDirOutputLeafPatterns = @($(if ($sl) { $sl })) }
# (r1 adversary A2: the scalar and -LegPlan forms re-run only the LOCATION check the preflight ran on each input, against the two sheet/strip zones alone, typed as the preflight types
# it: never Get-InputOutputRefusal's content re-read, which hashed a plan's staged artifacts a second time with no regard for -DeadlineUtc)
# r5 (pass 9 A3): a -LegSet takes this bounded pass too: its accepted-identity census (a listing of each copy folder) runs HERE, on the bounded worker inside the room before
# -DeadlineUtc, and the -LegSet's own inline re-check below runs with the census off ($script:AcceptedCensusOff), so no census listing of a copy folder runs unbounded on the caller
if ($script:SheetCopyDirOutputLeafPatterns.Count -gt 0 -or $script:DefaultStripDirOutputLeafPatterns.Count -gt 0) {
    # r2 (r1 adversary pass 3 A1, A3): the check runs on the claim guard's own bounded worker (Invoke-InputGuard: Get-InputOutputRefusal, locations only, contentOff), so a copy-zone
    # listing that stalls is given up on inside the room left before -DeadlineUtc (less $script:SheetZoneCheckReserveSec for the typed refusal, under a 120 s cap) and refused as
    # SHARE_UNREACHABLE, never waited for; and an input that did not open while it was listed (a save-as-rename's moment) is asked again, at most three times, as that guard asks,
    # never refused INPUT_UNREADABLE on the first miss. Under $script:GuardReadMinSec of room no listing starts: OUTPUT_ZONE_UNRESOLVED at once.
    $sheetZoneRoom = [Math]::Min([double]$script:SheetZoneCheckMaxSec, ($deadline - [DateTime]::UtcNow).TotalSeconds - $script:SheetZoneCheckReserveSec - $script:ClaimRetryGuardGraceSec)
    # (r2 adversary A4: and 1 s more, so the guard never takes its fixed 2 s no-room window, which is not cut to the budget, from a budget that shrank to under the floor
    # between this read and its own)
    if ($sheetZoneRoom -lt $script:GuardReadMinSec + 1) {
        Stop-InputIsOutput ([pscustomobject]@{ kind = 'output'; input = 'plan'; item = 0; code = 'OUTPUT_ZONE_UNRESOLVED'; path = ''; locationUnknown = $true
            why = "the inputs could not be checked against the sheet/strip copy folders: a $([Math]::Round([Math]::Max(0.0, $sheetZoneRoom), 2)) s budget was left before -DeadlineUtc (less $($script:SheetZoneCheckReserveSec) s and the $($script:ClaimRetryGuardGraceSec) s grace), under the $($script:GuardReadMinSec + 1) s a listing starts with; nothing was claimed" })
    }
    $script:SheetZonesOnly = $true
    $script:guardBudget = New-GuardBudget $sheetZoneRoom "the sheet/strip copy-folder check ($([Math]::Round($sheetZoneRoom, 1)) s, the room before -DeadlineUtc less $($script:SheetZoneCheckReserveSec) s, under a $($script:SheetZoneCheckMaxSec) s cap)" 'SHARE_UNREACHABLE' $true 'sheet' $true
    # (r2 pass 5 A2: and its absolute end, so a stall between the room read above and the worker's start is spent from the deadline, never added after it)
    $script:guardBudget | Add-Member -NotePropertyName endUtc -NotePropertyValue $deadline.AddSeconds(-($script:SheetZoneCheckReserveSec + $script:ClaimRetryGuardGraceSec))
    try { $sheetZoneHit = Invoke-InputGuard } finally { $script:guardBudget = $null; $script:SheetZonesOnly = $false }
    if ($sheetZoneHit) { Stop-InputIsOutput $sheetZoneHit }
}
if ($LegSet) { $script:AcceptedCensusOff = $true; $script:CopyZonesOff = $true; try { $hit = Get-InputOutputRefusal } finally { $script:AcceptedCensusOff = $false; $script:CopyZonesOff = $false }; if ($hit) { Stop-InputIsOutput $hit } }   # (r5 pass 9 A3: the census ran bounded above; r7 pass 12 A6: and so did the copy zones' location walk)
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

function Get-LeaseIdleEnd([string]$Token, [string]$LeaseId) {
    # LEASE-BATCH-IDLE-END-UNSEEN-1: the agent releases a parked batch lease after LeaseBatchIdleSec (300 s) with no job (ultra-magnus-agent.ps1 Update-LeaseBatchHold) and writes its
    # receipt line (endReason=idle) at once. A quiet probe that waits in Wait-VenueQuiet's queue gate submits no job for that long, so the lease can end under the wait while the runner
    # keeps counting its room. Read BY NAME (logs\lease-batch-<token>.jsonl). Returns the agent's record when this lease ended idle, else $null (absent, unreadable, ended another way:
    # an unreadable share is no evidence, and the leg's own admission still types a lost lease after it runs).
    if ([string]::IsNullOrWhiteSpace($LeaseId)) { return $null }
    $ar = Read-VenueLeaseBatchReceipt -AgentShare $AgentShare -Token $Token -LeaseId $LeaseId
    if ($ar.state -ceq 'FOUND' -and $ar.record.endReason -is [string] -and [string]::Equals([string]$ar.record.endReason, 'idle', [StringComparison]::Ordinal)) { return $ar.record }   # exact scalar only (adversary A2: a one-element array casts to 'idle')
    $null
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
    # the agent script's default; a key that is THERE but is not a whole number of seconds in 1..86400 (0, negative, too large, a string, a double, null) is INVALID: the running
    # agent's bound is then unknown, and the caller fails closed (AGENT_IDLE_BOUND_UNKNOWN), never the repo copy's default.
    # r5 (adversary r4 pass 3 A1): a leaseBatch that is not ONE object (an array whose own properties hold no idleSec) is INVALID too, never ABSENT (Get-AdmissionLeaseBatch).
    $present = $false; $v = $null
    if ($null -ne $LeaseBatch -and -not (Test-JsonObject $LeaseBatch)) { return [pscustomobject]@{ state = 'INVALID'; sec = $null; text = "leaseBatch $($LeaseBatch.GetType().Name)" } }
    if ($LeaseBatch -is [System.Collections.IDictionary]) { if ($LeaseBatch.Contains('idleSec')) { $present = $true; $v = $LeaseBatch['idleSec'] } }
    elseif ($null -ne $LeaseBatch -and $null -ne $LeaseBatch.PSObject.Properties['idleSec']) { $present = $true; $v = $LeaseBatch.idleSec }
    if (-not $present) { return [pscustomobject]@{ state = 'ABSENT'; sec = $null; text = 'absent' } }
    if (($v -is [int] -or $v -is [long]) -and $v -gt 0 -and $v -le 86400) { return [pscustomobject]@{ state = 'VALID'; sec = [int]$v; text = [string]$v } }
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
    $what = "the agent released lease $($B.leaseId) as idle (endedUtc=$($Ie.endedUtc) heldSec=$($Ie.heldSec) why=$($Ie.why)) $DetailTail"
    $B.endReason = 'LEASE_IDLE_ENDED'
    $B.endDetail = $(if ($AppendDetail -and $B.endDetail) { "$($B.endDetail); $what" } else { $what })
    LogBest "LEASE_IDLE_ENDED batch=$($B.batch) leg=$LegName lease=$($B.leaseId) endedUtc=$($Ie.endedUtc) heldSec=$($Ie.heldSec) ($LogWhy)"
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
$script:guardReadEndSec = $null   # VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 r4: set only in a guard worker (Invoke-InputGuard's vars); on this thread Test-GuardAskRoom uses the budget's sec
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
        $openHit = Test-OpenOutputAlias
        $script:guardBudget = $null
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
            if ($null -eq $batchIdleSec) {
                $b.endReason = 'AGENT_IDLE_BOUND_UNKNOWN'
                $b.endDetail = $(if ($pubIdle.state -ceq 'INVALID') { "the agent published admission.leaseBatch.idleSec=$($pubIdle.text), not a whole number of seconds in 1..86400: its idle bound is unknown, so no probe or leg runs on lease $($b.leaseId)" }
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
                $ie = Get-LeaseIdleEnd $token ([string]$b.leaseId)
                if ($null -ne $ie) {
                    # r2 (adversary r2 A2, opus r1 H1): the agent's instant by what ConvertFrom-Json handed back, never through [string] (that drops a DateTime's zone); r2 (adversary r2 A1):
                    # the log line is best effort. r4 (Grok G9): both live in Set-BatchLeaseIdleEnded, shared with every other site that types this end
                    Set-BatchLeaseIdleEnded $b $ie $leg.name "while the probe for leg $($leg.name) waited: no leg launched, it goes to the next batch" "the probe's reading is void: no leg launched, no more room counted"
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
                $onLease = ($null -ne $jobLease -and -not [string]::IsNullOrWhiteSpace([string]$b.leaseId) -and [string]::Equals($jobLease, [string]$b.leaseId, [StringComparison]::Ordinal) -and [string]$ja.slotContinuity -cne 'lost')
                if ($onLease) { $e2 = Get-LeaseEndUtc $jr.result; if ($null -ne $e2 -and $e2 -lt $leaseEnd) { $leaseEnd = $e2; $b.leaseEndUtc = $leaseEnd.ToString('o') } }
                # CAPS e: the longest gap between the lease's successful renews up to this leg's end (the agent's own measure). Over -RenewGapMaxSec heavy-slot.py
                # demoted the lease, so this leg and every later one did not have it exclusively: never counted, and the batch ends.
                $gap = $(if ($null -ne $ja -and $null -ne $ja.leaseRenew -and $null -ne $ja.leaseRenew.okMaxGapSec) { [double]$ja.leaseRenew.okMaxGapSec } else { $null })
                if ($null -ne $gap -and ($null -eq $b.renewOkMaxGapSec -or $gap -gt $b.renewOkMaxGapSec)) { $b.renewOkMaxGapSec = $gap }
                # r3: the agent's own bound (lease-batch r3) stopped the job at its lease's end, on a demoted lease or a lost one: typed as such, never counted.
                $agentStop = $(if ($null -ne $ja -and $null -ne $ja.leaseStop) { [string]$ja.leaseStop.reason } else { $null })
                # r4 (adversary r4 A2 sibling): the idle record is kept, so the batch end below types it through Set-BatchLeaseIdleEnded (the clamp and the log line too)
                $legIe = $(if (-not $agentStop -and -not $onLease) { Get-LeaseIdleEnd $token ([string]$b.leaseId) } else { $null })
                $leaseClass = $(if ($agentStop) { switch ($agentStop) { 'lease-end' { 'LEASE_EXPIRED' } 'demoted' { 'LEASE_DEMOTED' } default { 'LEASE_LOST' } } }
                    elseif (-not $onLease) { $(if ($null -ne $legIe) { 'LEASE_IDLE_ENDED' } else { 'LEASE_LOST' }) } elseif ($null -eq $gap) { 'LEASE_RENEW_UNKNOWN' } elseif ($gap -gt $RenewGapMaxSec) { 'LEASE_DEMOTED' } else { $null })
                $leaseWhy = "jobId=$legJobId result=$($jr.state)$(if ($withdraw) { " withdraw=$withdraw" }) jobLease=$jobLease slotContinuity=$(if ($ja) { $ja.slotContinuity }) renewOkMaxGapSec=$(if ($null -ne $gap) { $gap } else { 'UNKNOWN' })$(if ($agentStop) { " leaseStop=$agentStop" })$(if ($jr.error) { " error=$($jr.error)" })"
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
                $ieS = Get-LeaseIdleEnd $token ([string]$b.leaseId)
                # r4 (Grok G9): typed through the one helper, so this end clamps leaseEndUtc and logs LEASE_IDLE_ENDED exactly as the in-loop end does
                if ($null -ne $ieS) { Set-BatchLeaseIdleEnded $b $ieS $(if ($pending.Count -gt 0) { $pending[0].name } else { '' }) 'before the batch ended room-short: the end is the idle release' 'found at the batch end: the room-short end came after the idle release' -AppendDetail }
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
            if ($b.leaseId) {
                $ar = Read-VenueLeaseBatchReceipt -AgentShare $AgentShare -Token $token -LeaseId $b.leaseId
                $b.agent = $(if ($ar.state -ceq 'FOUND') { $ar.record } else { [pscustomobject]@{ state = $ar.state; error = $ar.error } })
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
        LogBest "BATCH_END batch=$batchNo token=$token lease=$($b.leaseId) reason=$($b.endReason) attempted=$($b.legsAttempted) ran=$($b.legsRan) counted=$($b.legsCounted) retries=$($b.retries) probeRetries=$($b.probeRetries) legRetries=$($b.legRetries) refusals=$(@($b.refusals).Count) exit75=$($b.exit75Refusals)/$($b.exit75Class) renewOkMaxGapSec=$($b.renewOkMaxGapSec) preOpenWait=$($b.preOpenWait.reason):$($b.preOpenWait.waitSec)s close=$($b.closeOutcome) agentEnd=$(if ($b.agent) { $b.agent.endReason })$(if ($b.endDetail) { " detail=$($b.endDetail)" })"
        $b.logWriteFailures = $script:logWriteFailures
        if ($script:outputRedirect) { $b.outputRedirect = $script:outputRedirect }   # r16 (sol r15 B2): MADE, or FAILED with its error (the close job then had no folder)
        Write-BatchReceipt $b
    }
}
Write-RunSummary
Complete-VenueProcess -ExitCode $exitCode   # a share read abandoned at its timeout would otherwise keep this process alive until it ends
exit $exitCode
