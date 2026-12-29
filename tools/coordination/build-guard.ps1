# build-guard.ps1 (BUILD-GUARD-1) -- the tracked, host-global admission gate for LOCAL MinGW builds.
#
# WHY: on 2026-10-12 four MinGW builds overlapped on the hub VM, System Event 2004 fired, and three
# of the four died with cc1plus out-of-memory; every serial retry at -j2/-j3 passed. The board-side
# admission pieces (dispatch-lane HOST-MEMORY-PREFLIGHT, build-admission-lock.ps1) are untracked, so
# a lane worktree cannot reach them. invoke-mlv-exclusive.ps1 locks per checkout, not per host.
# This script is the tracked equivalent that every local build launcher routes through.
#
# WHAT IT DOES, in order:
#   1. Memory pre-flight: free physical >= 6 GB AND free commit >= 8 GB. Polls every 30 s up to a
#      bounded deadline (default 20 min), then prints  BUILD_MEM_REFUSED ...  and exits 3.
#   2. N host-global build slots (BUILD-SLOT-SCALE-TO-HOST-1, owner order 2026-12-03: one slot serialised every product compile
#      on a 32-thread, ~94 GB host). Slot k (k = 1..N) is the lock file <LockPath stem>-<k><LockPath extension> in the -LockPath
#      directory (default C:\mlvtmp\locks\build-slot-1.lock .. build-slot-8.lock), created with CreateNew, recording owner pid +
#      start time + expiry (default 90 min). A build takes the FIRST free slot k <= N and releases it in finally.
#        N = max(1, min(floor(logical processors / 8), floor(free physical GB at admission / per-build memory floor))), at most 8,
#      the per-build memory floor being -MinFreePhysGB (6 GB). It is taken from each admission sample, so every admitted build
#      still finds its own floor of free memory (the memory pre-flight above runs for every build, unchanged). An explicit
#      -BuildSlots N (Options.BuildSlots), else env MLV_BUILD_SLOTS, replaces the computed N; only a whole number 1..8 counts:
#      anything else (blank is "not given") prints one BUILD_SLOTS_OVERRIDE_REFUSED line on stderr and FAILS CLOSED to the
#      computed N (a refused parameter never falls through to the environment). An override never goes past the memory bound,
#      floor(free GB / floor) (slotBasis=override-memory-capped), so each of its builds keeps its own floor. The N in force and its
#      basis are on the "admitted" line (slots=<N> slotBasis=computed|override|override-memory-capped slotIndex=<k>|none).
#      Every slot file 1..8 is looked at under the one slot mutex, not only 1..N: a slot above this guard's N held by a guard that
#      computed a larger N counts as in use. Each slot record carries the N its holder divided its jobs by ("slots"), and a guard
#      is admitted only while the slots in use stay below the SMALLEST N among itself and every live holder that recorded one
#      (a build at N = 1 took the whole share, so nobody joins it); a holder whose N is UNKNOWN limits the count to 1 (fail closed):
#      a numbered slot whose record cannot be read or whose slots field is missing or not a whole number 1..8 (r4, sol B1), and the
#      legacy lock below.
#      HEAVY SLOT FIRST: the machine heavy slot below is taken before the build slot. The guard strips every INHERITED HEAVY_SLOT_*
#      variable from the heavy-slot it starts and gives it HEAVY_SLOT_COUNT = the CANONICAL count (r2), read fresh from the registry
#      (Machine scope first, then User scope; a whole number 1..16; anything else, a failed read, or absent is 1, fail closed), never
#      from its own environment. While a build holds the heavy slot (or an ancestor does), N is capped at that count
#      (slotBasis=heavy-slot-count:<n>:<machine|user|none|machine-invalid|...>+<computed|override|override-memory-capped>), with the
#      memory and processor bounds above as the other caps: no more guarded builds than the count can run at once, and dividing the
#      share by more would only shrink the ones that run. -PrintJobs answers the same way when a heavy-slot shim resolves. On the
#      fail-open path (no usable heavy-slot) the count does not apply. Raising the count is the owner's registry setting, never made here.
#      Only a CANONICAL holder counts (r3, adversary bc7014fd-A1): a lease whose holder named a slot owner, or an inherited
#      HEAVY_SLOT_HELD whose held record proves one slot of the canonical set. A bogus or foreign inherited value, and a lease heavy-slot
#      admitted without its slot (owner=none), hold nothing: the computed N and its per-build share apply, never N = 1 with 16 jobs.
#      A build that asked heavy-slot for --class exclusive-short holds EVERY slot of the canonical set (installed heavy-slot.ps1:598,
#      :278-286), so one build runs: N = 1 and the single-build job count (r4, fable B1; slotBasis=heavy-slot-whole:<count>:<scope>+...).
#      Each build keeps the 2-job minimum, so N's memory bound divides by max(-MinFreePhysGB, 2 x the per-job GB), not the floor alone
#      (r4, fable B2): N x 2 jobs x per-job GB stays inside the free sample, and the override's memory cap uses the same divisor.
#      A lock is reclaimed (per slot) when its owner pid is dead (pid + start time must both match, so a reused pid does not hold
#      it), or when it has expired. No slot freed by the deadline prints  BUILD_SLOT_BUSY ... heldBy=[slot<k> ...; ...]  and
#      exits 3. A slot is held ONLY around the build command, is released in finally, and must never be held
#      across a venue leg (Bachelor / Ultra-Magnus jobs are not gated by this script).
#      LEGACY LOCK (an older guard still running in another worktree holds -LockPath itself, build-slot.lock): it is read under the
#      same mutex the older guard creates it under, with the same stale rules, and while it is held and unexpired it counts as one
#      slot in use AND limits the count to 1 (heldBy names it legacy; r4, sol B1): an older guard's record has no N and it may have taken
#      the whole host share (-j16), so a divided-share build waits for it instead of joining it (21 jobs against a 16-job budget).
#      This guard never writes it, and reclaims it only when it is stale, as an older guard would. An older guard does not see
#      build-slot-<k>.lock, so while one is still in use it can run beside the N slots (one build more than N at most, each still
#      behind its own memory floor); that ends once every worktree carries this guard.
#   3. Job count (BUILD-GUARD-JOBS-SCALE-TO-HOST-1): scaled to the host, min(logical processors, floor(free physical GB / 2.5)),
#      clamped to [2, 16] (the old fixed -j4 came from a much smaller host); halved (never below 2) when another live cc1plus or
#      mingw32-make process exists on this host. The inputs and the binding one are on the "admitted" log line. See
#      Get-BuildGuardJobChoice for the per-job budget's source. Peers are identified by pid + start time (reported as pid@startUtc).
#      With N > 1 slots the host share is divided by N (never by the slots in use, which would let the first build keep the whole
#      host while N - 1 more join): threads floor(procs / N), memory floor(free GB / N / 2.5), cap max(2, floor(16 / N)), so N
#      concurrent builds stay inside one build's budget. The peer halving then does not apply again (the division already counts
#      the other slots); at N = 1 everything is as before, the halving included. -PrintJobs computes N the same way, takes no slot.
#   4. -ExemptReason "<text>" (or env MLV_BUILD_GUARD_EXEMPT) skips ONLY the memory floor, for a hub
#      ruling, mirroring HOST_COMMIT_EXEMPT. The reason is written to stderr and appended to the
#      exemption log. The slot and the job count still apply. An empty, whitespace or false-y value
#      ('0', 'false', 'off', 'no') is not a reason and exempts nothing.
#
# HEAVY SLOT INVOCATION BOUNDARY (hub ruling HUB-TICK 20261108T2350Z item 4, STAGE-BUILD-HEAVY-SLOT-TIMEOUT-LOSES-TURN-1 r6). In Library
# mode the guard is dot-sourced into its caller's session and runs there. A caller that rewrites that session before the call -- an alias or
# function that shadows one of the guard's helpers or a built-in cmdlet, Update-TypeData or any other ETS change on any type, a
# $PSDefaultParameterValues form, an AllScope, read-only or constant variable, or Set-StrictMode -- is outside what the heavy-slot path
# defends: such a finding is the documented boundary, not a defect of the guard. Enter-HeavySlot keeps its caller-shadow guards and its
# static .NET formatting, but they are not a promise against every such rewrite. What stays a defect, and is fixed: wrong arithmetic, a race,
# a real caller in this repo, a file or environment input, or a child process. Command mode (pwsh -File) has no caller session at all.
#
# MACHINE HEAVY SLOT (MLV-VM-HEAVY-SLOT-ADOPT-1): every build (Command and Library mode; -PrintJobs takes
# no slot and builds nothing, so it is not wrapped) first takes the machine-wide heavy slot shared with the
# other projects on this host, so it is the OUTERMOST lock. Steps 1-3 above then run nested inside it,
# unchanged. The CLI is the owner-installed heavy-slot (C:\ProgramData\HeavySlot\bin, never edited here),
# called through its heavy-slot.cmd shim, never a bare '--' to an in-process '&' (that is the 10-21 exit 77):
#      heavy-slot.cmd run --class shared --label mlv:<lane>:build --eta <n>m --wait 60m --exit-file <fresh>
#                         -- <pwsh> -EncodedCommand <holder>
#   with HEAVY_SLOT_EXPECT_SHA256=<pinned sha> and HEAVY_SLOT_EXPECT_KEEPER=1. The build runs in this
#   process, so the slot is held by a small holder child that heavy-slot starts on admission: it writes a
#   ready file, then waits for this guard to write a stop file (or to die), and exits. <lane> comes from
#   MLV_LANE_RUN_DIR (lane-<CARD>-rN-<stamp> gives <CARD>), else 'hub'.
#   - A tool-produced 75/76/77 counts ONLY when the --exit-file marker matches the run (source heavy-slot,
#     the same code, and the ticket + nonce of its HEAVY-SLOT TICKET stderr line): it prints
#     BUILD_HEAVY_SLOT_REQUEUE and exits 3, like BUILD_SLOT_BUSY. It is never a build failure.
#   - Any other exit before admission (a 75-77 without a matching marker included) prints
#     BUILD_HEAVY_SLOT_COULD_NOT_CHECK and exits with that code (0 becomes 1). It is never a pass.
#   - The ready file names its holder (pid@start ticks) and admits ONLY while that holder still runs, checked
#     when the file is seen and again just before "heavy-slot: admitted" (the cmd wrapper can outlive the
#     release, so it is not the test). A holder that wrote it and has already exited has given the slot back:
#     BUILD_HEAVY_SLOT_REQUEUE reason=holder-exited-after-ready code=<heavy-slot exit code>, exit 3, and the
#     build never runs without the slot on this path. A heavy-slot log that exists but cannot be read at
#     admission gives the slot back and prints BUILD_HEAVY_SLOT_COULD_NOT_CHECK code=1 (its lines are unchecked).
#     The ready file counts only once its closing 'end' line is on disk; a complete one whose holder or owner line
#     does not parse prints BUILD_HEAVY_SLOT_COULD_NOT_CHECK code=1. The slot owner counts only when its start time is
#     the HEAVY_SLOT_HELD_START heavy-slot exported, and the slot is checked once more after the admitted line, right
#     before the action. A start time that cannot be read means gone; a holder is only ever stopped through the handle
#     its identity was checked on. The hung-tool bound (wait + 15 min) is numeric and measured on a monotonic clock.
#   - The shim missing (not at MLV_HEAVY_SLOT_CMD / on PATH / at the install path) or not startable (it cannot
#     be started, or cmd exits 9009 before admission because the shim's own interpreter is not found), or a
#     shim, lock dir or pwsh path holding '%' (cmd would expand it), FAILS OPEN: one "HEAVY_SLOT_WARN" line
#     on stderr, and the build runs without the heavy slot. A slot mutex
#     that cannot be opened is heavy-slot's own fail-open (M6): it prints HEAVY-SLOT WARN and runs the
#     holder unguarded, which this guard relays to stderr.
#   - heavy-slot.ps1 beside the shim whose SHA-256 is not the pin prints BUILD_HEAVY_SLOT_REFUSED
#     reason=pin-mismatch and exits 3 before anything runs. If heavy-slot itself reports PIN MISMATCH by the
#     time it admits (the script changed after the hash), the slot is given back, BUILD_HEAVY_SLOT_REFUSED
#     reason=pin-mismatch-at-run is printed and the guard exits 3 before the build.
#   - Losing the slot DURING the build (heavy-slot ended before the guard wrote its stop file) does not kill
#     or fail the build: the slot is a machine-concurrency throttle, not a correctness lock. The guard prints
#     HEAVY_SLOT_LOST_DURING_ACTION label=<l> code=<heavy-slot exit> utc=<o> on stderr AND stdout, so a
#     receipt can classify the build as unprotected, and the build's own exit code is returned unchanged.
#     Only a loss after the action started is "during": one found by a release before it (a memory or path refusal, a
#     pin mismatch at run, a throw before the action) prints BUILD_HEAVY_SLOT_REQUEUE reason=holder-exited-before-action
#     instead, then that refusal's own typed line and exit code, unchanged (or the throw goes on).
#   - STAGING WAIT BOUND (STAGE-BUILD-HEAVY-SLOT-TIMEOUT-LOSES-TURN-1): the wait is 60 min unless the caller has a deadline. A
#     staging driver passes its own (Options.HeavySlotDeadlineUtc, or env MLV_HEAVY_SLOT_DEADLINE_UTC; the option wins), and --wait
#     is what is left of it: 0 once passed, one week at most. A 60 min refusal threw the ticket away, so the driver's retry
#     re-queued as the YOUNGEST ticket behind other projects' work, for as long as the queue stayed deeper than 60 min. The guard
#     prints BUILD_HEAVY_SLOT_WAIT_BOUND label=<l> wait=<n>m source=deadline deadline=<o> default=60m utc=<o> on stdout right after
#     it starts heavy-slot (never printed without a deadline); wait= is the figure heavy-slot was given, taken from the deadline
#     just before launch, so the queue timeout is bounded by that sampled remaining budget plus the shim's start latency. A zone-less deadline, text or [DateTime] of Kind Unspecified, is UTC. An unparsable deadline is
#     BUILD_HEAVY_SLOT_REFUSED reason=invalid-option, exit 2, nothing launched, checked before the shim is even looked for.
#     The machine HeavySlot itself is not touched (it admits oldest first already).
#   - VENUE STAGE ASSEMBLES ARE exclusive-short (VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1): Options.HeavySlotClass is 'shared'
#     (the default, everything else) or 'exclusive-short' (only tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1 passes it,
#     with an eta of 12 min, its newest-40 hub build holds peaking at 8.4 min). It is read ONLY from Options (-HeavySlotClass in Command
#     mode), never from an environment variable, so it cannot leak into a nested or sibling guard call. Only the exact strings 'shared'
#     and 'exclusive-short' are accepted (ordinal: 'Exclusive-Short', ' shared', a trailing U+00AD are refused), and exclusive-short needs
#     0 < HeavySlotEtaMinutes <= 15 (heavy-slot's promotion limit, README.md:103-109): anything else is BUILD_HEAVY_SLOT_REFUSED
#     reason=invalid-option (the line carries HeavySlotClass=<raw>), exit 2, nothing launched, never clamped. The class is judged right
#     after the deadline and BEFORE the shim is looked for, so a host without heavy-slot (a fail-open build) refuses it too; Command mode's
#     -HeavySlotEtaMinutes and -HeavySlotWaitMinutes are [double], so 15.49 is never rounded to 15. heavy-slot then admits the
#     ticket at the next job boundary ahead of shared tickets younger than 60 min (it never preempts the running holder). The label is
#     mlv:venue-stage:<lane>, so the one demotion key is mlv:venue-stage, and it cannot touch mlv:<lane>:build or mlv:hub:*. heavy-slot
#     demotes that key only when its overrun check runs: the check sits on the WaitForExit-TIMEOUT path (installed heavy-slot.ps1:732-737,
#     a 15 s heartbeat), so a unit that is still running when a heartbeat wait times out past 15 min is demoted, and a holder that exits
#     inside heavy-slot's LAST 15 s wait (the one in which it would have crossed 15 min) is never checked and never demoted, however
#     long it ran (pass 8 A1). Clearing a demotion is the OWNER's (heavy-slot's demoted.json, never edited
#     here); until then the stage orders as shared again, which is today's behaviour (fail safe), and the guard says so: it reads
#     heavy-slot's demoted.json read-only before the launch (r2, Grok G1) and prints
#     BUILD_HEAVY_SLOT_CLASS label=<heavy label> class=<class> eta=<n>m demoted=<true|false|unknown|na> utc=<o> on stdout after it starts
#     heavy-slot, for both classes (na: a shared ticket, which no demotion reorders; unknown: state unreadable or absent, never false),
#     and, when demoted=true, BUILD_HEAVY_SLOT_DEMOTED key=mlv:venue-stage label=<heavy label> class=<class> record=names-key utc=<o>.
#     demoted=true reports what the RECORD holds, not heavy-slot's effective order: heavy-slot ignores demoted.json while its own state
#     dir is not writable (it disables its state after a failed write probe, and the guard never writes there to find out) (r3 adversary
#     A1). The ledger admit line does NOT settle that either: its "class" is the class the ticket ASKED for (heavy-slot.ps1:723-724 writes
#     $o.class even when :599 sets promotable=false and :301-306 orders the ticket as shared) and "waitedMs" is elapsed wait, not order
#     (pass 8 A2). The live proof that CAN FAIL needs BOTH: this BUILD_HEAVY_SLOT_CLASS line with demoted=false for the build, AND an
#     order check over the ledger: tools/coordination/heavy-slot-order-proof.ps1 -LedgerPath <ledger.jsonl> -TicketId <the ticket= value of
#     the BUILD_HEAVY_SLOT_TICKET ticket=<id> class=<class> line this guard prints on stdout at admission (r9, G6)>. The ledger has no enqueue
#     event, so the script bounds each ticket's enqueue and acquire times from its own admit line (only bounds that follow from heavy-slot's code:
#     the id stamp is the only lower bound, `at` less settleMs and waitedMs the upper bounds, each widened by a 1 s clock tolerance; no assumed
#     sampling time, and a number outside 0..31 days reads as absent) and takes the ORDER from the append order of the lines. It prints
#     verdict=ahead (a HEURISTIC, not a proof, until HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1 lands: pass 12 A1 shows a false ahead when the
#     shared rival enqueued after the stage's admit, because the ledger carries no exact enqueue stamp) only when a shared ticket under 60 min
#     old that the bounds INDICATE older than the stage was appended after the stage's admit line AND the
#     stage's and that ticket's heavy-slot receipts (<ledger dir>\receipts|held\<ticket>.json) both name one slotName with slotCount 1.
#     `not-ahead` is retired (r9 fix 2): the admit line cannot show an older shared ticket was still queued at the stage's enqueue, so that case
#     prints unknown (exit 4). A competitor the bounds cannot order, a duplicate or early stage line, a missing or mixed slot domain, and an
#     append order that contradicts the `at` stamps on any admit line from the stage's or a rival's first line to the last all print unknown too. With no competitor it prints ORDER_UNOBSERVED (exit 3). Only ahead
#     is a success; exact enqueue/acquire stamps are the queued card HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1.
#   - A heavy-slot call inside a build action does not pass through (the holder is a child of this guard,
#     not an ancestor of the action), so it would wait for its own guard: do not nest one there.
#   - heavy-slot's output goes to a log file beside the lock, never a pipe, so it can never block while it
#     holds the slot. Known limit: a guard killed ALONE while still queued (not a tree kill) leaves its
#     heavy-slot waiter queued; once admitted it may sample load (up to its 10 min admit cap) before the
#     holder starts, sees the guard gone and exits. A tree kill (taskkill /T) ends the waiter with it.
#   Lane FULL-SUITE runs take the same slot by hand, no new runner: from the lane worktree,
#      $env:HEAVY_SLOT_EXPECT_SHA256 = '<pin below>'; $env:HEAVY_SLOT_EXPECT_KEEPER = '1'
#      heavy-slot.cmd run --class shared --label mlv:<lane>:pytest --eta 45m --wait 60m --exit-file <fresh> -- py -3 -m pytest <args>
#   with HEAVY_SLOT_NAME, HEAVY_SLOT_DIR and HEAVY_SLOT_KEEPER_OWNER unset and HEAVY_SLOT_COUNT unset or the canonical registry count
#   (the guard removes the inherited ones from its own heavy-slot call, as they select other slots or more of them, r5b adversary A1,
#   and sets the count from the registry, r2), and judge 75-77 by the same marker rule (matched = REQUEUE, unmatched = COULD-NOT-CHECK); every other
#   code is pytest's own. The hub's fast-suites-for-diff.ps1 -Run wraps each selector the same way. Never
#   wrap an Invoke-Lane lane, a venue leg or a scheduled beat.
#
# THREE WAYS TO USE IT:
#   Command:   pwsh -NoProfile -File tools\coordination\build-guard.ps1 -Command "qmake X.pro; mingw32-make -j{JOBS}"
#              "{JOBS}" in the text is replaced with the chosen number BEFORE the fragment is parsed, so
#              "-j{JOBS}" reaches the child as the single token "-j4". The fragment runs in this process
#              (PowerShell 7.4+) and its verdict is its FIRST failure: a native command that exits non-zero
#              stops the fragment and its code is returned, so "qmake; make" cannot report a failed qmake
#              as 0. A command that cannot start, a throw or any error record (even one written with
#              -ErrorAction Continue or SilentlyContinue, or caught; only -ErrorAction Ignore is exempt)
#              prints BUILD_GUARD_COMMAND_FAILED on stderr and fails: exit 1, or the non-zero native or
#              'exit' code when there is one (that code is kept). An 'exit N' in the fragment does not skip
#              this: it ends the fragment, and N is judged like a native code. A native failure the fragment
#              caught (or ran in a child scope) is remembered: if the fragment then ends with code 0, the
#              guard exits with the FIRST failing native code (reason=native-failure-overwritten). If
#              nothing failed, the exit code is 0. (A "--" separator is not used: PowerShell binds it as a
#              parameter named '' and refuses.)
#   Print:     pwsh -NoProfile -File tools\coordination\build-guard.ps1 -PrintJobs
#              runs the memory pre-flight, prints "-jN" as the only stdout line, takes NO slot.
#   Library:   . tools\coordination\build-guard.ps1 -Library
#              Invoke-BuildGuard -Label x -Action { param($Jobs) ... }  (pre-flight + slot + jobs, then
#              the action, slot released in finally). Used by the PowerShell build launchers.
#              -NoSlot takes neither the heavy slot nor the build slot; it is for callers that build nothing
#              (-PrintJobs uses it) and always writes BUILD_GUARD_NO_SLOT on stderr.
#
# -RequestedJobs N (library/command) caps the choice: jobs = min(chosen, N). A caller can build
# smaller than the guard allows, never larger.
#
# Log lines go to stderr; typed lines (BUILD_MEM_REFUSED, BUILD_SLOT_BUSY) go to stdout, except
# BUILD_GUARD_COMMAND_FAILED, which goes to stderr beside the error it reports. Output can never hold a slot (r6 sol B1): a
# stderr line waits at most 2 s for its reader and then queues behind it (bounded, see Write-BuildGuardStderr), and every
# typed refusal is printed only after the machine heavy slot was given back (or its stop file written). No guard cmdlet that
# runs while a slot is held writes an error record, which the host renders to stderr synchronously, past that bound (r7,
# a34e2098-A1): the memory probe, the process census, the build-slot acquire and its release are Stop-scoped, and each failure
# is caught and logged, or refuses admission by a throw that the outer finally follows with the heavy-slot release.
# Typed lines are bounded the same way (r8, adversary 3e68ca85-A2), since a heavy slot an ancestor holds stays held until the
# guard ends: see Write-BuildGuardTyped and Complete-BuildGuardOutput. A stop file is deleted only once its holder is proven
# gone by pid + start ticks (r8, adversary 3e68ca85-A1): see Test-HeavySlotStopNeeded. Every caller or seam path is resolved
# by Resolve-BuildGuardPath and composed with [IO.Path] (r9, adversary 2ab4b1b6-A1): a -LockPath that names no file-system file
# with a parent directory (a missing drive, another provider, a drive root) or whose directory cannot be made prints
# BUILD_GUARD_PATH_REFUSED and exits 2 with nothing taken (or after the heavy slot was given back). In command mode any other
# throw out of the guard prints BUILD_GUARD_ERROR and exits 1, never an uncaught error the host renders; a Library caller
# still gets the throw.
# Test seams (used by tests/coordination/test_build_guard.py, no real probe needed):
#   -MemoryProbeFile   JSON array of {"freePhysGB":n,"freeCommitGB":n}, one sample per poll, last repeats
#   -ProcessTableFile  JSON array of {"ProcessId":n,"Name":"cc1plus.exe","CreationDate":"<iso>"}
#   -LockPath / -MutexName / -PollSeconds / -DeadlineMinutes / -LockExpiryMinutes / -ExemptLogPath
#   -HostLogicalProcessors / -PerJobPeakGB: they LOOSEN the job count only when env MLV_BUILD_GUARD_TEST_SEAM=1 (never inferred from a probe
#   file); otherwise they can only tighten (processors never above the host's, per-job budget never below 2.5 GB). The 16-job cap always holds.
#   -HeavySlotCmd / env MLV_HEAVY_SLOT_CMD (a stub heavy-slot.cmd) and -HeavySlotSha256 (that stub's sha)
# Exit codes: 3 = refused (memory, slot, heavy-slot REQUEUE or pin mismatch), 2 = usage (BUILD_GUARD_PATH_REFUSED included), 1 = the
# guard itself failed (BUILD_GUARD_ERROR) or the command fragment failed without a non-zero
# code of its own, otherwise the fragment's non-zero code (its failing native command's or its own 'exit'),
# or, when the fragment ended with 0 after a native failure, the first failing native code (0 when nothing
# failed). Continuation policy: HEAVY_SLOT_LOST_DURING_ACTION never changes the exit code (see MACHINE HEAVY SLOT).
[CmdletBinding()]
param(
    [switch]$Library,
    [switch]$PrintJobs,
    [string]$ExemptReason = '',
    [string]$Label = 'build',
    [int]$RequestedJobs = 0,
    [double]$MinFreePhysGB = 6,
    [double]$MinFreeCommitGB = 8,
    [double]$PollSeconds = 30,
    [double]$DeadlineMinutes = 20,
    [double]$LockExpiryMinutes = 90,
    [string]$LockPath = 'C:\mlvtmp\locks\build-slot.lock',
    [string]$MutexName = 'Global\MLV-BuildGuardSlot',
    [string]$ExemptLogPath = 'C:\mlvtmp\locks\build-guard-exempt.log',
    [string]$MemoryProbeFile = '',
    [string]$ProcessTableFile = '',
    # Test seams for the job count (BUILD-GUARD-JOBS-SCALE-TO-HOST-1): 0 = read the live host / use the measured per-job budget.
    [int]$HostLogicalProcessors = 0,
    [double]$PerJobPeakGB = 0,
    [string]$HeavySlotCmd = '',
    # HEAVY-SLOT-BUILD-GUARD-DUAL-PIN-1: comma-separated sha256 allowlist so heavy-slot 1.1.0 (691efb4c) and 1.1.1 (a1a5421b) roll out without lockstep breakage.
    [string]$HeavySlotSha256 = '691efb4c2cc1b98cd5a7379e03a2bb5b9eebaa1174a03b11ee7a48741fc06534,a1a5421b1e9a11835f3898f2f51fbc696cef50d5d1ef5de184beb3301abddd6f',
    # [double], never [int]: an [int] parameter binds 15.49 as 15 and 0.5 as 0 before any check can see the figure (adversary e6b3762c-A2/A3),
    # so exclusive-short's 15 min cap and the 0..10080 range were judged on a rounded value. Whole numbers bind exactly as before.
    [double]$HeavySlotEtaMinutes = 20,
    [double]$HeavySlotWaitMinutes = 60,
    [object]$HeavySlotClass = 'shared',   # r15 pass 17 A2: [string] would bind @('exclusive-short') to its text before any check; Invoke-BuildGuard judges the type
    # BUILD-SLOT-SCALE-TO-HOST-1: an explicit build slot count, judged by Resolve-BuildGuardSlotOverride ([string], so '2.5' or 'abc'
    # reaches the check and fails closed instead of failing to bind). Blank = not given (env MLV_BUILD_SLOTS, else computed).
    [string]$BuildSlots = '',
    [string]$Command = ''
)

$script:BuildGuardProbeIndex = 0
$script:BuildGuardDefaults = @{
    MinFreePhysGB     = 6
    MinFreeCommitGB   = 8
    PollSeconds       = 30
    DeadlineMinutes   = 20
    LockExpiryMinutes = 90
    LockPath          = 'C:\mlvtmp\locks\build-slot.lock'
    MutexName         = 'Global\MLV-BuildGuardSlot'
    ExemptLogPath     = 'C:\mlvtmp\locks\build-guard-exempt.log'
    MemoryProbeFile   = ''
    ProcessTableFile  = ''
    HostLogicalProcessors = 0
    PerJobPeakGB      = 0
    HeavySlotCmd         = ''
    HeavySlotSha256      = '691efb4c2cc1b98cd5a7379e03a2bb5b9eebaa1174a03b11ee7a48741fc06534,a1a5421b1e9a11835f3898f2f51fbc696cef50d5d1ef5de184beb3301abddd6f'
    HeavySlotEtaMinutes  = 20
    HeavySlotWaitMinutes = 60
    HeavySlotDeadlineUtc = ''
    HeavySlotClass       = 'shared'
    BuildSlots           = ''
}
$script:BuildGuardCimTimeoutSec = 30
$script:HeavySlotInstallCmd = 'C:\ProgramData\HeavySlot\bin\heavy-slot.cmd'
# heavy-slot's held records in its default state dir (a test seam: a Library driver may set it after dot-sourcing).
$script:HeavySlotHeldDir = [IO.Path]::Combine([string]$env:ProgramData, 'HeavySlot', 'held')
# heavy-slot's demotion record in the same default state dir, read ONLY (never written or cleared: clearing a demotion is the owner's).
# The guard strips HEAVY_SLOT_DIR from the heavy-slot it starts, so this is the file that heavy-slot reads. A test seam: a Library
# driver may set it after dot-sourcing. No ProgramData means no known state dir ('').
$script:HeavySlotDemotedFile = if ([string]$env:ProgramData) { [IO.Path]::Combine([string]$env:ProgramData, 'HeavySlot', 'demoted.json') } else { '' }
# The largest --wait / --eta passed to heavy-slot is one week (heavy-slot's own --max-hold is 90 min). It is a literal inside
# Enter-HeavySlot, never a script variable: in Library mode a caller's read-only variable of that name froze the cap at the
# caller's value (adversary c0a8936e-A1). The slack the hung-tool bound adds to the wait is a test seam: a Library driver may
# set it after dot-sourcing; one a caller froze before (read-only, constant or AllScope) is refused by Enter-HeavySlot.
$script:HeavySlotGiveUpSlackMinutes = 15

# r6 sol B1 (INV-13): a guard diagnostic can never block the guard. A full, open stderr pipe blocks not only a write: every
# synchronous call on that handle (even the redirect check inside [Console]::OpenStandardError, or the first [Console]::Error)
# waits behind the blocked writer, because an inherited pipe handle shares one file object. So this thread never touches the
# handle. The raw stderr stream is opened on the thread pool, through a .NET delegate, and each line is written with
# Stream.WriteAsync, which runs the write on the thread pool and keeps the lines in order; the guard waits at most
# $script:BuildGuardLogWaitMs per line, for the open and the write together. A stderr nobody drains costs one bounded wait; while a write is still pending, later
# lines queue without waiting, at most $script:BuildGuardLogMaxPending of them (the rest are dropped and counted in
# the channel's Dropped), so admission polling, the hung-tool bound and every release keep running. A drained stderr
# has each line written before the guard goes on, as before. Lines still queued when the guard ends go out in
# Complete-BuildGuardStderr, after every slot is given back (r7b); a line an open or a write failed on is counted as dropped.
# r8 (adversary 3e68ca85-A2): the typed lines go to stdout through the same bounded writer, on a channel of their own
# (Write-BuildGuardTyped). A heavy slot an ancestor holds (it exported HEAVY_SLOT_HELD) is held until this guard ends, so the
# guard never waits past the bound for a typed line there, not even at the end. With no ancestor slot every slot of this guard
# is given back before its typed line, so at the end it waits for that line however long its reader takes, and a late reader
# still gets it (Complete-BuildGuardOutput).
$script:BuildGuardLogWaitMs = 2000
$script:BuildGuardLogMaxPending = 256
# One channel per stream: the opener, the open task, the lines waiting for it, the writes still pending, the lines dropped.
$script:BuildGuardStderr = @{ Opener = 'New-BuildGuardStderrOpen'; Open = $null; Dropped = 0
    Bytes = [System.Collections.Generic.Queue[byte[]]]::new(); Pending = [System.Collections.Generic.Queue[System.Threading.Tasks.Task]]::new() }
$script:BuildGuardStdout = @{ Opener = 'New-BuildGuardStdoutOpen'; Open = $null; Dropped = 0
    Bytes = [System.Collections.Generic.Queue[byte[]]]::new(); Pending = [System.Collections.Generic.Queue[System.Threading.Tasks.Task]]::new() }

function New-BuildGuardStderrOpen {
    # The task that opens the raw stderr stream on the thread pool (a test seam: a test replaces it to open a slow stream).
    $open = [Delegate]::CreateDelegate([Func[System.IO.Stream]], [Console].GetMethod('OpenStandardError', [Type[]]@()))
    return [System.Threading.Tasks.Task]::Run($open)
}

function New-BuildGuardStdoutOpen {
    # The same for the raw stdout stream, which carries the typed lines.
    $open = [Delegate]::CreateDelegate([Func[System.IO.Stream]], [Console].GetMethod('OpenStandardOutput', [Type[]]@()))
    return [System.Threading.Tasks.Task]::Run($open)
}

function Test-BuildGuardAncestorSlot {
    # True when an ancestor holds a heavy slot (heavy-slot exports HEAVY_SLOT_HELD to the command it runs): it keeps that slot
    # until this guard ends, so no guard output may wait on its reader without a bound.
    return [bool]([string]$env:HEAVY_SLOT_HELD).Trim()
}

function Send-BuildGuardStderrQueue($Ch = $script:BuildGuardStderr) {
    # Once the stream is open, every queued line goes out (WriteAsync, in order); returns the last write task, or $null.
    $open = $Ch.Open
    if (-not $open -or -not $open.IsCompleted) { return $null }
    $waiting = $Ch.Bytes
    if ($open.Status -ne [System.Threading.Tasks.TaskStatus]::RanToCompletion -or $null -eq $open.Result) {
        # A stream that could not be opened takes no line: each one is counted as dropped, never lost silently (r7b, fable r6b note).
        $Ch.Dropped += $waiting.Count
        $waiting.Clear()
        return $null
    }
    $stream = $open.Result
    $task = $null
    while ($waiting.Count -gt 0) {
        $bytes = $waiting.Dequeue()
        try { $task = $stream.WriteAsync($bytes, 0, $bytes.Length) } catch { $Ch.Dropped++; continue }
        $Ch.Pending.Enqueue($task)
    }
    return $task
}

function Wait-BuildGuardStderrTask($Task, $Clock) {
    # Waits for one open or write task, at most what is left of $script:BuildGuardLogWaitMs on $Clock; a faulted task never throws.
    $left = [int][math]::Max(0, $script:BuildGuardLogWaitMs - $Clock.ElapsedMilliseconds)
    [void][System.Threading.Tasks.Task]::WaitAny([System.Threading.Tasks.Task[]]@($Task), $left)
}

function Clear-BuildGuardStderrDone($Ch = $script:BuildGuardStderr) {
    # Finished writes leave the pending queue; one that failed lost its line, which is counted as dropped (r7b).
    $q = $Ch.Pending
    while ($q.Count -gt 0 -and $q.Peek().IsCompleted) {
        if ($q.Dequeue().Status -ne [System.Threading.Tasks.TaskStatus]::RanToCompletion) { $Ch.Dropped++ }
    }
}

function Write-BuildGuardStderr([string]$Line, $Ch = $script:BuildGuardStderr) {
    try {
        # One deadline for the whole line, the open and the write together (r6b adversary A2).
        $clock = [System.Diagnostics.Stopwatch]::StartNew()
        $q = $Ch.Pending
        $waiting = $Ch.Bytes
        # Lines queued while the open was still pending go out before the capacity check, so a stream that recovers gets
        # them and every later line instead of dropping all of them (r6b adversary A1).
        [void](Send-BuildGuardStderrQueue $Ch)
        Clear-BuildGuardStderrDone $Ch
        if ($q.Count + $waiting.Count -ge $script:BuildGuardLogMaxPending) { $Ch.Dropped++; return }
        $waiting.Enqueue([Console]::OutputEncoding.GetBytes($Line + [Environment]::NewLine))
        # Stalled: an earlier line (or the open) is still pending, so this one only queues behind it.
        $stalled = $q.Count -gt 0 -or ($Ch.Open -and -not $Ch.Open.IsCompleted)
        if (-not $Ch.Open) { $Ch.Open = & $Ch.Opener }
        $open = $Ch.Open
        if (-not $stalled -and -not $open.IsCompleted) { Wait-BuildGuardStderrTask $open $clock }
        $task = Send-BuildGuardStderrQueue $Ch
        if (-not $stalled -and $task) { Wait-BuildGuardStderrTask $task $clock }
    } catch { }
}

function Write-BuildGuardTyped([string]$Line) {
    # A typed line (BUILD_HEAVY_SLOT_*, BUILD_MEM_REFUSED, BUILD_SLOT_BUSY, HEAVY_SLOT_LOST_DURING_ACTION) to stdout, bounded
    # like a log line (r8, adversary 3e68ca85-A2); it never throws, so a closed stdout never fails a release (r6b adversary A2).
    Write-BuildGuardStderr $Line $script:BuildGuardStdout
}

function Complete-BuildGuardStderr($Ch = $script:BuildGuardStderr, [switch]$UntilWritten) {
    # r7b (adversary 8d0c73bd-A1): a line can still be queued when the guard is done, because its open completed after the
    # last line was logged and no later line sent it (a fail-open warning before a quiet action, say). Invoke-BuildGuard
    # calls this last, in its outermost finally, after both slots are given back, on every way out (an exit included): the
    # queue goes out and the guard waits for it, at most $script:BuildGuardLogWaitMs in all, the open and the writes together.
    # A stream still not open after that keeps its lines queued (a later line sends them); one that failed counts them dropped.
    # -UntilWritten waits with no bound (stdout with no ancestor slot: nothing is held any more, see Complete-BuildGuardOutput).
    try {
        $open = $Ch.Open
        if (-not $open) { return }
        $clock = [System.Diagnostics.Stopwatch]::StartNew()
        $wait = { param($t) if ($UntilWritten) { while (-not $t.IsCompleted) { [void][System.Threading.Tasks.Task]::WaitAny([System.Threading.Tasks.Task[]]@($t), 500) } } else { Wait-BuildGuardStderrTask $t $clock } }
        if ($Ch.Bytes.Count -gt 0 -and -not $open.IsCompleted) { & $wait $open }
        [void](Send-BuildGuardStderrQueue $Ch)
        foreach ($t in @($Ch.Pending.ToArray())) { & $wait $t }
        Clear-BuildGuardStderrDone $Ch
    } catch { }
}

function Complete-BuildGuardOutput {
    # Invoke-BuildGuard's last step, once nothing of its own is held: the queued log lines (bounded), then the typed lines,
    # bounded too while an ancestor holds a heavy slot, else waited for until their reader takes them.
    Complete-BuildGuardStderr
    Complete-BuildGuardStderr $script:BuildGuardStdout -UntilWritten:(-not (Test-BuildGuardAncestorSlot))
}

function Write-BuildGuardLog([string]$Message) {
    Write-BuildGuardStderr "[build-guard] $Message"
}

function Get-BuildGuardJsonField($Object, [string]$Name) {
    # r6 sol B2: one field of a parsed JSON record, or $null when the record is not one object or has no such field. It reads
    # through PSObject.Properties, never a direct member access, so a strict-mode host gets $null, never a
    # PropertyNotFoundException.
    if ($Object -isnot [System.Management.Automation.PSCustomObject]) { return $null }
    $p = $Object.PSObject.Properties[$Name]
    if ($p) { return $p.Value }
    return $null
}

function Get-BuildGuardJsonText($Object, [string]$Name) {
    # r15 pass 16 A2: the text of one JSON scalar field, never a cast of a container. [string]@('x') is 'x' and [string]@(1) is '1', so a record field that
    # holds a one-element array read as the scalar inside it. The value is judged HERE, in the scope that reads it: Get-BuildGuardJsonField's `return`
    # enumerates a one-element array and hands back the scalar inside, so it cannot be used to tell an array from a scalar. A string stays itself, an
    # absent or null field is '', a number or boolean is its invariant text, and anything else (an array, an object) is a marker that equals no identity,
    # slot name or count a record could carry.
    if ($Object -isnot [System.Management.Automation.PSCustomObject]) { return '' }
    $p = $Object.PSObject.Properties[$Name]
    if (-not $p -or $null -eq $p.Value) { return '' }
    $v = $p.Value
    if ($v -is [string]) { return $v }
    if ($v -is [int] -or $v -is [long] -or $v -is [double] -or $v -is [bool]) { return [string]::Format([Globalization.CultureInfo]::InvariantCulture, '{0}', $v) }
    return '<not-a-scalar>'
}

function Resolve-BuildGuardPath([string]$Path, [switch]$NeedParent) {
    # r9 (adversary 2ab4b1b6-A1 = 5334fd83-A2): the one resolver for a caller or seam path. Join-Path, Split-Path, Resolve-Path and
    # the provider resolver write an error record or throw on a drive that does not exist or a path of another provider, and the
    # host renders either to stderr synchronously, past the bounded writer, while an ancestor's heavy slot is held. This never
    # throws and writes no record: it returns @{ Full; Parent; Why }, the full file-system path and its parent directory, or why
    # there is none. Callers compose paths from it with [IO.Path] only.
    $r = @{ Full = ''; Parent = ''; Why = '' }
    try {
        if (-not ([string]$Path).Trim()) { throw 'it is empty' }
        $provider = $null
        $drive = $null
        $full = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path, [ref]$provider, [ref]$drive)
        if ($provider.Name -ne 'FileSystem') { throw ('it is a {0} path, not a file-system one' -f $provider.Name) }
        if ($full.IndexOfAny([IO.Path]::GetInvalidPathChars()) -ge 0) { throw 'it holds a character no file path may hold' }
        $full = [IO.Path]::GetFullPath($full)
        # A leaf no Windows file can have ('bad?.lock') made CreateNew fail as if another build held the lock (353c9a42-A3).
        if ([IO.Path]::GetFileName($full).IndexOfAny([IO.Path]::GetInvalidFileNameChars()) -ge 0) { throw 'its last part holds a character no file name may hold' }
        $parent = [string][IO.Path]::GetDirectoryName($full)
        if ($NeedParent -and -not $parent) { throw 'it has no parent directory' }
        $r.Full = $full
        $r.Parent = $parent
    } catch {
        $e = $_.Exception
        if ($e -is [System.Management.Automation.MethodInvocationException] -and $e.InnerException) { $e = $e.InnerException }
        $r.Why = $e.Message -replace '\s+', ' '
    }
    return $r
}

function New-BuildGuardDirectory([string]$Dir) {
    # r9: creates a directory of a resolved path, or returns why it is not one. New-Item -Force returns nothing and writes no
    # error for a directory under a file, so the test is [IO.Directory]::Exists afterwards. Never throws, writes no record.
    try {
        if (-not [IO.Directory]::Exists($Dir)) { [void][IO.Directory]::CreateDirectory($Dir) }
        if ([IO.Directory]::Exists($Dir)) { return '' }
        return "$Dir is not a directory"
    } catch {
        $e = $_.Exception
        if ($e -is [System.Management.Automation.MethodInvocationException] -and $e.InnerException) { $e = $e.InnerException }
        return ('{0} not created ({1})' -f $Dir, ($e.Message -replace '\s+', ' '))
    }
}

function Exit-BuildGuardPathRefused([string]$Label, [string]$Option, [string]$Value, [string]$Why) {
    # r9: a caller path the guard cannot use is a typed refusal (exit 2, usage), bounded like every typed line. The caller gives
    # back whatever it took first.
    Write-BuildGuardTyped ('BUILD_GUARD_PATH_REFUSED label={0} option={1} value={2} reason={3} utc={4}' -f $Label, $Option, ($Value -replace '[\x00-\x1f]', '?'), $Why, [DateTime]::UtcNow.ToString('o'))
    exit 2
}

function Get-BuildGuardLockPath([hashtable]$Options, [string]$Label) {
    # r9: -LockPath through Resolve-BuildGuardPath; one that names no file-system file with a parent directory is refused before
    # anything is taken.
    $lock = Resolve-BuildGuardPath $Options.LockPath -NeedParent
    if ($lock.Why) { Exit-BuildGuardPathRefused $Label 'LockPath' $Options.LockPath $lock.Why }
    # A directory is never a lock (r12, adversary d4a586f2-A2): an old empty one read as an unreadable stale lock, was deleted
    # and replaced by the lock file, and the release then deleted that.
    if ([IO.Directory]::Exists($lock.Full)) { Exit-BuildGuardPathRefused $Label 'LockPath' $Options.LockPath 'it is a directory, not a lock file' }
    return $lock
}

function Add-BuildGuardLogLine([string]$Path, [string]$Line, [Text.Encoding]$Encoding) {
    # LEDGER-APPEND-ATOMIC-BUILD-LOGS-1: pwsh 7 Add-Content opens FileMode.Append, which records EOF as the
    # stream's own offset, so two concurrent writers overwrite each other's line (measured ~14 % lost across 6
    # writers). FILE_APPEND_DATA only (no WRITE_DATA) makes the OS append at the current end of file atomically.
    # Same bytes as before: the line, then the platform newline, no BOM.
    $full = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
    $bytes = $Encoding.GetBytes($Line + [Environment]::NewLine)
    $fs = [IO.FileSystemAclExtensions]::Create([IO.FileInfo]::new($full), [IO.FileMode]::OpenOrCreate, [Security.AccessControl.FileSystemRights]::AppendData, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete), 4096, [IO.FileOptions]::None, $null)
    try { $fs.Write($bytes, 0, $bytes.Length); $fs.Flush() } finally { $fs.Dispose() }
}

function ConvertTo-BuildGuardUtc($Value) {
    try { return ([datetime]$Value).ToUniversalTime().ToString('o') } catch { return [string]$Value }
}

function Get-BuildGuardMemory([hashtable]$Options) {
    # Returns @{ PhysGB; CommitGB }. A probe that cannot be read reports 0 (fail closed, like dispatch-lane).
    # r7 (a34e2098-A1): this runs while the machine heavy slot is held, so no cmdlet here may write an error record (the host
    # renders it to stderr synchronously, past the bounded writer): each one stops and is caught, or is silenced and reported.
    $ErrorActionPreference = 'Stop'
    if ($Options.MemoryProbeFile) {
        try { $raw = Get-Content -LiteralPath $Options.MemoryProbeFile -Raw } catch {
            Write-BuildGuardLog ('memory probe unreadable ({0}): reads 0 (fail closed)' -f ($_.Exception.Message -replace '\s+', ' '))
            return @{ PhysGB = 0.0; CommitGB = 0.0 }
        }
        $samples = @(if ($null -ne $raw) { $raw | ConvertFrom-Json })
        if ($samples.Count -eq 0) { return @{ PhysGB = 0.0; CommitGB = 0.0 } }
        $i = [math]::Min($script:BuildGuardProbeIndex, $samples.Count - 1)
        $script:BuildGuardProbeIndex++
        # A sample without a field reads 0 (fail closed), in a strict-mode host too (r6 sol B2 sweep).
        return @{ PhysGB = [double](Get-BuildGuardJsonField $samples[$i] 'freePhysGB'); CommitGB = [double](Get-BuildGuardJsonField $samples[$i] 'freeCommitGB') }
    }
    # ONE clock read, the last thing before the probe call, gives both the timeout and the go/no-go (adversary c8a3bc0d-A1).
    $cimSec = Get-BuildGuardCimTimeoutSec $Options
    if ($cimSec -lt 1) {
        Write-BuildGuardLog 'memory probe skipped (the admission deadline has passed): reads 0 (fail closed)'
        return @{ PhysGB = 0.0; CommitGB = 0.0 }
    }
    $os = Get-CimInstance Win32_OperatingSystem -OperationTimeoutSec $cimSec -ErrorAction SilentlyContinue
    if (-not $os) {
        Write-BuildGuardLog 'memory probe unreadable (Win32_OperatingSystem returned nothing): reads 0 (fail closed)'
        return @{ PhysGB = 0.0; CommitGB = 0.0 }
    }
    return ConvertTo-BuildGuardMemory -FreePhysicalKiB $os.FreePhysicalMemory -FreeVirtualKiB $os.FreeVirtualMemory
}

function ConvertTo-BuildGuardMemory {
    # PhysGB / CommitGB are rounded to 2 decimals: they are the floor check and the display, as before. RawPhysGB is the same figure
    # unrounded, which the job count scales to: 19.999999 GiB rounds to 20 and bought one job more than 2.5 GB each allows
    # (adversary 34f0c9c4-A1). The floor check keeps its rounded compare (a base behaviour, advisory A3, out of this card).
    param([double]$FreePhysicalKiB, [double]$FreeVirtualKiB)
    return @{
        PhysGB    = [math]::Round($FreePhysicalKiB / 1MB, 2)
        CommitGB  = [math]::Round($FreeVirtualKiB / 1MB, 2)
        RawPhysGB = [double]($FreePhysicalKiB / 1MB)
    }
}

function Get-BuildGuardJobsFreeGB($Mem) {
    # The free physical GB the job count scales to: the unrounded sample when the probe gave one (the live path), else PhysGB (a seam file).
    if ($Mem -is [hashtable] -and $Mem.ContainsKey('RawPhysGB') -and $null -ne $Mem['RawPhysGB']) { return [double]$Mem['RawPhysGB'] }
    return [double]$Mem.PhysGB
}

function Resolve-BuildGuardCimTimeoutSec {
    # Pure. A CIM probe's timeout is what is left of the admission deadline, whole seconds rounded up: the probe cmdlet takes whole
    # seconds, and 0 would mean the default. At least 1, at most the fixed 30 s ($script:BuildGuardCimTimeoutSec, the bound a
    # call with no positive deadline keeps). adversary e4fa3319-A1: a fixed 30 s let one slow probe outlast a 0.6 s deadline.
    # (The cmdlet's own timeout is in whole seconds, so a deadline with less than a second left still gives it 1 s: the gate refuses after.)
    # 0 means the deadline has PASSED and the probe must not start (adversary 95501547-A1, 5f29e404-A1): the check and the timeout come from
    # this one clock read, so a probe never starts after a read that saw expiry. The caller reads the probe as unreadable (fails closed).
    param($DeadlineUtc, [DateTime]$NowUtc)
    $max = [int]$script:BuildGuardCimTimeoutSec
    if ($null -eq $DeadlineUtc) { return $max }
    $leftMs = ([DateTime]$DeadlineUtc - $NowUtc).TotalMilliseconds
    if ([double]::IsNaN($leftMs)) { return $max }
    if ($leftMs -le 0) { return 0 }
    $sec = [math]::Ceiling($leftMs / 1000.0)
    if ($sec -lt 1) { return 1 }
    if ($sec -gt $max) { return $max }
    return [int]$sec
}

function Get-BuildGuardUtcNow {
    # The one clock the CIM probe gate reads (a test seam: a test redefines it to pause or jump the clock between two reads).
    return [DateTime]::UtcNow
}

function Get-BuildGuardCimDeadline($Options) {
    if ($Options -is [hashtable] -and $Options.ContainsKey('DeadlineUtc')) { return $Options['DeadlineUtc'] }
    return $null
}

function Get-BuildGuardCimTimeoutSec($Options) {
    # ONE clock read decides both the timeout and whether the probe may start (0 = it may not): see Resolve-BuildGuardCimTimeoutSec.
    return Resolve-BuildGuardCimTimeoutSec -DeadlineUtc (Get-BuildGuardCimDeadline $Options) -NowUtc (Get-BuildGuardUtcNow)
}

function Resolve-BuildGuardActualProcessors {
    # Pure. [Environment]::ProcessorCount honours DOTNET_PROCESSOR_COUNT, so an inherited variable can read 64 on a 4 processor host
    # (adversary ff409d9f-A1). The host count is the LOWER of it and the OS's own figure; $OsCount = $null means the OS figure could
    # not be read, which fails closed to the old default of 4 (or fewer, when the environment's count is lower).
    param([int]$EnvironmentCount, $OsCount)
    $n = [math]::Max(1, $EnvironmentCount)
    if ($null -eq $OsCount -or [int]$OsCount -le 0) { return [int][math]::Min($n, 4) }
    return [int][math]::Min($n, [int]$OsCount)
}

function Get-BuildGuardActualProcessors([hashtable]$Options) {
    # Stop-scoped like the other probes that run under both slots: a figure that cannot be read is $null, never an error record.
    $ErrorActionPreference = 'Stop'
    $os = $null
    try {
        $cimSec = Get-BuildGuardCimTimeoutSec $Options
        if ($cimSec -ge 1) {
            $cs =Get-CimInstance Win32_ComputerSystem -OperationTimeoutSec $cimSec -ErrorAction SilentlyContinue
            if ($cs) { $os = [int]$cs.NumberOfLogicalProcessors }
        }
    } catch { $os = $null }
    return Resolve-BuildGuardActualProcessors -EnvironmentCount ([Environment]::ProcessorCount) -OsCount $os
}

function Test-BuildGuardJobSeam {
    # adversary 656d1dde-A1: the job-input seam is ONE explicit test-only switch, the environment variable MLV_BUILD_GUARD_TEST_SEAM=1
    # (tests/coordination/test_build_guard.py sets it for every guard it starts). A command-line file parameter (-MemoryProbeFile,
    # -ProcessTableFile) is NOT the switch: a caller on the public path could pass any non-empty file and so turn the tightening off.
    return ([string][Environment]::GetEnvironmentVariable('MLV_BUILD_GUARD_TEST_SEAM') -eq '1')
}

function Resolve-BuildGuardJobInputs {
    # A2 (adversary 34f0c9c4, 656d1dde-A1): -HostLogicalProcessors and -PerJobPeakGB are test seams. Beside the explicit test-only switch
    # (Test-BuildGuardJobSeam) they are taken as given. Everywhere else, the public path included, whatever probe files it passes, they can
    # only TIGHTEN: processors never above the host's own count, the per-job budget never below the measured 2.5 GB. A zero or negative
    # value is "not given".
    param([hashtable]$Options, [int]$ActualProcessors)
    $seam = Test-BuildGuardJobSeam
    $procs = $ActualProcessors
    if ($Options.ContainsKey('HostLogicalProcessors') -and $null -ne $Options['HostLogicalProcessors']) {
        $given = [int]$Options['HostLogicalProcessors']
        if ($given -gt 0) { $procs = if ($seam) { $given } else { [math]::Min($given, $ActualProcessors) } }
    }
    $perJob = 2.5
    if ($Options.ContainsKey('PerJobPeakGB') -and $null -ne $Options['PerJobPeakGB']) {
        $given = [double]$Options['PerJobPeakGB']
        if ($given -gt 0) { $perJob = if ($seam) { $given } else { [math]::Max($given, 2.5) } }
    }
    return @{ Procs = [int]$procs; PerJobGB = [double]$perJob }
}

# BUILD-GUARD-JOBS-SCALE-TO-HOST-1: the make job count scales to the host instead of a fixed 4 (2 beside another compiler).
#   jobs = clamp(min(logical processors, floor(free physical GB / per-job GB)), 2, cap)    no other compiler live
#   jobs = max(2, floor(that / 2))                                                         another cc1plus / mingw32-make live
# PER-JOB BUDGET 2.5 GB. The measured part is 1.5 GB: the largest cc1plus on the 2026-10-12 VIRTUAL-TEN incident, System Event 2004 at
# 16:54:14Z, which listed cc1plus 1.5 GB + 1.0 GB (subject-ledger.md 2026-10-12 hub-chat swarm finding), and two live samples of one cc1plus
# at 1.45 and 1.4 GiB (SESSION-HANDOFF.md). That is the biggest SEEN, not a sampled whole-build peak, so a conservative 1.0 GB goes on top for
# the as/ld/cmd children that run beside it and for a heavier translation unit. OPEN measure-cc1plus-peak card=owed: replace the constant with
# a sampled peak (PeakWorkingSet over a whole -j build) and drop the headroom.
# CAP 16: this host has 16 physical cores (32 SMT threads, which add far less than 2x for compiler work), and a build at the cap still leaves
# the other half of the threads to the lanes that run tests and agents on the same machine.
# A caller's -RequestedJobs still only LOWERS the result (see Invoke-BuildGuard); the memory floor, both slots and -ExemptReason are untouched.
# LIMITS ARE LITERALS (BUILD-SLOT-SCALE-TO-HOST-1 r3, adversary bc7014fd-A2): per-job 2.5 GB, cap 16, minimum 2, and 4 jobs (or processors)
# when a figure is unknown (the old fixed default) are written as literals where they are used, never script variables: in Library mode
# a caller that froze such a variable (ReadOnly) before dot-sourcing kept its own value, because the guard's assignment failed
# nonterminating. The same holds for the slot limits below. The same rule as the one-week heavy-slot cap (adversary c0a8936e-A1).

function Get-BuildGuardJobChoice {
    # A pure function of (logical processors, free physical GB, another compiler live, per-job GB, cap): no host read, no I/O.
    # $FreePhysGB = $null means "unknown" and bounds the count at the old default of 4. Returns Jobs, Bound (threads | memory | cap | min)
    # and the inputs, so a receipt shows why.
    # BUILD-SLOT-SCALE-TO-HOST-1: $Slots = N build slots. N > 1 divides the host share by N (threads, free memory and the cap; see header
    # item 3) and the peer halving does not apply again. N <= 1 is the single-build count, unchanged.
    param([int]$LogicalProcessors, $FreePhysGB, [bool]$PeersLive, [double]$PerJobGB = 2.5, [int]$Cap = 16, [int]$Slots = 1)
    $ErrorActionPreference = 'Stop'
    $min = 2
    if (-not ($PerJobGB -gt 0)) { $PerJobGB = 2.5 }
    $share = [math]::Max(1, $Slots)
    if ($share -gt 1) { $Cap = [int][math]::Floor($Cap / $share) }
    if ($Cap -lt $min) { $Cap = $min }
    $hostProcs = [math]::Max(1, $LogicalProcessors)
    $procs = if ($share -gt 1) { [int][math]::Max(1, [math]::Floor($hostProcs / $share)) } else { $hostProcs }
    if ($null -eq $FreePhysGB) {
        $memJobs = 4
    } else {
        $free = [double]$FreePhysGB
        if ([double]::IsNaN($free) -or $free -lt 0) { $free = 0.0 }
        $memJobs = [int][math]::Min([double]([int]::MaxValue), [math]::Floor($free / $share / $PerJobGB))
    }
    $jobs = [math]::Min($procs, $memJobs)
    $bound = if ($procs -le $memJobs) { 'threads' } else { 'memory' }
    if ($jobs -gt $Cap) { $jobs = $Cap; $bound = 'cap' }
    if ($jobs -lt $min) { $jobs = $min; $bound = 'min' }
    if ($PeersLive -and $share -le 1) {
        $jobs = [int][math]::Floor($jobs / 2)
        if ($jobs -lt $min) { $jobs = $min; $bound = 'min' }
    }
    return @{ Jobs = [int]$jobs; Bound = $bound; Procs = $hostProcs; ShareProcs = $procs; PerJobGB = $PerJobGB; Cap = $Cap; PeersLive = $PeersLive; Slots = $share }
}

# BUILD-SLOT-SCALE-TO-HOST-1: N build slots (header item 2). 8 logical processors per slot, at most 8 slots (the override's range too).
# Both are literals where they are used (r3, adversary bc7014fd-A2; see LIMITS ARE LITERALS above): 8 per slot, 1..8 slots.

function Resolve-BuildGuardSlotCount {
    # Pure. N = max(1, min(floor(procs / 8), floor(free GB / per-build floor))), at most 8. Unknown free memory ($FreePhysGB = $null)
    # gives one slot (fail closed); a floor that is not positive (a caller turned the floor off) leaves only the processor bound.
    param([int]$LogicalProcessors, $FreePhysGB, [double]$FloorGB)
    $byProcs = [int][math]::Floor([math]::Max(0, $LogicalProcessors) / 8)
    if ($null -eq $FreePhysGB) {
        $byMem = 1
    } elseif (-not ($FloorGB -gt 0)) {
        $byMem = 8
    } else {
        $free = [double]$FreePhysGB
        if ([double]::IsNaN($free) -or $free -lt 0) { $free = 0.0 }
        $byMem = [int][math]::Min(8.0, [math]::Floor($free / $FloorGB))
    }
    $n = [math]::Min($byProcs, $byMem)
    if ($n -lt 1) { $n = 1 }
    if ($n -gt 8) { $n = 8 }
    return @{ Slots = [int]$n; ByProcs = $byProcs; ByMemory = $byMem }
}

function Resolve-BuildGuardSlotOverride {
    # Pure. The explicit slot count: the parameter (Options.BuildSlots) when it is not blank, else the environment value. Only a whole
    # number of ASCII digits in 1..8 counts. Anything else returns Slots = 0 (use the computed N) and the one typed line to print; a
    # refused parameter never falls through to the environment (fail closed means the computed N, not another source).
    param($ParamValue, $EnvValue)
    $source = ''
    $raw = ''
    if ($null -ne $ParamValue -and ([string]$ParamValue).Trim()) { $source = 'param'; $raw = [string]$ParamValue }
    elseif ($null -ne $EnvValue -and ([string]$EnvValue).Trim()) { $source = 'env'; $raw = [string]$EnvValue }
    if (-not $source) { return @{ Slots = 0; Source = ''; Refused = '' } }
    $text = $raw.Trim()
    $why = ''
    if ($text -notmatch '^[0-9]{1,9}$') { $why = 'not-a-whole-number' }
    elseif ([int]$text -lt 1 -or [int]$text -gt 8) { $why = 'out-of-range' }
    if ($why) {
        $line = 'BUILD_SLOTS_OVERRIDE_REFUSED source={0} value={1} reason={2} range=1..8 using=computed utc={3}' -f $source, ($raw -replace '[\x00-\x1f]', '?'), $why, [DateTime]::UtcNow.ToString('o')
        return @{ Slots = 0; Source = $source; Refused = $line }
    }
    return @{ Slots = [int]$text; Source = $source; Refused = '' }
}

function Get-BuildSlotPath([string]$LockPath, [int]$Index) {
    # Slot k beside the (already resolved, full) legacy lock path: build-slot.lock -> build-slot-<k>.lock. [IO.Path] only, never a cmdlet.
    $dir = [IO.Path]::GetDirectoryName($LockPath)
    $name = '{0}-{1}{2}' -f [IO.Path]::GetFileNameWithoutExtension($LockPath), $Index, [IO.Path]::GetExtension($LockPath)
    return [IO.Path]::Combine($dir, $name)
}

function Get-BuildGuardSlotFloorGB([hashtable]$Options) {
    # r4 (fable B2): the per-build memory the slot count divides the free sample by: the larger of the memory floor and what one build costs at
    # the 2-job minimum (2 x the per-job GB Resolve-BuildGuardJobInputs picks: the measured 2.5 outside the test seam, only ever raised there).
    # A floor that is not a number reads as 0. Pure but for that one read of the seam switch.
    $floor = 0.0
    try { $floor = [double]$Options['MinFreePhysGB'] } catch { $floor = 0.0 }
    if ([double]::IsNaN($floor)) { $floor = 0.0 }
    $perJob = (Resolve-BuildGuardJobInputs -Options $Options -ActualProcessors 1).PerJobGB
    return [math]::Max($floor, 2.0 * [double]$perJob)
}

function Get-BuildGuardSlotProcs([hashtable]$Options) {
    # The processor count the slot count scales to, read like Get-BuildGuardJobs reads it: the test seam's count as given, else the host's
    # (the lower of .NET's and the OS's). r2 adversary a0ef2b66-A3: outside the seam N is the HOST's count, never a tightened
    # -HostLogicalProcessors: a lower count gave a smaller N and so a LARGER per-build share. The job count still reads the tightened
    # count, so -HostLogicalProcessors only tightens jobs.
    $seamGiven = (Test-BuildGuardJobSeam) -and [int]$Options['HostLogicalProcessors'] -gt 0
    if (-not $seamGiven) { return Get-BuildGuardActualProcessors $Options }
    return (Resolve-BuildGuardJobInputs -Options $Options -ActualProcessors ([Environment]::ProcessorCount)).Procs
}

function Get-BuildGuardProcessTable([hashtable]$Options) {
    # The process table: the seam file (Options.ProcessTableFile) or Win32_Process bounded by the admission deadline. ONE probe site,
    # shared by the peer census (Get-BuildGuardJobs) and the holder-ancestry proof (Test-BuildGuardDescendsFrom, r6 sol B3).
    # It runs while both slots are held: Stop-scoped, and a table that cannot be read is logged (r7, a34e2098-A1).
    $ErrorActionPreference = 'Stop'
    if ($Options.ProcessTableFile) {
        try { $raw = Get-Content -LiteralPath $Options.ProcessTableFile -Raw } catch {
            Write-BuildGuardLog ('process table unreadable ({0}): no peers counted' -f ($_.Exception.Message -replace '\s+', ' '))
            $raw = $null
        }
        # Each row is read field by field, so a row without one reads $null in a strict-mode host too (r6 sol B2 sweep).
        # An empty file reads $null, which ConvertFrom-Json refuses: that is an empty table, as before.
        $table = @($(if ($null -ne $raw) { $raw | ConvertFrom-Json }) | ForEach-Object {
                $r = $_
                [pscustomobject]@{ ProcessId = Get-BuildGuardJsonField $r 'ProcessId'; ParentProcessId = Get-BuildGuardJsonField $r 'ParentProcessId'
                    Name = Get-BuildGuardJsonField $r 'Name'; CreationDate = Get-BuildGuardJsonField $r 'CreationDate' }
            })
    } else {
        $cimSec = Get-BuildGuardCimTimeoutSec $Options
        if ($cimSec -lt 1) {
            $table = @()
            Write-BuildGuardLog 'process table skipped (the admission deadline has passed): no peers counted'
        } else {
            $table = @(Get-CimInstance Win32_Process -OperationTimeoutSec $cimSec -ErrorAction SilentlyContinue |
                Select-Object ProcessId, ParentProcessId, Name, CreationDate)
            if ($table.Count -eq 0) { Write-BuildGuardLog 'process table unreadable (Win32_Process returned nothing): no peers counted' }
        }
    }
    return , $table
}

function Get-BuildGuardJobs([hashtable]$Options, [int]$SelfPid) {
    # Scaled to the host (see Get-BuildGuardJobChoice); halved when another live cc1plus / mingw32-make exists. Peers are pid@startUtc.
    # It runs while both slots are held: Stop-scoped, and a table that cannot be read is logged (r7, a34e2098-A1).
    $ErrorActionPreference = 'Stop'
    $table = Get-BuildGuardProcessTable $Options
    # This process and its ancestors are not peers (a guard launched from make must not downgrade itself).
    $ancestors = New-Object 'System.Collections.Generic.HashSet[int]'
    [void]$ancestors.Add($SelfPid)
    $cursor = $SelfPid
    for ($depth = 0; $depth -lt 32; $depth++) {
        $row = $table | Where-Object { [int]$_.ProcessId -eq $cursor } | Select-Object -First 1
        if (-not $row -or -not $row.ParentProcessId) { break }
        $cursor = [int]$row.ParentProcessId
        if (-not $ancestors.Add($cursor)) { break }
    }
    $peers = @($table | Where-Object {
            $_.Name -match '^(cc1plus|mingw32-make)(\.exe)?$' -and -not $ancestors.Contains([int]$_.ProcessId)
        } | ForEach-Object { '{0}@{1}' -f [int]$_.ProcessId, (ConvertTo-BuildGuardUtc $_.CreationDate) })
    # The inputs: the seam (a positive -HostLogicalProcessors / -PerJobPeakGB) or the live host. [Environment]::ProcessorCount is a plain
    # property read (no cmdlet, so no error record can reach stderr while both slots are held).
    # The OS is asked for its processor count only when the answer can matter: a test seam that also gives the count is taken as given.
    $seamGiven = (Test-BuildGuardJobSeam) -and [int]$Options['HostLogicalProcessors'] -gt 0
    $actual = if ($seamGiven) { [Environment]::ProcessorCount } else { Get-BuildGuardActualProcessors $Options }
    $inputs = Resolve-BuildGuardJobInputs -Options $Options -ActualProcessors $actual
    $procs = $inputs.Procs
    $perJob = $inputs.PerJobGB
    # Free memory is the admission sample Invoke-BuildGuard just took; a caller that gave none leaves it unknown.
    $free = $null
    if ($Options.ContainsKey('JobsFreePhysGB') -and $null -ne $Options['JobsFreePhysGB']) { $free = [double]$Options['JobsFreePhysGB'] }
    # The N build slots in force at admission (BUILD-SLOT-SCALE-TO-HOST-1); a caller that gave none is one slot, as before.
    $slots = 1
    if ($Options.ContainsKey('SlotCount') -and $null -ne $Options['SlotCount']) { $slots = [math]::Max(1, [int]$Options['SlotCount']) }
    $c = Get-BuildGuardJobChoice -LogicalProcessors $procs -FreePhysGB $free -PeersLive ($peers.Count -gt 0) -PerJobGB $perJob -Cap 16 -Slots $slots
    $c.Reason = if ($peers.Count -gt 0) { 'peer-build' } else { 'default' }
    $c.Peers = @($peers)
    return $c
}

function Test-BuildGuardOwnerAlive([int]$OwnerPid, [long]$StartTicks) {
    $p = Get-Process -Id $OwnerPid -ErrorAction SilentlyContinue
    if (-not $p) { return $false }
    try { $actual = $p.StartTime.ToUniversalTime().Ticks } catch { return $true }   # cannot read start time: assume alive
    return ([math]::Abs($actual - $StartTicks) -le [TimeSpan]::FromSeconds(2).Ticks)
}

# r6 sol B4: the read of one slot file (stat, open, read, age) as ONE self-contained script made only of .NET calls. With an admission
# deadline it runs in a runspace of its own and the caller waits at most what is left of the deadline (Read-BuildGuardLockFile): a read
# that stalls (a slow UNC LockPath) can then no longer hold the local slot mutex and the machine heavy slot past the deadline. It only
# READS: the stale-lock decision and the delete stay on the caller's thread, under the mutex, so a read that is abandoned can never
# delete a slot a successor created after the mutex went back. $DelayMs is the test stall (MLV_BUILD_GUARD_TEST_SCAN_STALL, seam only).
$script:BuildGuardScanRunspace = $null
$script:BuildGuardLockReadSource = @'
param($Path, $DelayMs)
$r = @{ IsDir = $false; Exists = $true; Readable = $true; Text = ''; Age = 0.0 }
if ($DelayMs -gt 0) { [Threading.Thread]::Sleep([int]$DelayMs) }
if ([IO.Directory]::Exists($Path)) { $r.IsDir = $true; return $r }
$fs = $null
try { $fs = [IO.FileStream]::new($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]'ReadWrite, Delete') }
catch [IO.FileNotFoundException] { $r.Exists = $false; return $r }
catch [IO.DirectoryNotFoundException] { $r.Exists = $false; return $r }
catch { $r.Readable = $false }
if ($fs) {
    try { $sr = [IO.StreamReader]::new($fs, $true); $r.Text = [string]$sr.ReadToEnd() } catch { $r.Readable = $false } finally { $fs.Dispose() }
}
try { $r.Age = ([DateTime]::UtcNow - [IO.File]::GetLastWriteTimeUtc($Path)).TotalSeconds } catch { $r.Age = 0.0 }
return $r
'@

function Get-BuildGuardScanStallMs([string]$Path) {
    # Test seam only (MLV_BUILD_GUARD_TEST_SEAM=1): MLV_BUILD_GUARD_TEST_SCAN_STALL = "<file name>=<ms>;..." stalls the read of that file
    # inside the read script, as a slow network share would. No other source: nothing outside the seam can slow a read.
    if (-not (Test-BuildGuardJobSeam)) { return 0 }
    $spec = [string][Environment]::GetEnvironmentVariable('MLV_BUILD_GUARD_TEST_SCAN_STALL')
    $leaf = [IO.Path]::GetFileName($Path)
    foreach ($part in ($spec -split ';')) {
        $kv = $part -split '=', 2
        $ms = 0
        if ($kv.Count -eq 2 -and $kv[0].Trim() -ceq $leaf -and [int]::TryParse($kv[1].Trim(), [ref]$ms) -and $ms -gt 0) { return $ms }
    }
    return 0
}

function Resolve-BuildGuardScanBudgetMs {
    # Pure. What is left of the admission deadline in whole milliseconds, rounded up: 0 once it has passed (the read must not start).
    # $DeadlineUtc = $null is no deadline: $null is returned (an unbounded read, as before).
    param($DeadlineUtc, [DateTime]$NowUtc)
    if ($null -eq $DeadlineUtc) { return $null }
    $left = ([DateTime]$DeadlineUtc - $NowUtc).TotalMilliseconds
    if ([double]::IsNaN($left) -or $left -le 0) { return 0 }
    return [int][math]::Min([math]::Ceiling($left), [double][int]::MaxValue)
}

function Read-BuildGuardLockFile([string]$Path, $DeadlineUtc) {
    # @{ Status = 'ok' | 'timeout'; IsDir; Exists; Readable; Text; Age }. 'timeout': the deadline passed before or during the read. The
    # worker is then abandoned (its runspace is dropped so the next read gets a fresh one) and nothing it does later is acted on.
    $delayMs = Get-BuildGuardScanStallMs $Path
    $budget = Resolve-BuildGuardScanBudgetMs -DeadlineUtc $DeadlineUtc -NowUtc ([DateTime]::UtcNow)
    if ($null -eq $budget) {
        $r = & ([scriptblock]::Create($script:BuildGuardLockReadSource)) $Path $delayMs
        $r.Status = 'ok'
        return $r
    }
    if ($budget -le 0) { return @{ Status = 'timeout' } }
    try {
        if ($null -eq $script:BuildGuardScanRunspace) {
            $rs = [runspacefactory]::CreateRunspace()
            $rs.Open()
            $script:BuildGuardScanRunspace = $rs
            # Opening it took time of its own: the wait is what is left NOW.
            $budget = Resolve-BuildGuardScanBudgetMs -DeadlineUtc $DeadlineUtc -NowUtc ([DateTime]::UtcNow)
            if ($budget -le 0) { return @{ Status = 'timeout' } }
        }
        $ps = [powershell]::Create($script:BuildGuardScanRunspace)
        [void]$ps.AddScript($script:BuildGuardLockReadSource).AddArgument($Path).AddArgument($delayMs)
        $ar = $ps.BeginInvoke()
        if (-not $ar.AsyncWaitHandle.WaitOne($budget)) {
            # A blocked read holds its pipeline: this runspace is never used again.
            $script:BuildGuardScanRunspace = $null
            try { [void]$ps.BeginStop($null, $null) } catch { }
            return @{ Status = 'timeout' }
        }
        $out = @($ps.EndInvoke($ar))
        $ps.Dispose()
        if ($out.Count -ge 1 -and $out[-1] -is [hashtable]) { $r = $out[-1]; $r.Status = 'ok'; return $r }
    } catch {
        Write-BuildGuardLog ('lock read worker failed ({0}): {1} read as unreadable' -f ($_.Exception.Message -replace '\s+', ' '), $Path)
    }
    return @{ Status = 'ok'; IsDir = $false; Exists = $true; Readable = $false; Text = ''; Age = 0.0 }
}

function Initialize-BuildGuardScanRunspace {
    # Opens (and warms with one trivial script) the runspace the bounded reads use, BEFORE the admission deadline starts counting: on a
    # loaded host that start-up took over a second, which a short deadline would otherwise spend before the first read. Never throws; a
    # runspace that cannot be made leaves the reads to try again (and fail closed as unreadable) inside their own budget.
    if ($null -ne $script:BuildGuardScanRunspace) { return }
    try {
        $rs = [runspacefactory]::CreateRunspace()
        $rs.Open()
        $ps = [powershell]::Create($rs)
        [void]$ps.AddScript('1')
        [void]$ps.Invoke()
        $ps.Dispose()
        $script:BuildGuardScanRunspace = $rs
    } catch { $script:BuildGuardScanRunspace = $null }
}

function Close-BuildGuardScanRunspace {
    # Best effort, never throws; a runspace dropped after a timeout was already set to $null, and is left to the process exit.
    $rs = $script:BuildGuardScanRunspace
    $script:BuildGuardScanRunspace = $null
    if ($rs) { try { $rs.Dispose() } catch { } }
}

function Get-BuildSlotLockState([string]$Path, $DeadlineUtc = $null) {
    # One slot (or the legacy lock) under the slot mutex: @{ Free; Held; Refused }. A stale lock (unreadable and older than 60 s,
    # expired, or its owner dead) is reclaimed here and the slot is free; one that cannot be removed is a slot still in use, logged.
    # Called only by Invoke-BuildSlotAcquire, inside its Stop scope and its mutex.
    # r6 sol B4: with a $DeadlineUtc the read of the file is bounded by it (Read-BuildGuardLockFile); a read that outlasts it comes
    # back @{ TimedOut = $true } and the caller refuses admission, giving both holds back at the deadline.
    $ErrorActionPreference = 'Stop'
    $file = Read-BuildGuardLockFile $Path $DeadlineUtc
    if ($file.Status -eq 'timeout') {
        return @{ Free = $false; Held = "scan-timeout: reading $Path outlasted the admission deadline"; Refused = ''; Slots = 0; Unreadable = $true; TimedOut = $true }
    }
    # One made after the path was checked is refused here, under the mutex, never reclaimed (r12, d4a586f2-A2).
    if ($file.IsDir) { return @{ Free = $false; Held = ''; Refused = "$Path is a directory, not a lock file" } }
    if (-not $file.Exists) { return @{ Free = $true; Held = ''; Refused = '' } }
    $info = $null
    # The record is read field by field and cast inside the catch (r6 sol B2 sweep): one that is not an object, lacks
    # its owner or holds a field that is not a number is unreadable (reclaimed once old), in a strict-mode host too,
    # never a throw.
    try {
        if (-not $file.Readable) { throw 'the lock cannot be read' }
        $rec = $file.Text | ConvertFrom-Json -ErrorAction Stop
        $recOwner = Get-BuildGuardJsonField $rec 'ownerPid'
        if ($recOwner) {
            $info = @{ ownerPid = [int]$recOwner; startTicks = [long](Get-BuildGuardJsonField $rec 'startTicks')
                expiresTicks = [long](Get-BuildGuardJsonField $rec 'expiresTicks'); label = [string](Get-BuildGuardJsonField $rec 'label'); slots = 0
                reserveGB = 0.0; admittedTicks = 0L }
            # The holder's N, when it is a whole number 1..8 written as one (adversary 4921c603-A3: [int]1.6 is 2); anything else is "not recorded".
            $s = Get-BuildGuardJsonText $rec 'slots'
            if ($s -match '^[1-8]$') { $info.slots = [int]$s }
            # r6 sol B1: the memory the holder planned (reserveGB) and when it was admitted. A value that is not a finite number in
            # 0..1024, or a missing one (an older guard's record), is "no reserve": it can only make a later guard less careful by the
            # amount that older guard never recorded, and its N is unknown, which already limits the count to 1.
            $rg = Get-BuildGuardJsonField $rec 'reserveGB'
            if (($rg -is [double] -or $rg -is [int] -or $rg -is [long]) -and -not [double]::IsNaN([double]$rg) -and [double]$rg -gt 0 -and [double]$rg -le 1024) { $info.reserveGB = [double]$rg }
            $at = Get-BuildGuardJsonField $rec 'admittedTicks'
            if ($at -is [long] -or $at -is [int]) { $info.admittedTicks = [long]$at }
        }
    } catch { $info = $null }
    $nowTicks = [DateTime]::UtcNow.Ticks
    $reclaim = ''
    if (-not $info -or -not $info.ownerPid) {
        # empty or half-written; a writer finishes in milliseconds, so only an old file is stale. One that vanished or
        # cannot be stat'ed now is not reclaimed on this poll (the next one sees it again).
        $age = [double]$file.Age
        if ($age -gt 60) { $reclaim = 'unreadable' }
    } elseif ($nowTicks -ge [long]$info.expiresTicks) {
        $reclaim = 'expired'
    } elseif (-not (Test-BuildGuardOwnerAlive -OwnerPid ([int]$info.ownerPid) -StartTicks ([long]$info.startTicks))) {
        $reclaim = 'owner-dead'
    }
    if (-not $reclaim) {
        # The expiry is shown only when it is a real instant (adversary d060c362-A3: a record any process can write held
        # expiresTicks = [long]::MaxValue, and the DateTime built from it threw outside every catch, so one bad slot file failed the guard).
        $exp = 'unreadable'
        if ($info -and $info.ownerPid) { try { $exp = [datetime]::new([long]$info.expiresTicks, 'Utc').ToString('o') } catch { $exp = 'unreadable' } }
        $held = if ($info -and $info.ownerPid) { 'pid={0} label={1} expiresUtc={2}' -f $info.ownerPid, $info.label, $exp } else { 'lock-being-written' }
        # The N its holder divided its job share by (adversary d060c362-A1); 0 = not recorded (a legacy guard's record has none).
        # A record that cannot be read at all (held open without a read share, or not yet whole) has an UNKNOWN N, which fails closed
        # to 1 (adversary 4921c603-A2): its holder may have taken the whole share. Invoke-BuildSlotAcquire applies that only to a numbered slot.
        $recSlots = 0
        $recReserve = 0.0
        $recAdmitted = 0L
        if ($info) { $recSlots = $info.slots; $recReserve = $info.reserveGB; $recAdmitted = $info.admittedTicks }
        return @{ Free = $false; Held = $held; Refused = ''; Slots = $recSlots; Unreadable = (-not $info); ReserveGB = $recReserve; AdmittedTicks = $recAdmitted }
    }
    Write-BuildGuardLog "reclaiming stale build slot ($reclaim): $Path"
    try { Remove-Item -LiteralPath $Path -Force -WhatIf:$false -Confirm:$false } catch {
        $why = $_.Exception.Message -replace '\s+', ' '
        Write-BuildGuardLog "stale build slot not removed ($reclaim): $Path ($why)"
        # r2 adversary a0ef2b66-A1: a slot still in use carries its N like a held one: the record's N, or, when the record could not be
        # read, an UNKNOWN N that limits the count to 1 (fail closed), so no guard joins a holder that may have taken the whole share.
        return @{ Free = $false; Held = "stale-lock-not-removed ($reclaim): $why"; Refused = ''; Slots = $(if ($info) { $info.slots } else { 0 }); Unreadable = (-not $info) }
    }
    return @{ Free = $true; Held = ''; Refused = '' }
}

function Invoke-BuildSlotAcquire([hashtable]$Options, [string]$Label, [int]$MutexWaitMs = 15000, [int]$SlotCount = 1) {
    # Returns @{ Acquired; Held; Ticket }. The whole read-check-reclaim-create runs under a named mutex so
    # two reclaimers cannot delete each other's fresh lock. BUILD-SLOT-SCALE-TO-HOST-1: under that one mutex it looks at the legacy
    # lock (Options.LockPath, an older guard's) and every slot file 1..8, counts the ones in use, and creates the first free slot
    # k <= $SlotCount only while fewer than $SlotCount are in use (header item 2). The mutex wait is what is left of the admission deadline when
    # the caller has one (r12, sol r11 B2 sibling: a fixed 15 s wait held the machine slot past a 0.6 s deadline).
    # It runs while the machine heavy slot is held, so it is Stop-scoped (r7, a34e2098-A1): an error record would be rendered
    # to stderr past the bounded writer. A failure that should refuse admission throws to Invoke-BuildGuard, whose finally
    # gives the heavy slot back first; a stale lock that cannot be removed is a slot still busy, logged.
    $ErrorActionPreference = 'Stop'
    # A lock directory that cannot be made is a path refusal, never a throw (r9, 2ab4b1b6-A1 class): Invoke-BuildGuard gives the
    # heavy slot back and prints it typed.
    $dir = [IO.Path]::GetDirectoryName([string]$Options.LockPath)
    if ($dir) {
        $why = New-BuildGuardDirectory $dir
        if ($why) { return @{ Acquired = $false; Held = ''; Refused = "lock directory $why" } }
    }
    $mutex = New-Object System.Threading.Mutex($false, $Options.MutexName)
    $got = $false
    try {
        try { $got = $mutex.WaitOne([math]::Max(0, $MutexWaitMs)) } catch [System.Threading.AbandonedMutexException] { $got = $true }
        if (-not $got) { return @{ Acquired = $false; Held = 'acquire-mutex-busy' } }
        $n = [math]::Min([math]::Max(1, $SlotCount), 8)
        $inUse = 0
        $helds = [System.Collections.Generic.List[string]]::new()
        # The legacy lock first: an older guard's live, unexpired hold is one slot in use (header item 2, LEGACY LOCK).
        # r6 sol B4: every file read below is bounded by the admission deadline when the caller has one (Options.DeadlineUtc).
        # A look is bounded by the later of the deadline and 1.5 s after it began (a literal): the one look after expiry that has always
        # decided between "busy" and "admitted late" still reads its files, and a read that stalls is still ended by a bound the caller can state.
        $dl = $null
        if ($Options.ContainsKey('DeadlineUtc') -and $null -ne $Options['DeadlineUtc']) {
            $dl = [DateTime]$Options['DeadlineUtc']
            $lookFloor = [DateTime]::UtcNow.AddMilliseconds(1500)
            if ($lookFloor -gt $dl) { $dl = $lookFloor }
        }
        # r6 sol B1: this build's planned memory and the sample it was planned from (set by Invoke-BuildGuard; none = not checked).
        $reserveGB = 0.0
        $freePhysGB = 0.0
        $freeCommitGB = 0.0
        if ($Options.ContainsKey('ReserveGB') -and $null -ne $Options['ReserveGB']) {
            $reserveGB = [double]$Options['ReserveGB']
            $freePhysGB = [double]$Options['AdmitFreePhysGB']
            $freeCommitGB = [double]$Options['AdmitFreeCommitGB']
        }
        $legacy = Get-BuildSlotLockState ([string]$Options.LockPath) $dl
        if ($legacy['TimedOut']) { return @{ Acquired = $false; Held = $legacy.Held; TimedOut = $true } }
        if ($legacy.Refused) { return @{ Acquired = $false; Held = ''; Refused = $legacy.Refused } }
        # adversary d060c362-A1: a holder took its job share assuming at most ITS N concurrent builds, so the limit is the smallest N
        # among this guard and every live holder that recorded one (a guard at N = 1 with 16 jobs admits nobody beside it).
        # r4 (sol B1): a holder whose N is UNKNOWN limits the count to 1: an older guard's record has none (it may have taken the whole
        # host share, -j16 with no compiler peer), and neither has a numbered slot whose record cannot be read or whose slots field is
        # missing or not a whole number 1..8. A divided-share build beside such a holder over-commits the host, so it waits for it.
        $limit = $n
        if (-not $legacy.Free) { $inUse++; $limit = 1; $helds.Add('legacy ' + $legacy.Held) }
        $index = 0
        # r6 sol B1: the memory the holders admitted within the ramp window (180 s, a literal) still have to allocate. A holder's planned
        # memory (reserveGB, its job count x the per-job budget, an upper bound taken at its admission) is not in the free-memory sample
        # until its compilers have started, so a second build that read the same sample would plan against memory the first one is about
        # to take. Past the window the holder's real use is in the sample and its reserve no longer counts.
        $outstanding = 0.0
        $nowTicks = [DateTime]::UtcNow.Ticks
        for ($k = 1; $k -le 8; $k++) {
            $st = Get-BuildSlotLockState (Get-BuildSlotPath ([string]$Options.LockPath) $k) $dl
            if ($st['TimedOut']) { return @{ Acquired = $false; Held = $st.Held; TimedOut = $true } }
            if ($st.Refused) { return @{ Acquired = $false; Held = ''; Refused = $st.Refused } }
            if ($st.Free) {
                if ($index -eq 0 -and $k -le $n) { $index = $k }
            } else {
                $inUse++
                if ([int]$st['Slots'] -ge 1) { if ([int]$st['Slots'] -lt $limit) { $limit = [int]$st['Slots'] } } else { $limit = 1 }
                if ($st['Unreadable']) { $limit = 1 }
                $helds.Add(('slot{0} {1}' -f $k, $st.Held))
                $ageTicks = $nowTicks - [long]$st['AdmittedTicks']
                if ([double]$st['ReserveGB'] -gt 0 -and $ageTicks -ge -50000000 -and $ageTicks -le 1800000000) { $outstanding += [double]$st['ReserveGB'] }
            }
        }
        if ($inUse -ge $limit -or $index -eq 0) {
            return @{ Acquired = $false; Held = ('{0} of {1} slots in use: {2}' -f $inUse, $limit, ($helds -join '; ')) }
        }
        if ($outstanding -gt 0 -and $reserveGB -gt 0) {
            $needGB = $outstanding + $reserveGB
            if ($freePhysGB -lt $needGB -or $freeCommitGB -lt $needGB) {
                return @{ Acquired = $false; Held = ('memory-committed: {0} GB planned by builds admitted in the last 180 s plus {1} GB for this one is more than {2} GB free physical / {3} GB free commit' -f [math]::Round($outstanding, 2), [math]::Round($reserveGB, 2), [math]::Round($freePhysGB, 2), [math]::Round($freeCommitGB, 2)) }
            }
        }
        $path = Get-BuildSlotPath ([string]$Options.LockPath) $index
        $self = Get-Process -Id $PID
        $startTicks = $self.StartTime.ToUniversalTime().Ticks
        $record = [ordered]@{
            ownerPid     = $PID
            startTicks   = $startTicks
            startUtc     = $self.StartTime.ToUniversalTime().ToString('o')
            expiresTicks = [DateTime]::UtcNow.AddMinutes($Options.LockExpiryMinutes).Ticks
            label        = $Label
            host         = $env:COMPUTERNAME
            slots        = $n
            reserveGB    = [math]::Round([math]::Min([math]::Max($reserveGB, 0.0), 1024.0), 2)
            admittedTicks = [DateTime]::UtcNow.Ticks
        }
        $bytes = [System.Text.Encoding]::ASCII.GetBytes(($record | ConvertTo-Json -Compress))
        try {
            $fs = [System.IO.File]::Open($path, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::Read)
            try { $fs.Write($bytes, 0, $bytes.Length); $fs.Flush() } finally { $fs.Dispose() }
        } catch [System.IO.IOException] {
            return @{ Acquired = $false; Held = 'lock-created-by-another-process' }
        } catch [System.UnauthorizedAccessException] {
            # A lock another guard is still deleting refuses CreateNew this way: busy for this poll, never a throw (r9).
            return @{ Acquired = $false; Held = 'lock-create-denied: ' + ($_.Exception.Message -replace '\s+', ' ') }
        }
        return @{ Acquired = $true; Held = ''; Ticket = @{ Path = $path; Index = $index; OwnerPid = $PID; StartTicks = $startTicks; MutexName = $Options.MutexName } }
    } finally {
        if ($got) { $mutex.ReleaseMutex() }
        $mutex.Dispose()
    }
}

function Remove-BuildSlot($Ticket) {
    # Release only a lock that is still ours (pid + start time), never a successor's. The read, compare and
    # delete run under the same mutex as acquire, so a contender cannot reclaim an expired lock and create its
    # own between our read and our delete. If the mutex stays busy, the lock is left: once this process exits
    # it is reclaimable as owner-dead.
    if (-not $Ticket) { return }
    # The mutex is opened inside the try too (r6b adversary A1): a name taken by another kernel object throws here, and a
    # release never throws past its caller, which still has the machine heavy slot to give back.
    # Stop-scoped (r7, a34e2098-A1): a delete that fails (the lock held open without a Delete share) used to write an error
    # record, which the host rendered to an undrained stderr before the heavy-slot stop. Now it is caught and logged through
    # the bounded writer, and the lock is left for owner-dead reclaim.
    # A release never throws on a preference an action locked (r11 adversary 6b8295aa-A2: an AllScope, ReadOnly
    # $ErrorActionPreference made this assignment throw before the try, so the lock was never deleted). Its own cmdlets say
    # -ErrorAction Stop, so they are caught below whatever the preference holds.
    try { $ErrorActionPreference = 'Stop' } catch { }
    $mutex = $null
    $got = $false
    try {
        $mutex = New-Object System.Threading.Mutex($false, $Ticket.MutexName)
        try { $got = $mutex.WaitOne(15000) } catch [System.Threading.AbandonedMutexException] { $got = $true }
        if (-not $got) { Write-BuildGuardLog "release-mutex-busy: build slot left for owner-dead reclaim: $($Ticket.Path)"; return }
        $info = Read-BuildGuardText $Ticket.Path | ConvertFrom-Json -ErrorAction Stop
        if ([int]$info.ownerPid -eq $Ticket.OwnerPid -and [long]$info.startTicks -eq $Ticket.StartTicks) {
            # A .NET delete, never a cmdlet (r13, adversary 16ea1ebb-A1): no default the caller or the action left in
            # $PSDefaultParameterValues can skip it, even in a dictionary the guard cannot switch off. It throws into the catch.
            [IO.File]::Delete($Ticket.Path)
        }
    } catch {
        Write-BuildGuardLog ('build slot not released: {0} ({1}); left for owner-dead reclaim' -f $Ticket.Path, ($_.Exception.Message -replace '\s+', ' '))
    } finally {
        if ($got) { $mutex.ReleaseMutex() }
        if ($mutex) { $mutex.Dispose() }
    }
}

function Read-BuildGuardText([string]$Path) {
    # A release read is a .NET call, never a cmdlet (r13, adversary 92fc4bb2-A2): an action can leave defaults such as
    # 'Get-Content:Tail'=1 in a read-only dictionary the guard cannot switch off, and Get-Content -Raw then threw, so the lock
    # was never deleted. The whole file as text, shared for read, write and delete like Get-Content; throws when unreadable.
    $stream = [IO.FileStream]::new($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]'ReadWrite, Delete')
    try {
        $reader = [IO.StreamReader]::new($stream, $true)
        try { return $reader.ReadToEnd() } finally { $reader.Dispose() }
    } finally { $stream.Dispose() }
}

function Get-BuildGuardExemptReason([string]$Reason) {
    # An empty, whitespace or false-y value ('0', 'false', 'off', 'no') is not an exemption (catalogue P-01).
    $text = ([string]$Reason).Trim()
    if ($text -match '^(0|false|off|no)$') { return '' }
    return $text
}

function Resolve-HeavySlotCmd([hashtable]$Options) {
    # The shim: -HeavySlotCmd, then env MLV_HEAVY_SLOT_CMD, then heavy-slot.cmd on PATH, then the install path.
    # A named path that does not exist is missing (fail open); it never falls through to the live install.
    foreach ($named in @($Options.HeavySlotCmd, $env:MLV_HEAVY_SLOT_CMD)) {
        if (-not ([string]$named).Trim()) { continue }
        # Through the one resolver (r9, 2ab4b1b6-A1 sibling :853): a path of another provider (Env:\ComSpec is a leaf there) or on
        # a missing drive is missing too, never an error record past the bounded writer (r8 adversary f99852cb-A1).
        $shim = Resolve-BuildGuardPath $named
        if (-not $shim.Why -and (Test-Path -LiteralPath $shim.Full -PathType Leaf -ErrorAction Ignore)) { return $shim.Full }
        return ''
    }
    $found = Get-Command -Name 'heavy-slot.cmd' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($found) { return $found.Source }
    if (Test-Path -LiteralPath $script:HeavySlotInstallCmd -PathType Leaf -ErrorAction Ignore) { return $script:HeavySlotInstallCmd }
    return ''
}

function Get-HeavySlotRegistryText([string]$Scope) {
    # BUILD-SLOT-SCALE-TO-HOST-1 r2: HEAVY_SLOT_COUNT as stored at Machine or User scope (HKLM / HKCU Environment), read fresh on
    # every call and never from this process's environment, which a caller or an ancestor can set. Read-only: nothing here writes it.
    return [Environment]::GetEnvironmentVariable('HEAVY_SLOT_COUNT', [EnvironmentVariableTarget]$Scope)
}

function Get-HeavySlotCanonicalCount {
    # BUILD-SLOT-SCALE-TO-HOST-1 r2: the machine heavy slot's canonical count, @{ Count = 1..16; Scope = <where it came from> }.
    # Machine scope first (only an administrator writes it), then User scope; a blank value is absent. The first present value decides:
    # a whole number 1..16 in ASCII digits (surrounding whitespace aside) is the count (Scope machine or user); anything else, a read
    # that throws included, is 1 (Scope <scope>-invalid or <scope>-unreadable) and never falls through to the next scope (fail closed).
    # Absent in both scopes is 1 (Scope none), heavy-slot's own default. Test seam: under MLV_BUILD_GUARD_TEST_SEAM=1 only, env
    # MLV_BUILD_GUARD_TEST_HEAVY_SLOT_REG (JSON {"Machine": text|null, "User": text|null}) stands for the registry; a seam that is not
    # that shape is 1 (Scope seam-unreadable). No test reads or writes the real registry.
    $seam = $null
    if (Test-BuildGuardJobSeam) {
        $seamRaw = [Environment]::GetEnvironmentVariable('MLV_BUILD_GUARD_TEST_HEAVY_SLOT_REG')
        if ($null -ne $seamRaw) {
            try { $seam = ConvertFrom-Json -InputObject $seamRaw -NoEnumerate -ErrorAction Stop } catch { return @{ Count = 1; Scope = 'seam-unreadable' } }
            if ($seam -isnot [System.Management.Automation.PSCustomObject]) { return @{ Count = 1; Scope = 'seam-unreadable' } }
            # r3 (adversary bc7014fd-A3): both scopes are checked for shape BEFORE either is used, so a valid Machine value never hides
            # an invalid User one ({"Machine": "3", "User": []} is seam-unreadable, not 3).
            foreach ($scope in 'Machine', 'User') {
                $prop = $seam.PSObject.Properties[$scope]
                if ($prop -and $null -ne $prop.Value -and $prop.Value -isnot [string]) { return @{ Count = 1; Scope = 'seam-unreadable' } }
            }
        }
    }
    foreach ($scope in 'Machine', 'User') {
        $tag = $scope.ToLowerInvariant()
        $value = $null
        if ($null -ne $seam) {
            $prop = $seam.PSObject.Properties[$scope]
            if ($prop) { $value = $prop.Value }
            if ($null -ne $value -and $value -isnot [string]) { return @{ Count = 1; Scope = 'seam-unreadable' } }
        } else {
            try { $value = Get-HeavySlotRegistryText $scope } catch { return @{ Count = 1; Scope = "$tag-unreadable" } }
        }
        $text = ([string]$value).Trim()
        if (-not $text) { continue }
        if ($text -cmatch '^[0-9]{1,2}\z' -and [int]$text -ge 1 -and [int]$text -le 16) { return @{ Count = [int]$text; Scope = $tag } }
        return @{ Count = 1; Scope = "$tag-invalid" }
    }
    return @{ Count = 1; Scope = 'none' }
}

function Test-HeavySlotHeldCanonical([string]$Held, [int]$CanonicalSlots = 1, [hashtable]$RecordOut = $null) {
    # $null when the holder an inherited HEAVY_SLOT_HELD (<ticket>:<pid>) names holds a canonical machine slot: its held record
    # in heavy-slot's default state dir (the guard strips HEAVY_SLOT_DIR) says slot set Global\HeavySlot, $CanonicalSlots slots (the
    # canonical count, Get-HeavySlotCanonicalCount), and exactly one slot k, 0 <= k < $CanonicalSlots (BUILD-SLOT-SCALE-TO-HOST-1 r2: a nested guarded
    # build under slot 2 of the canonical three runs under it; dropping it would make each chain wait for a second slot).
    # Otherwise why not (r7b adversary 01aa4e7b-A2). The name is compared case-sensitively, as the kernel names its mutexes:
    # Global\HEAVYSLOT-0 is another slot (r7b adversary df03e61e-A1). heavy-slot still verifies the holder's identity and ancestry.
    if ($Held -notmatch '^([0-9A-Za-z-]+):(\d+)$') { return "malformed value '$Held'" }
    $ticket = $Matches[1]
    $heldPidText = $Matches[2]
    # The held dir goes through the one resolver (r9, 2ab4b1b6-A1 sibling :541): one on a missing drive is a reason, no record.
    $dir = Resolve-BuildGuardPath $script:HeavySlotHeldDir
    if ($dir.Why) { return "no readable held record: held dir $($script:HeavySlotHeldDir) unusable ($($dir.Why))" }
    $path = [IO.Path]::Combine($dir.Full, $ticket + '.json')
    # r15 pass 16 A2 (siblings :711/:712): -NoEnumerate keeps a root array an array (Get-BuildGuardJsonField then reads it as no record), and
    # slotName / slotCount are read as scalars: [string]@('Global\HeavySlot') is 'Global\HeavySlot', so an array field must not pass.
    try { $rec = Get-Content -LiteralPath $path -Raw -ErrorAction Stop | ConvertFrom-Json -NoEnumerate -ErrorAction Stop } catch { return "no readable held record at $path" }
    $name = Get-BuildGuardJsonText $rec 'slotName'
    $count = Get-BuildGuardJsonText $rec 'slotCount'
    $slots = @(Get-BuildGuardJsonField $rec 'slots')
    # The slot index is a JSON integer, as heavy-slot writes it: [string]@(0) would read a nested array as '0' (pass 16 A2 class).
    $slotText = if ($slots.Count -eq 1 -and ($slots[0] -is [long] -or $slots[0] -is [int])) { [string]$slots[0] } else { '' }
    if ($name -cne 'Global\HeavySlot' -or $count -cne [string]$CanonicalSlots -or $slots.Count -ne 1 -or $slotText -cnotmatch '^[0-9]{1,2}\z' -or [int]$slotText -ge $CanonicalSlots) {
        return "its held record names slot set '$name' x$count slots=[$($slots -join ',')], not one slot of Global\HeavySlot x$CanonicalSlots"
    }
    # r6 sol B3: the record must be the one this value names: its ticket and its pid are the ones in HEAVY_SLOT_HELD (heavy-slot's own
    # Test-HeldPassthrough checks both). A record of another process read as this holder's slot, and the ticket's slot as this build's.
    $recTicket = Get-BuildGuardJsonText $rec 'ticket'
    $recPid = Get-BuildGuardJsonText $rec 'pid'
    $heldPid = 0L
    $recPidNum = 0L
    if ($recTicket -cne $ticket -or -not [long]::TryParse($heldPidText, [ref]$heldPid) -or -not [long]::TryParse($recPid, [ref]$recPidNum) -or $recPidNum -ne $heldPid) {
        return "its held record names ticket '$recTicket' pid '$recPid', not ticket $ticket pid $heldPidText"
    }
    if ($null -ne $RecordOut) { $RecordOut.Record = $rec; $RecordOut.Pid = $heldPid; $RecordOut.Ticket = $ticket }
    return $null
}

function Test-BuildGuardDescendsFrom([long]$AncestorPid, $Options) {
    # r6 sol B3: does this process descend from $AncestorPid? Walks the real process table's parents (at most 32 levels). The table is the
    # live one, never the test table file (an ancestry is a fact about the host), read through the one probe site under the admission
    # deadline. A table or a parent that cannot be read is NOT proof: $false (fail closed). Stop-scoped like the other probes.
    $ErrorActionPreference = 'Stop'
    $live = @{}
    if ($Options -is [hashtable] -and $Options.ContainsKey('DeadlineUtc')) { $live['DeadlineUtc'] = $Options['DeadlineUtc'] }
    $table = Get-BuildGuardProcessTable $live
    $cursor = [long]$PID
    for ($depth = 0; $depth -lt 32; $depth++) {
        if ($cursor -eq $AncestorPid) { return $true }
        $row = $table | Where-Object { [long]$_.ProcessId -eq $cursor } | Select-Object -First 1
        if (-not $row -or -not $row.ParentProcessId -or [long]$row.ParentProcessId -eq $cursor) { return $false }
        $cursor = [long]$row.ParentProcessId
    }
    return $false
}

function Test-HeavySlotHolderVerified([string]$Held, [int]$CanonicalSlots, $Options) {
    # r6 sol B3: $null when $Held names a CANONICAL holder this process really runs under, otherwise why not. The static record check
    # (Test-HeavySlotHeldCanonical, now ticket and pid too) plus what heavy-slot's Test-HeldPassthrough proves when a shim is there: the
    # pid is running, it started when the record says (and when HEAVY_SLOT_HELD_START says), and this process descends from it. Used where
    # no shim verifies them (the shim missing or failed open, and -NoSlot standing for a build that would pass through).
    $out = @{}
    $why = Test-HeavySlotHeldCanonical $Held $CanonicalSlots $out
    if ($why) { return $why }
    $pidNum = [long]$out.Pid
    $rec = $out.Record
    # ConvertFrom-Json turns an ISO date string into a [DateTime] (Get-BuildGuardJsonText would call that "not a scalar"), so the field is read raw.
    $recStart = $null
    try {
        $startProp = $rec.PSObject.Properties['pidStart']
        $startVal = if ($startProp) { $startProp.Value } else { $null }
        if ($startVal -is [DateTime]) { $recStart = ([DateTime]$startVal).ToUniversalTime().Ticks }
        elseif ($startVal -is [string] -and $startVal.Trim()) { $recStart = [DateTime]::Parse($startVal, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::RoundtripKind).ToUniversalTime().Ticks }
    } catch { $recStart = $null }
    if ($null -eq $recStart) { return 'its held record has no readable pid start time' }
    $p = Get-Process -Id ([int][math]::Min($pidNum, [int]::MaxValue)) -ErrorAction SilentlyContinue
    if (-not $p -or $pidNum -gt [int]::MaxValue) { return "holder pid $pidNum is not running" }
    try { $actual = $p.StartTime.ToUniversalTime().Ticks } catch { return "the start time of pid $pidNum cannot be read" }
    $tol = [TimeSpan]::FromSeconds(2).Ticks
    if ([math]::Abs($actual - $recStart) -gt $tol) { return "pid $pidNum is not the process its held record names (pid reuse)" }
    $exported = [string]$env:HEAVY_SLOT_HELD_START
    if ($exported.Trim()) {
        try { $expTicks = [DateTime]::Parse($exported, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::RoundtripKind).ToUniversalTime().Ticks }
        catch { return "HEAVY_SLOT_HELD_START is unreadable ('$exported')" }
        if ([math]::Abs($expTicks - $recStart) -gt $tol) { return 'HEAVY_SLOT_HELD_START disagrees with the held record' }
    }
    if (-not (Test-BuildGuardDescendsFrom $pidNum $Options)) { return "this process does not descend from holder pid $pidNum" }
    return $null
}

function Test-BuildGuardUnderHeavySlot($Lease, [bool]$NoSlot, [hashtable]$Options, [hashtable]$CanonicalCount) {
    # BUILD-SLOT-SCALE-TO-HOST-1 r3 (adversary bc7014fd-A1): does this build run under a canonical machine heavy slot, so that the
    # canonical count caps N? @{ Under = bool; Why = <why a holder that was there does not count, or ''> }. Fail closed here means the
    # count does NOT apply: the build gets the computed N and the per-build job share of that N, never N = 1 with the whole host's jobs.
    #  - its own lease: only when the holder named a slot owner. owner=none is heavy-slot's own fail-open (M6, a slot mutex it could not
    #    open): it ran the holder without its slot.
    #  - -NoSlot (it takes no slot and answers for the build it stands for): a shim that resolves, as that build would take a canonical slot.
    #  - otherwise (no lease: the shim is missing or failed open): an inherited HEAVY_SLOT_HELD whose held record proves one slot of the
    #    canonical set (Test-HeavySlotHeldCanonical, the check Enter-HeavySlot passes it through on). A bogus value or another set's holder
    #    serialises nothing.
    #  - Whole (r4, fable B1): the build asked for --class exclusive-short, which heavy-slot makes whole-machine (it takes EVERY slot of the
    #    set), so one build runs and the count does not divide its share: N = 1. Only a build that takes the slot itself (its own lease, or
    #    -NoSlot standing for one) can say so: an inherited holder's class is not read from its held record, and its record must name
    #    exactly one slot to be canonical at all.
    #  - r6 sol B2: a build that passes through an ancestor's slot (heavy-slot's ticket is passthrough-<pid>; for -NoSlot, an inherited holder
    #    that Test-HeavySlotHolderVerified proves) holds that ONE shared slot whatever class it asked for: heavy-slot's passthrough runs before
    #    its class handling. It is sized as one of the canonical count's builds (Whole = $false, Inherited = $true), never as a whole machine.
    $whole = ($null -ne $Options -and $Options.ContainsKey('HeavySlotClass') -and $Options['HeavySlotClass'] -is [string] -and $Options['HeavySlotClass'] -ceq 'exclusive-short')
    if ($null -ne $Lease) {
        if ($null -ne $Lease['Owner']) {
            $inherited = ([string]$Lease['Ticket']) -cmatch '^passthrough-'
            return @{ Under = $true; Why = ''; Whole = ($whole -and -not $inherited); Inherited = $inherited }
        }
        return @{ Under = $false; Why = 'the lease was admitted with owner=none (heavy-slot ran its holder without the slot)'; Whole = $false }
    }
    if ($NoSlot -and (Resolve-HeavySlotCmd $Options)) {
        $inherited = $false
        $heldEnv = [string]$env:HEAVY_SLOT_HELD
        if ($heldEnv.Trim()) { $inherited = -not (Test-HeavySlotHolderVerified $heldEnv ([int]$CanonicalCount.Count) $Options) }
        return @{ Under = $true; Why = ''; Whole = ($whole -and -not $inherited); Inherited = $inherited }
    }
    $held = [string]$env:HEAVY_SLOT_HELD
    if (-not $held.Trim()) { return @{ Under = $false; Why = ''; Whole = $false } }
    # r6 sol B3: no shim verified this holder, so the guard proves it itself: its record names this ticket and pid, the pid is running
    # from the recorded start, and this process descends from it.
    $notCanonical = Test-HeavySlotHolderVerified $held ([int]$CanonicalCount.Count) $Options
    if ($notCanonical) { return @{ Under = $false; Why = (('inherited HEAVY_SLOT_HELD={0} is not a canonical holder ({1})' -f $held, $notCanonical) -replace '[\x00-\x1f]', '?'); Whole = $false } }
    return @{ Under = $true; Why = ''; Whole = $false; Inherited = $true }
}

function Get-HeavySlotLane {
    # <lane> of mlv:<lane>:build: lane-<CARD>-rN-<stamp> under MLV_LANE_RUN_DIR gives <CARD>; no run dir is the hub.
    $run = ([string]$env:MLV_LANE_RUN_DIR).TrimEnd('\', '/')
    if (-not $run) { return 'hub' }
    $leaf = [IO.Path]::GetFileName($run)
    if ($leaf -match '^lane-(.+)-r\d+-\d{8}T\d{4,6}Z$') { $leaf = $Matches[1] }
    return ($leaf -replace '[^A-Za-z0-9._-]', '-')
}

function Get-HeavySlotDemotion([string]$Key) {
    # READ-ONLY (VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1 r2, Grok G1): is $Key (the first two segments of the heavy label, as
    # heavy-slot's Get-LabelKey makes it) in heavy-slot's demoted.json? Returns @{ State = 'true'|'false'|'unknown'; Why }. A demoted
    # exclusive-short ticket orders as shared, so a stage assemble that asked for the class and got the demotion must say so.
    # 'false' only when the record was read and has no such key, or when the state dir exists and the file does not (heavy-slot
    # creates demoted.json at the first demotion and never earlier). Anything else (no state dir, a path that is no file, an
    # unreadable or unparsable file, JSON that is not one object) is 'unknown', never 'false'. Never throws and writes no record.
    $r = @{ State = 'unknown'; Why = '' }
    try {
        $file = Resolve-BuildGuardPath ([string]$script:HeavySlotDemotedFile)
        if ($file.Why) { $r.Why = "demoted file unusable ($($file.Why))"; return $r }
        # r4 adversary A1: absence is NEVER decided from Exists(): with the file's attributes and its dir's listing denied, Exists() reads false for a
        # file that is there. The read is the proof: only a read that fails as file-not-found / dir-not-found counts as absent; any other failure
        # (UnauthorizedAccess, IO, a path that is a directory) falls to the outer catch and is 'unknown'.
        $text = $null
        $absent = $false
        # The read shares DELETE (Read-BuildGuardText): heavy-slot replaces demoted.json by an atomic move, and a reader that did not share DELETE
        # made that replace give up, so the demotion was never written (r4 adversary A1').
        try { $text = Read-BuildGuardText $file.Full }
        catch [System.IO.FileNotFoundException] { $absent = $true }
        catch [System.IO.DirectoryNotFoundException] { $absent = $true }
        if ($absent) {
            if ([IO.Directory]::Exists($file.Parent)) { $r.State = 'false' } else { $r.Why = 'heavy-slot state dir not found' }
        } else {
            $d = $text | ConvertFrom-Json -ErrorAction Stop
            # ConvertFrom-Json unwraps a one-element array to its element, so the parsed value cannot tell [{}] from {}: the ROOT TEXT must
            # open an object (r3 adversary A2). A bare whitespace pad is fine; an array root, however many objects it holds, is unknown.
            if ($text.TrimStart([char]0xFEFF, ' ', "`t", "`r", "`n")[0] -cne '{' -or $d -isnot [System.Management.Automation.PSCustomObject]) { $r.Why = 'demoted.json is not one JSON object'; return $r }
            $r.State = if ($d.PSObject.Properties[$Key]) { 'true' } else { 'false' }
        }
    } catch {
        $r.State = 'unknown'
        $r.Why = ($_.Exception.Message -replace '\s+', ' ')
    }
    return $r
}

function New-HeavySlotHolder([string]$ReadyFile, [string]$StopFile) {
    # The child heavy-slot runs once it admits this unit: it marks the admission, then holds until the stop file
    # appears or this guard (pid + start time) is gone, so a killed guard never leaves the machine slot held.
    $quote = { param($s) "'" + ($s -replace "'", "''") + "'" }
    $startTicks = (Get-Process -Id $PID).StartTime.ToUniversalTime().Ticks
    # The ready file names the holder (pid@start ticks): heavy-slot holds the slot exactly while this child runs, so the
    # guard checks the holder itself, not the cmd wrapper, which can outlive the release.
    # It also names heavy-slot's own process (the slot mutex owner, HEAVY_SLOT_HELD = <ticket>:<pid>) by pid + start ticks,
    # read here while that owner is waiting on this child, so a reused pid can never pass for it later; and it ends itself
    # when that owner ends, so a holder never outlives the slot it stands for (r3b adversary A1/A2).
    # The owner counts only when the process under that pid started at HEAVY_SLOT_HELD_START, the start time heavy-slot
    # exports beside it; a missing or unreadable value, or another start time (a reused pid), is written as @-1, which no
    # process matches (r4 sol B2). Any error ends the holder (exit 1), so an unreadable identity is never one still held
    # (r4 sol B5). The ready file ends with an 'end' line, so a partly written one is never read as complete (r4 sol B1).
    $text = @(
        "`$ErrorActionPreference = 'Stop'; trap { exit 1 }"
        "`$me = Get-Process -Id `$PID"
        "`$ownerTicks = -1L; `$ownerLine = 'owner=none'"
        "if ([string]`$env:HEAVY_SLOT_HELD -match ':(\d+)`$') {"
        "    `$ownerPid = [int]`$Matches[1]"
        "    try {"
        "        `$want = [DateTime]::Parse([string]`$env:HEAVY_SLOT_HELD_START, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::RoundtripKind).ToUniversalTime().Ticks"
        "        `$owner = Get-Process -Id `$ownerPid -ErrorAction SilentlyContinue"
        "        if (`$owner -and `$owner.StartTime.ToUniversalTime().Ticks -eq `$want) { `$ownerTicks = `$want }"
        "    } catch { `$ownerTicks = -1L }"
        "    `$ownerLine = 'owner={0}@{1}' -f `$ownerPid, `$ownerTicks"
        "}"
        "Set-Content -LiteralPath $(& $quote $ReadyFile) -Value @([string]`$env:HEAVY_SLOT_HELD, ('holder={0}@{1}' -f `$PID, `$me.StartTime.ToUniversalTime().Ticks), `$ownerLine, 'end') -Encoding ascii"
        "while (-not (Test-Path -LiteralPath $(& $quote $StopFile))) {"
        "    `$p = Get-Process -Id $PID -ErrorAction SilentlyContinue"
        "    if (-not `$p -or `$p.StartTime.ToUniversalTime().Ticks -ne $startTicks) { exit 1 }"
        "    if (`$ownerLine -ne 'owner=none') {"
        "        `$o = Get-Process -Id `$ownerPid -ErrorAction SilentlyContinue"
        "        if (-not `$o -or `$o.StartTime.ToUniversalTime().Ticks -ne `$ownerTicks) { exit 1 }"
        "    }"
        "    Start-Sleep -Milliseconds 500"
        "}"
    ) -join "`n"
    return [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($text))
}

function Send-HeavySlotLines($Lease) {
    # Relays the lines heavy-slot has written to its log file since the last call, and keeps them for the marker check.
    # A log that exists but cannot be read sets LogUnread, so admission can fail closed instead of seeing no lines.
    # While heavy-slot runs, only newline-terminated lines are taken: a last line still being written stays in $Lease.Tail
    # for a later call, so a half-written line is never kept in place of the whole one (r4 adversary A2). Once heavy-slot
    # has ended, its last line is complete with or without a newline.
    try { $raw = [string](Read-BuildGuardText $Lease.Log); $Lease.LogUnread = $false } catch {
        $raw = ''
        $Lease.LogUnread = [IO.File]::Exists($Lease.Log) -or [IO.Directory]::Exists($Lease.Log)
    }
    $all = @($raw -split '\r?\n')
    $last = $all[-1]
    $all = @(if ($all.Count -gt 1) { $all[0..($all.Count - 2)] })
    $Lease.Tail = ''
    if ($last) { if ($Lease.Process -and $Lease.Process.HasExited) { $all += $last } else { $Lease.Tail = $last } }
    for ($i = $Lease.Lines.Count; $i -lt $all.Count; $i++) {
        $Lease.Lines.Add([string]$all[$i])
        Write-BuildGuardStderr ([string]$all[$i])
    }
}

function Test-HeavySlotMarker($Lease, [int]$Code) {
    # B1: a 75-77 is heavy-slot's own only when the --exit-file marker names THIS run: source heavy-slot, the same
    # code, and the ticket + nonce from its HEAVY-SLOT TICKET stderr line. Returns '' when it does, else why not.
    if ($Code -lt 75 -or $Code -gt 77) { return "exit $Code is not a heavy-slot code" }
    $ticket = ''
    $nonce = ''
    foreach ($l in $Lease.Lines) { if ($l -match '^HEAVY-SLOT TICKET (\S+) ([0-9a-f]{32})\s*$') { $ticket = $Matches[1]; $nonce = $Matches[2] } }
    if (-not $ticket) { return 'no HEAVY-SLOT TICKET line on stderr' }
    $Lease.Ticket = $ticket
    # r6 sol B2: only ONE JSON object counts (-NoEnumerate keeps '[{...}]' an array), and its fields are read through
    # Get-BuildGuardJsonField inside the second try. {}, [], null, a scalar or an object missing an identity field is a
    # reason string (so COULD_NOT_CHECK) in a strict-mode host too, never a PropertyNotFoundException; an absent reason is ''
    # and never changes the identity verdict.
    try { $m = Get-Content -LiteralPath $Lease.ExitFile -Raw -ErrorAction Stop | ConvertFrom-Json -NoEnumerate -ErrorAction Stop } catch { return 'no readable exit marker' }
    try {
        if ($m -isnot [System.Management.Automation.PSCustomObject]) { return 'the exit marker is not one JSON object' }
        $f = @{}
        foreach ($n in 'source', 'code', 'ticket', 'nonce', 'reason') { $f[$n] = Get-BuildGuardJsonText $m $n }   # r15 A2 (:845): never a cast
        if ($f['source'] -ne 'heavy-slot' -or $f['code'] -ne [string]$Code -or $f['ticket'] -ne $ticket -or $f['nonce'] -ne $nonce) {
            return ('the exit marker does not name this run (source={0} code={1} ticket={2})' -f $f['source'], $f['code'], $f['ticket'])
        }
        $Lease.Reason = $f['reason']
        return ''
    } catch { return ('the exit marker could not be checked ({0})' -f ($_.Exception.Message -replace '\s+', ' ')) }
}

function Remove-HeavySlotFiles($Lease) {
    # The one place a stop file is deleted (r8, adversary 3e68ca85-A1): only once Test-HeavySlotStopNeeded proves no holder
    # can still read it, decided before the ready file that names the holder goes. The other lease files go either way.
    $keepStop = Test-HeavySlotStopNeeded $Lease
    foreach ($f in @($Lease.Ready, $Lease.ExitFile, $Lease.Log)) { Remove-HeavySlotPath $f }
    if (-not $keepStop) { Remove-HeavySlotPath $Lease.Stop }
}

function Remove-HeavySlotPath([string]$Path) {
    # A release delete is a .NET call, never a cmdlet (r13, adversary 16ea1ebb-A1): an action can leave its own defaults
    # ('Remove-Item:Exclude'='*') in a read-only dictionary the guard can neither replace nor switch off, and a cmdlet would
    # obey them. As Remove-Item -Force without -Recurse did: a file or an empty directory goes; a failure is silent.
    if (-not $Path) { return }
    try { if ([IO.Directory]::Exists($Path)) { [IO.Directory]::Delete($Path) } else { [IO.File]::Delete($Path) } } catch { }
}

function Remove-HeavySlotLeaseFiles($Lease) {
    # After the stop file is written: a holder that outlived heavy-slot (its slot owner gone) polls for the stop file every
    # 500 ms, so it is given 10 s to see it and end (r3b adversary A2); then Remove-HeavySlotFiles keeps the stop file unless
    # that holder is proven gone. The wait is on the holder's own handle, checked against its pid + start ticks, never on
    # whatever process holds its pid later (r4 sol B4); a holder known only from a partial ready file is waited for too (r8).
    $known = Get-HeavySlotStopHolder $Lease
    $h = if ($known) { Get-HeavySlotProcess $known }
    if ($h) { try { [void]$h.WaitForExit(10000) } finally { $h.Dispose() } }
    Remove-HeavySlotFiles $Lease
}

function Get-HeavySlotProcess($Identity) {
    # The running process named by pid + start ticks, returned with its handle open (the caller disposes it), so that pid
    # cannot pass to another process while it is used; else $null. A property that cannot be read after the lookup (the
    # process ended in between) is $null, never a process still running (r4 sol B5).
    $p = Get-Process -Id $Identity.Pid -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $p) { return $null }
    try {
        if ($null -ne $p.Handle -and -not $p.HasExited -and $p.StartTime.ToUniversalTime().Ticks -eq [long]$Identity.Ticks) { return $p }
    } catch { }
    if ($p -is [IDisposable]) { $p.Dispose() }
    return $null
}

function Test-HeavySlotIdentity($Identity) {
    # True only while the process named by pid + start ticks provably still runs.
    $p = Get-HeavySlotProcess $Identity
    if (-not $p) { return $false }
    if ($p -is [IDisposable]) { $p.Dispose() }
    return $true
}

function Get-HeavySlotHolderState($Lease) {
    # 'alive' or 'gone' for the machine slot behind the ready file; '' while the ready file is not complete yet (no 'end'
    # line); 'unreadable' for a complete one whose holder or owner line does not parse. 'alive' needs all three: the holder
    # named in the ready file (pid + start ticks), the heavy-slot process that owns the slot mutex (the pid on the ready
    # file's first line, HEAVY_SLOT_HELD = <ticket>:<pid>), and heavy-slot's cmd wrapper (r2 adversary A2: a holder whose
    # mutex owner has died holds nothing). $Lease.Gone names the first one found gone.
    # The first complete read is kept, so a ready file that later vanishes cannot hide a holder that has ended. A partial
    # read is never kept: its owner line may not be on disk yet, and owner validation must never be skipped (r4 sol B1).
    if (-not $Lease.Holder) {
        $text = try { [string](Read-BuildGuardText $Lease.Ready) } catch { '' }
        if (-not ($text -match '(?m)^end\s*$')) { return '' }
        # A pid or tick count too large for its type is unreadable too, never a throw (r4 adversary A3).
        [int]$n = 0; [long]$t = 0
        if (-not ($text -match '(?m)^holder=(\d+)@(\d+)\s*$' -and [int]::TryParse($Matches[1], [ref]$n) -and [long]::TryParse($Matches[2], [ref]$t))) { return 'unreadable' }
        $holder = @{ Pid = $n; Ticks = $t }
        # The owner's identity is the one the holder verified against HEAVY_SLOT_HELD_START (owner=<pid>@<ticks>; -1 when it
        # was gone or not verifiable), never a pid looked up now, which may have been reused (r3b adversary A1, r4 sol B2).
        # 'owner=none' (heavy-slot ran the holder without its slot) leaves only the holder to check; no owner line is unreadable.
        $owner = $null
        if ($text -match '(?m)^owner=(\d+)@(-?\d+)\s*$') {
            if (-not ([int]::TryParse($Matches[1], [ref]$n) -and [long]::TryParse($Matches[2], [ref]$t))) { return 'unreadable' }
            $owner = @{ Pid = $n; Ticks = $t }
        } elseif (-not ($text -match '(?m)^owner=none\s*$')) { return 'unreadable' }
        $Lease.Holder = $holder
        $Lease.Owner = $owner
    }
    if (-not (Test-HeavySlotIdentity $Lease.Holder)) { $Lease.Gone = 'holder-exited'; return 'gone' }
    if ($Lease.Owner -and -not (Test-HeavySlotIdentity $Lease.Owner)) { $Lease.Gone = 'slot-owner-exited'; return 'gone' }
    if ($Lease.Process.HasExited) { $Lease.Gone = 'heavy-slot-exited'; return 'gone' }
    return 'alive'
}

function Get-HeavySlotStopHolder($Lease) {
    # The holder that reads this run's stop file, by pid + start ticks: the verified one, else the holder line of the ready
    # file, complete or not, once that line ends in a newline (it was written whole; '8420@1' with no newline may be cut short
    # of '8420@1234...'). It is kept once read, so a ready file deleted later cannot hide it. $null while none was read.
    # This identity only ever decides the stop file's lifetime; admission still needs the complete record (r4 sol B1).
    # The lease is read through its indexer, so a hand-built one without these keys reads $null in a strict-mode host too.
    if ($Lease['Holder']) { return $Lease['Holder'] }
    if (-not $Lease['StopHolder'] -and $Lease['Ready']) {
        $text = try { [string](Read-BuildGuardText $Lease['Ready']) } catch { '' }
        [int]$n = 0; [long]$t = 0
        if ($text -match '(?m)^holder=(\d+)@(\d+)\r?\n' -and [int]::TryParse($Matches[1], [ref]$n) -and [long]::TryParse($Matches[2], [ref]$t)) {
            $Lease['StopHolder'] = @{ Pid = $n; Ticks = $t }
        }
    }
    return $Lease['StopHolder']
}

function Test-HeavySlotStopNeeded($Lease) {
    # Whether a holder may still read the stop file, the one rule for every stop-file write and delete (r8, adversary
    # 3e68ca85-A1): yes while heavy-slot's cmd wrapper runs, and after it ended until this run's holder is PROVEN gone, named
    # by pid + start ticks (Get-HeavySlotStopHolder) and no longer running. No holder line read yet (no ready file, a partial
    # or unreadable one) proves nothing: the wrapper may have ended while the heavy-slot child it started outlived it, still
    # queued or descheduled mid-publication, and that holder would hold the machine slot while this host lives (r7b
    # 01aa4e7b-A1). So unreadable or partial means keep the stop file, never clean it up.
    if (-not $Lease.Process.HasExited) { return $true }
    $known = Get-HeavySlotStopHolder $Lease
    return (-not $known -or -not (Test-HeavySlotGone $known))
}

function Test-HeavySlotGone($Identity) {
    # True only when the process named by pid + start ticks provably no longer runs: no process has that pid, the one that has
    # it started at another time, or it has exited. One that cannot be inspected (its handle denied, it ended mid-read) proves
    # nothing (r8 adversary f99852cb-A2): Test-HeavySlotIdentity's $false means "not proven alive", not "gone".
    $p = Get-Process -Id $Identity.Pid -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $p) { return $true }
    try {
        if ($p.StartTime.ToUniversalTime().Ticks -ne [long]$Identity.Ticks) { return $true }
        return [bool]$p.HasExited
    } catch { return $false } finally { if ($p -is [IDisposable]) { $p.Dispose() } }
}

function Send-HeavySlotStop($Lease) {
    # Writes the stop file. When it cannot be written, heavy-slot's process tree is ended instead (the OS then frees its
    # slot mutex), so a holder that would never see the file cannot keep the machine slot.
    $Lease['StopSent'] = $true
    # The same bytes Set-Content -Encoding ascii wrote, through .NET (r13, adversary 16ea1ebb-A1): a 'Set-Content:PassThru'
    # default the guard could not switch off put 'stop' into the action's output.
    try { [IO.File]::WriteAllText($Lease.Stop, "stop`r`n", [Text.Encoding]::ASCII); return } catch {
        $why = if ($_.Exception.InnerException) { $_.Exception.InnerException.Message } else { $_.Exception.Message }
    }
    Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} stop file not written ({1}); ending heavy-slot pid {2} and its children' -f $Lease.Label, $why, $Lease.Process.Id)
    # taskkill sets the global $LASTEXITCODE, which a Library caller may exit with after the release, so it is kept
    # (r5b adversary A3), and left unset when it was unset, which strict mode cannot read (r5b pass 2 A2). taskkill's own
    # failure (heavy-slot ended after the HasExited check) never throws, even under $PSNativeCommandUseErrorActionPreference
    # (r5b pass 2 A3): the release stays warning-only and the holder fallback below still runs.
    $ended = $Lease.Process.HasExited
    if (-not $ended) {
        # Read through the session state, never Get-Variable (r13, adversary 92fc4bb2-A1): an action's read-only
        # 'Get-Variable:ValueOnly' default returned the bare 7, so $last.Value saved $null (and threw under strict mode).
        $last = $ExecutionContext.SessionState.PSVariable.Get('global:LASTEXITCODE')
        $keep = if ($last) { $last.Value } else { $null }
        try { $PSNativeCommandUseErrorActionPreference = $false } catch { }  # locked by an action: the catch below still holds (r11, 6b8295aa-A2)
        try { $null = & ([IO.Path]::Combine([string]$env:SystemRoot, 'System32', 'taskkill.exe')) /PID $Lease.Process.Id /T /F 2>&1 }
        catch { Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} taskkill of heavy-slot pid {1} failed ({2})' -f $Lease.Label, $Lease.Process.Id, $_.Exception.Message) }
        finally {
            # r13 (sol r12 B3): an action that made the global $LASTEXITCODE ReadOnly made this restore throw past the release,
            # and the holder fallback below never ran. The value the action locked is the one it exits with, so a restore that
            # cannot be made is a warning only.
            try {
                if ($last) { $global:LASTEXITCODE = $keep }
                elseif ($ExecutionContext.SessionState.PSVariable.Get('global:LASTEXITCODE')) { $ExecutionContext.SessionState.PSVariable.Remove('global:LASTEXITCODE') }
            }
            catch { Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} $LASTEXITCODE not restored after taskkill ({1})' -f $Lease.Label, ($_.Exception.Message -replace '\s+', ' ')) }
        }
    }
    # (The wrapper's pid cannot be reused here: $Lease.Process has held its handle since Process.Start.)
    # A holder that outlived heavy-slot is no longer in that tree: it is ended by its own identity (r3b adversary A2), and only
    # through the handle that identity was verified on, so a process that took its pid later is never stopped (r4 sol B4).
    # A holder named only by a partial ready file is ended the same way (r8, 3e68ca85-A1 sibling).
    $known = Get-HeavySlotStopHolder $Lease
    if (-not $known) {
        if ($ended) {
            # Its tree is gone, so a heavy-slot child that outlived the wrapper cannot be found from here (r7b, 01aa4e7b-A1 sibling).
            Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} heavy-slot wrapper pid {1} already ended: a heavy-slot child that outlived it is not stopped' -f $Lease.Label, $Lease.Process.Id)
        }
        return
    }
    $h = Get-HeavySlotProcess $known
    if ($h) {
        try { $h.Kill() } catch { Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} holder {1}@{2} not stopped ({3})' -f $Lease.Label, $known.Pid, $known.Ticks, $_.Exception.Message) }
        finally { if ($h -is [IDisposable]) { $h.Dispose() } }
    } elseif (Get-Process -Id $known.Pid -ErrorAction SilentlyContinue) {
        Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} holder {1}@{2} not stopped: reason=identity-unverified (the process under that pid is not the verified holder)' -f $Lease.Label, $known.Pid, $known.Ticks)
    }
}

function Get-HeavySlotExitCode($Lease) {
    # heavy-slot's exit code once it ends (up to 60 s), else 'unknown'.
    if ($Lease.Process.WaitForExit(60000)) { return [string]$Lease.Process.ExitCode }
    return 'unknown'
}

function Exit-HeavySlotHolderGone($Lease, [string]$When = 'after-ready') {
    # A ready file whose slot is gone (holder, slot owner or heavy-slot ended) is no admission: the machine slot is not
    # held, so nothing is built on it (Dot advisory pr-702). REQUEUE, like a marked 75. The stop file goes first, so a
    # holder that outlived its slot owner ends too, and it stays while that holder still runs.
    # The REQUEUE names a holder, so it needs one read from a complete ready record. Every caller without one has seen
    # heavy-slot end, so the record is read once more: a ready file still partial or empty then (its publication failed and
    # the holder's trap ended it) never established admission, and is COULD_NOT_CHECK (r4 sol B1, r5).
    if (-not $Lease.Holder) {
        $state = Get-HeavySlotHolderState $Lease
        if ($state -eq '') { Exit-HeavySlotUnreadable $Lease $Lease.BuildLabel 'ready file incomplete' }
        if ($state -ne 'gone') { Exit-HeavySlotUnreadable $Lease $Lease.BuildLabel }
    }
    Send-HeavySlotStop $Lease
    $code = Get-HeavySlotExitCode $Lease
    Send-HeavySlotLines $Lease
    foreach ($l in $Lease.Lines) { if ($l -match '^HEAVY-SLOT TICKET (\S+) ') { $Lease.Ticket = $Matches[1] } }
    Remove-HeavySlotLeaseFiles $Lease
    $gone = if ($Lease.Gone) { $Lease.Gone } else { 'holder-exited' }
    Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REQUEUE label={0} code={1} ticket={2} reason={3}-{4} utc={5}' -f $Lease.BuildLabel, $code, $Lease.Ticket, $gone, $When, [DateTime]::UtcNow.ToString('o'))
    exit 3
}

function Exit-HeavySlotUnreadable($Lease, [string]$Label, [string]$What = 'ready file unreadable') {
    # A complete ready file whose holder or owner line does not parse cannot be checked, so it is never an admission
    # (r4 sol B1), and neither can one heavy-slot left partial or empty ($What 'ready file incomplete', r5): the stop file
    # is written, heavy-slot is given up to 60 s to end, and nothing is built. The stop file then stays unless the holder is
    # proven gone (r8, 3e68ca85-A1): a partial record may belong to a holder that is still publishing it.
    Send-HeavySlotStop $Lease
    $code = Get-HeavySlotExitCode $Lease
    Send-HeavySlotLines $Lease
    Remove-HeavySlotLeaseFiles $Lease
    Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_COULD_NOT_CHECK label={0} code=1 reason={1} (heavy-slot exit {2}) utc={3}' -f $Label, $What, $code, [DateTime]::UtcNow.ToString('o'))
    exit 1
}

function Enter-HeavySlot([hashtable]$Options, [string]$Label, [hashtable]$CanonicalCount) {
    # Takes the machine heavy slot for one build unit (see the header). Returns the lease, or $null when it fails
    # open. A pin mismatch, a REQUEUE or a COULD-NOT-CHECK prints its typed line and exits here: nothing ran.
    # A deadline that is not an instant is refused FIRST, so a missing shim cannot fail it open into a build that ignores the bound
    # (adversary cd45eeb5-A2).
    # CALLER-SHADOW GUARD, before that (adversary 398e451f-A1, c0a8936e-A1): in Library mode a caller's AllScope variable is shared with
    # this function, and a read-only one cannot be assigned here, so the caller's value replaced the given deadline, the wait or the
    # one-week cap. The first list names EVERY variable this function uses (a test reads it against the function's syntax tree); any of
    # them held AllScope is refused before anything is taken. The second names every script variable it reads: one the caller froze
    # before dot-sourcing (read-only, constant or AllScope) kept the caller's value, so that is refused too. The check calls no cmdlet
    # (a caller's $PSDefaultParameterValues cannot bend it) and assigns nothing.
    @('Options', 'Label', 'CanonicalCount', 'raw', 'at', 'styles', 'deadline', 'maxMin', 'slackMin', 'cmd', 'shim', 'cli', 'actual', 'expected', 'lock', 'dir', 'exe', 'pct',
        'why', 'id', 'lease', 'giveUp', 'inv', 'boundNote', 'waitMin', 'etaMin', 'd', 'waitArg', 'etaArg', 'a', 'e', 'psi', 'v', 'heldDropped',
        'notCanonical', 'holderCmd', 'head', 'tail', 'logArg', 'quoted', 'waitClock', 'admitted', 's', 'holder', 'code', 'i', 'what', 'num', 'back', 'classRaw', 'classVal', 'classArg', 'classWhy', 'etaProbe', 'demotion', 'demoteKey', 'rawPins', 'pinsValid').Where(
        { $null -ne $ExecutionContext.SessionState.PSVariable.Get($_) -and ($ExecutionContext.SessionState.PSVariable.Get($_).Options -band [System.Management.Automation.ScopedItemOptions]::AllScope) }, 'First').ForEach(
        { Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REFUSED label={0} reason=caller-allscope-variable name={1} utc={2}' -f $Label, $_, [DateTime]::UtcNow.ToString('o')); exit 2 })
    @('HeavySlotGiveUpSlackMinutes', 'BuildGuardDefaults').Where(
        { $null -ne $ExecutionContext.SessionState.PSVariable.Get('script:' + $_) -and ($ExecutionContext.SessionState.PSVariable.Get('script:' + $_).Options -band ([System.Management.Automation.ScopedItemOptions]::AllScope -bor [System.Management.Automation.ScopedItemOptions]::ReadOnly -bor [System.Management.Automation.ScopedItemOptions]::Constant)) }, 'First').ForEach(
        { Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REFUSED label={0} reason=caller-frozen-variable name={1} utc={2}' -f $Label, $_, [DateTime]::UtcNow.ToString('o')); exit 2 })
    # heavy-slot's largest --wait / --eta: a literal, never a name a caller can pre-seed (adversary c0a8936e-A1).
    $maxMin = 10080.0
    $slackMin = $script:HeavySlotGiveUpSlackMinutes
    # STAGE-BUILD-HEAVY-SLOT-TIMEOUT-LOSES-TURN-1: the caller's deadline, or none. Read here, in this function, and never through a helper
    # function: a caller's alias or function of a helper's name outranked it, so an expired deadline became the ordinary 60 min wait
    # (adversary c0a8936e-A2). Options.HeavySlotDeadlineUtc (a UTC instant as text, or a [DateTime]) outranks env
    # MLV_HEAVY_SLOT_DEADLINE_UTC; neither set, or blank, is none. Text without a zone is UTC. A [DateTime] of Kind Unspecified (what
    # ConvertFrom-Json makes of a zone-less string) is UTC too, never the host's local time (adversary cd45eeb5-A1). $deadline.At is the
    # UTC instant or $null; $deadline.Why is the text when it is not an instant. Nothing here throws.
    $deadline = @{ At = $null; Why = '' }
    $raw = $null
    try { if ($Options.ContainsKey('HeavySlotDeadlineUtc')) { $raw = $Options['HeavySlotDeadlineUtc'] } } catch { }
    if ($null -eq $raw -or ($raw -is [string] -and -not $raw.Trim())) { $raw = $env:MLV_HEAVY_SLOT_DEADLINE_UTC }
    if (-not ($null -eq $raw -or ($raw -is [string] -and -not $raw.Trim()))) {
        try {
            if ($raw -is [DateTime]) {
                $deadline.At = $(if ($raw.Kind -eq [DateTimeKind]::Unspecified) { [DateTime]::SpecifyKind($raw, [DateTimeKind]::Utc) } else { $raw.ToUniversalTime() })
            } else {
                $at = [DateTime]::MinValue
                $styles = [Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal
                if ([DateTime]::TryParse(([string]$raw).Trim(), [Globalization.CultureInfo]::InvariantCulture, $styles, [ref]$at)) { $deadline.At = $at }
                else { $deadline.Why = "HeavySlotDeadlineUtc '$raw' is not a UTC instant" }
            }
        } catch { $deadline.At = $null; $deadline.Why = 'HeavySlotDeadlineUtc is not a UTC instant: ' + $_.Exception.Message }
    }
    if ($deadline.Why) {
        Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REFUSED label={0} reason=invalid-option HeavySlotWaitMinutes={1} HeavySlotEtaMinutes={2} ({3}) utc={4}' -f $Label, $Options.HeavySlotWaitMinutes, $Options.HeavySlotEtaMinutes, ($deadline.Why -replace '\s+', ' '), [DateTime]::UtcNow.ToString('o'))
        exit 2
    }
    # VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1: the class is judged right after the deadline and BEFORE the shim is looked for, like
    # it: every fail-open return below (no shim, a path with '%', a lease directory or log that cannot be made) builds WITHOUT the slot, so a
    # class judged after them was never refused on a host without heavy-slot (adversary e6b3762c-A1). It comes ONLY from Options.HeavySlotClass,
    # never from an environment variable (an env value would reach every nested or sibling guard call), is read as text, and is accepted only when
    # it is, byte for byte (ordinal: 'Exclusive-Short', ' shared' or a trailing U+00AD is a refusal, never a shared fallback), 'shared' or
    # 'exclusive-short'. heavy-slot promotes exclusive-short only for an eta of 15 min or less (its $ExclusiveShortLimit), so exclusive-short with
    # an eta not above 0 and at most 15 is refused too, never clamped. $classRaw is what the refusal line shows.
    $classRaw = ''
    $classArg = ''
    $classWhy = ''
    try {
        # A key that is absent is the default (Invoke-BuildGuard merges the defaults, so only a direct caller of this function can omit it);
        # one that is present is judged as given, '' and $null included.
        # r15 pass 16 A2: the value is NEVER cast. [string]@('exclusive-short') is 'exclusive-short', so a one-element array (or any value that is not
        # a string) used to pass as the class it holds. A $null stays the empty class below; anything else that is not a [string] is refused by type.
        # (Plain assignments, not `$x = if {...}`: a statement's output is enumerated, which would unwrap a one-element array before the type test.)
        $classVal = 'shared'
        if ($Options.ContainsKey('HeavySlotClass')) { $classVal = $Options['HeavySlotClass'] }
        if ($null -eq $classVal) { $classRaw = '' }
        elseif ($classVal -isnot [string]) { $classRaw = '<' + $classVal.GetType().Name + '>'; $classWhy = 'HeavySlotClass is not a scalar string' }
        else { $classRaw = $classVal }
        if (-not $classWhy) {
            if ([string]::Equals($classRaw, 'shared', [StringComparison]::Ordinal)) { $classArg = 'shared' }
            elseif ([string]::Equals($classRaw, 'exclusive-short', [StringComparison]::Ordinal)) { $classArg = 'exclusive-short' }
            else { $classWhy = "HeavySlotClass is not 'shared' or 'exclusive-short'" }
        }
        if ($classArg -ceq 'exclusive-short') {
            $etaProbe = [double]$Options.HeavySlotEtaMinutes
            if (-not ($etaProbe -gt 0 -and $etaProbe -le 15)) { $classWhy = 'exclusive-short needs HeavySlotEtaMinutes above 0 and at most 15 (heavy-slot promotes no longer unit)' }
        }
    } catch { $classWhy = 'HeavySlotClass or HeavySlotEtaMinutes is not readable: ' + $_.Exception.Message }
    if ($classWhy) {
        Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REFUSED label={0} reason=invalid-option HeavySlotWaitMinutes={1} HeavySlotEtaMinutes={2} HeavySlotClass={3} ({4}) utc={5}' -f $Label, $Options.HeavySlotWaitMinutes, $Options.HeavySlotEtaMinutes, ($classRaw -replace '\s+', ' '), ($classWhy -replace '\s+', ' '), [DateTime]::UtcNow.ToString('o'))
        exit 2
    }
    # The durations are judged here too, BEFORE the shim is looked for (adversary db7a9734-A1/A2): every fail-open return below builds
    # WITHOUT the slot, so a wait or eta that was judged after them (NaN, 1e100, an exclusive-short eta that formats as 0) was never refused
    # on a host without heavy-slot. Nothing below this block is needed to judge them.
    # heavy-slot ends its own wait (a marked 75) and its admit cap; this bound only catches a hung tool. It is numeric even
    # when a Library caller passes the minutes as a string, and monotonic, so a wall-clock step cannot move it. It is
    # computed BEFORE heavy-slot starts: a value it cannot hold (an overflow, NaN, text) is a typed refusal with nothing
    # launched, never a throw after the launch that skips the stop file (r2 adversary A3).
    # --wait and --eta are written in the invariant culture: heavy-slot reads only plain decimals ('0.5m'), never the
    # '0,5m' a de-DE culture writes. An eta that is not a finite number >= 0 is refused here too (r4 adversary A1).
    # heavy-slot reads both with ^\d+(\.\d+)?m$ into TimeSpan.FromMinutes, so a negative wait, or either one past
    # TimeSpan's range, fails its parser after the launch; both must be 0..$maxMin (r5b adversary A2).
    $giveUp = $null
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $boundNote = ''
    try {
        $waitMin = [double]$Options.HeavySlotWaitMinutes
        $etaMin = [double]$Options.HeavySlotEtaMinutes
        # STAGE-BUILD-HEAVY-SLOT-TIMEOUT-LOSES-TURN-1: a staging driver that has its own deadline passes it here, and the wait is what
        # is left of it (0 once it has passed; one week at most), not the 60 min default. A refusal at 60 min threw the ticket's age
        # away: the driver re-queued as the youngest ticket, behind newer work, for as long as the queue stayed deeper than 60 min.
        # The deadline was read and refused at the top of this function; here it only sets the first wait, which
        # is checked like any other. The wait actually launched is computed again right before the launch (adversary cd45eeb5-A3).
        if ($deadline.At) {
            $waitMin = [Math]::Min([Math]::Max(($deadline.At - [DateTime]::UtcNow).TotalMinutes, 0.0), $maxMin)
            $boundNote = [string]::Concat('deadline=', [string]::Format($inv, '{0:o}', $deadline.At))
        }
        foreach ($d in @(@('HeavySlotWaitMinutes', $waitMin), @('HeavySlotEtaMinutes', $etaMin))) {
            if (-not ($d[1] -ge 0 -and $d[1] -le $maxMin)) { throw ('{0} is not a number from 0 to {1}' -f $d[0], $maxMin) }
        }
        # -0.0 is in range but formats as '-0' (r5b pass 2 A1); Abs makes it 0. Each value then goes out only in the form
        # heavy-slot's parser reads.
        # Written with the static [string]::Format, never $x.ToString(): a Library caller's Update-TypeData can replace a method PowerShell
        # calls on a value, so the text was '20000' for a 240 min wait (adversary 84f4e8af-A2). Each text is then read back with the static
        # [double]::TryParse and must be the minutes computed (within 0.01) and within the cap; anything else is a refusal.
        $waitMin = [Math]::Abs($waitMin); $etaMin = [Math]::Abs($etaMin)
        $num = [string]::Format($inv, '{0:0.##########}', $waitMin)
        $back = 0.0
        if (-not ($num -cmatch '^\d+(\.\d+)?$' -and [double]::TryParse($num, [Globalization.NumberStyles]::AllowDecimalPoint, $inv, [ref]$back) -and
                [Math]::Abs($back - $waitMin) -le 0.01 -and $back -le $maxMin)) { throw "'$num' is not the wait of $waitMin min in a form heavy-slot reads" }
        $waitArg = [string]::Concat($num, 'm')
        $num = [string]::Format($inv, '{0:0.##########}', $etaMin)
        $back = 0.0
        if (-not ($num -cmatch '^\d+(\.\d+)?$' -and [double]::TryParse($num, [Globalization.NumberStyles]::AllowDecimalPoint, $inv, [ref]$back) -and
                [Math]::Abs($back - $etaMin) -le 0.01 -and $back -le $maxMin)) { throw "'$num' is not the eta of $etaMin min in a form heavy-slot reads" }
        $etaArg = [string]::Concat($num, 'm')
        # The class was judged on the raw eta before the shim was looked for; the text heavy-slot is given must hold it too: a tiny
        # positive eta formats as '0' (exclusive-short needs 0 < eta <= 15 as sent), never promoted on a figure it was not given.
        if ($classArg -ceq 'exclusive-short' -and -not ($back -gt 0 -and $back -le 15)) { throw "exclusive-short eta '$num' is not above 0 and at most 15 min as sent to heavy-slot" }
        $giveUp = [TimeSpan]::FromMinutes($waitMin + $slackMin)
    } catch { $why = $_.Exception.Message }
    if ($null -eq $giveUp) {
        Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REFUSED label={0} reason=invalid-option HeavySlotWaitMinutes={1} HeavySlotEtaMinutes={2} HeavySlotClass={3} ({4}) utc={5}' -f $Label, $Options.HeavySlotWaitMinutes, $Options.HeavySlotEtaMinutes, ($classRaw -replace '\s+', ' '), ($why -replace '\s+', ' '), [DateTime]::UtcNow.ToString('o'))
        exit 2
    }
    $cmd = Resolve-HeavySlotCmd $Options
    if (-not $cmd) {
        Write-BuildGuardLog "HEAVY_SLOT_WARN label=$Label shim=missing: heavy-slot.cmd not found; building WITHOUT the machine heavy slot (fail open)"
        return $null
    }
    # Every path below is resolved by Resolve-BuildGuardPath and composed with [IO.Path], which cannot throw or write an error
    # record on a missing drive or another provider (r9, adversary 2ab4b1b6-A1 and its siblings :853 :869 :887 :888).
    $shim = Resolve-BuildGuardPath $cmd -NeedParent
    if ($shim.Why) {
        Write-BuildGuardLog "HEAVY_SLOT_WARN label=$Label shim=$cmd unusable: $($shim.Why); building WITHOUT the machine heavy slot (fail open)"
        return $null
    }
    $cli = [IO.Path]::Combine($shim.Parent, 'heavy-slot.ps1')
    # A CLI that cannot be hashed (held open without read sharing, say) is a pin mismatch, never an error record: the host would
    # write one to stderr synchronously, past the bounded writer, while an ancestor's slot is held (r8 adversary f99852cb-A1).
    $actual = 'missing'
    if (Test-Path -LiteralPath $cli -PathType Leaf -ErrorAction Ignore) {
        try { $actual = (Get-FileHash -LiteralPath $cli -Algorithm SHA256 -ErrorAction Stop).Hash.ToLowerInvariant() }
        catch { $actual = 'unreadable(' + ($_.Exception.Message -replace '\s+', ' ') + ')' }
    }
    $expected = ([string]$Options.HeavySlotSha256).Trim().ToLowerInvariant()
    $rawPins = @($expected -split ',' | ForEach-Object { $_.Trim() })
    $pinsValid = ($rawPins.Count -ge 1) -and (@($rawPins | Where-Object { $_ -cnotmatch '\A[0-9a-f]{64}\z' }).Count -eq 0)
    if (-not $pinsValid -or $actual -cnotmatch '\A[0-9a-f]{64}\z' -or -not ($rawPins -contains $actual)) {
        # Nothing is taken yet, but an ancestor's slot may be held until this guard ends, so the line is bounded (r8, 3e68ca85-A2).
        Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REFUSED label={0} reason=pin-mismatch expected={1} actual={2} cli={3} utc={4}' -f $Label, $expected, $actual, $cli, [DateTime]::UtcNow.ToString('o'))
        exit 3
    }
    # A relative -LockPath is resolved first, so its parent is never empty (adversary A1); one that cannot be is refused, with
    # nothing taken (r9). A lock file named heavy-slot would be the lease directory itself, read as a lock that is always busy
    # (r9 adversary 353c9a42-A1): the lease directory then takes another name.
    $lock = Get-BuildGuardLockPath $Options $Label
    $dir = [IO.Path]::Combine($lock.Parent, 'heavy-slot')
    if ([string]::Equals($dir, $lock.Full, [StringComparison]::OrdinalIgnoreCase)) { $dir = [IO.Path]::Combine($lock.Parent, 'heavy-slot.lease') }
    $exe = [Environment]::ProcessPath
    if (-not $exe) { $exe = (Get-Process -Id $PID).Path }
    # cmd expands %VAR% even inside quotes, so a path with '%' would not reach heavy-slot as given (r1 adversary A3).
    $pct = @($cmd, $dir, $exe) | Where-Object { ([string]$_).Contains('%') } | Select-Object -First 1
    if ($pct) {
        Write-BuildGuardLog "HEAVY_SLOT_WARN label=$Label shim=$cmd path-has-percent: $pct; building WITHOUT the machine heavy slot (fail open)"
        return $null
    }
    # A lease directory that cannot be created is a shim that cannot be run: fail open like start-failed, never an error record
    # (r8 adversary f99852cb-A1 sibling). New-Item -Force made nothing and said nothing for a directory under a file, so cmd
    # failed its own redirect into the inherited stderr (r9): the directory must exist afterwards.
    $why = New-BuildGuardDirectory $dir
    if ($why) {
        Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} shim={1} lease-dir-failed: {2}; building WITHOUT the machine heavy slot (fail open)' -f $Label, $cmd, $why)
        return $null
    }
    $id = '{0}-{1}' -f $PID, [Guid]::NewGuid().ToString('N')
    $lease = @{
        Label = 'mlv:{0}:build' -f (Get-HeavySlotLane); BuildLabel = $Label
        Ready = [IO.Path]::Combine($dir, "$id.ready"); Stop = [IO.Path]::Combine($dir, "$id.stop"); ExitFile = [IO.Path]::Combine($dir, "$id.exit.json")
        Log = [IO.Path]::Combine($dir, "$id.log"); Lines = [System.Collections.Generic.List[string]]::new(); Process = $null; Ticket = ''; Reason = ''; LogUnread = $false; Holder = $null
        Owner = $null; Gone = ''; Tail = ''; StopHolder = $null; StopSent = $false
    }
    # cmd opens the log for its own redirect and, when it cannot, writes that diagnostic to the stderr it inherited, past the
    # bounded writer (r9 adversary 353c9a42-A2: a lease directory that denies creating files). The guard makes the log first,
    # so a lease directory it cannot write fails open here with nothing launched.
    try { [IO.File]::Open($lease.Log, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite).Dispose() } catch {
        $e = $_.Exception
        if ($e -is [System.Management.Automation.MethodInvocationException] -and $e.InnerException) { $e = $e.InnerException }
        Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} shim={1} lease-log-failed: {2}; building WITHOUT the machine heavy slot (fail open)' -f $Label, $cmd, ($e.Message -replace '\s+', ' '))
        return $null
    }
    $psi = [System.Diagnostics.ProcessStartInfo]::new($env:ComSpec)
    $psi.UseShellExecute = $false
    # cmd's own streams are pipes whose read ends the guard closes at once (r9, 353c9a42-A2 class): a diagnostic of cmd itself
    # then fails at once, never waiting on a stdout or stderr the guard inherited. What heavy-slot writes goes to the log.
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.Environment['HEAVY_SLOT_EXPECT_SHA256'] = $actual
    $psi.Environment['HEAVY_SLOT_EXPECT_KEEPER'] = '1'
    # A guarded build always takes the canonical machine slot: an inherited mutex name, slot count, state dir or keeper
    # owner would let it queue on other slots, or beside the canonical holder (r5b adversary A1).
    foreach ($v in 'HEAVY_SLOT_NAME', 'HEAVY_SLOT_COUNT', 'HEAVY_SLOT_DIR', 'HEAVY_SLOT_KEEPER_OWNER') { $null = $psi.Environment.Remove($v) }
    # BUILD-SLOT-SCALE-TO-HOST-1 r2: the inherited count is gone; the count heavy-slot gets is the canonical one, read from the registry
    # (Get-HeavySlotCanonicalCount: Machine, then User, 1..16, else 1), the same value Invoke-BuildGuard caps N at. It is never the
    # count of this process's environment. A direct caller that passes none gets a fresh read.
    if ($null -eq $CanonicalCount) { $CanonicalCount = Get-HeavySlotCanonicalCount }
    $psi.Environment['HEAVY_SLOT_COUNT'] = [string][int]$CanonicalCount.Count
    # heavy-slot passes an inherited HEAVY_SLOT_HELD through for a live ancestor that holds ANY slot of the set, whatever its
    # slot count, so an ancestor run with HEAVY_SLOT_COUNT=2 on slot 1 would admit this build beside the canonical holder. The
    # holder is kept only when its held record proves one slot of the canonical set (r2: slot k < the canonical count, of a set of
    # that count); otherwise heavy-slot takes a canonical slot for this build (r7b adversary 01aa4e7b-A2). The line is logged after
    # the launch, so the hung-tool clock still starts first.
    $heldDropped = ''
    if ($env:HEAVY_SLOT_HELD) {
        $notCanonical = Test-HeavySlotHeldCanonical $env:HEAVY_SLOT_HELD ([int]$CanonicalCount.Count)
        if ($notCanonical) {
            foreach ($v in 'HEAVY_SLOT_HELD', 'HEAVY_SLOT_HELD_START', 'HEAVY_SLOT_HELD_NAME') { $null = $psi.Environment.Remove($v) }
            $heldDropped = 'heavy-slot: inherited HEAVY_SLOT_HELD={0} not passed through ({1}); taking the canonical slot' -f $env:HEAVY_SLOT_HELD, $notCanonical
        }
    }
    # A deadline-bound wait is what is left of the deadline NOW, taken after every diagnostic and file step above (each can wait up to
    # 2 s on an undrained pipe), so the queue timeout heavy-slot sets is bounded by the sampled remaining budget plus the shim's start
    # latency (cmd and pwsh start after this sample, and heavy-slot's own clock starts once they have), not by a figure taken earlier
    # (adversary cd45eeb5-A3; Dot I2, e132a66). It is a bound on the wait given, not a guarantee of landing before the deadline.
    # The hung-tool bound is measured from the launch, so it moves with the wait.
    # The holder command is built BEFORE the sample: built after it (its Get-Process, :679, or a slow host), an expired deadline launched
    # with a stale positive wait (adversary 0919ae2e-A1). From the sample to the launch only .NET calls and operators run, never a command
    # (a test reads the syntax tree).
    # Every argument is made a [string] here too, before the sample: an object whose ToString is slow (a caller's) would otherwise run that
    # conversion after it (adversary 9b7006d5-A2).
    # An exclusive-short ticket is labelled mlv:venue-stage:<lane>: heavy-slot demotes the label's first two segments when its overrun check
    # (only on its WaitForExit-timeout path) sees a unit past 15 min, so the single stable key mlv:venue-stage is the only one a demotion can reach (never mlv:<lane>:build or
    # mlv:hub:*). The class and the label are final here, before the deadline sample below.
    $demotion = @{ State = 'na'; Why = ''; Key = '' }
    if ($classArg -ceq 'exclusive-short') {
        $lease.Label = [string]::Concat('mlv:venue-stage:', (Get-HeavySlotLane))
        # What heavy-slot will see for this ticket, read once, read-only, before the launch (r2 Grok G1): a demoted key orders the ticket as
        # shared, and the class line below must say so instead of printing only the class asked for. Only this class reads it (a shared
        # ticket is never ordered by a demotion), and the read is outside the deadline sample below.
        $demoteKey = (@($lease.Label -split ':') | Select-Object -First 2) -join ':'
        $demotion = Get-HeavySlotDemotion $demoteKey
        $demotion.Key = $demoteKey
    }
    $holderCmd = [string](New-HeavySlotHolder $lease.Ready $lease.Stop)
    $head = [string[]]@($cmd, 'run', '--class', $classArg, '--label', $lease.Label, '--eta', $etaArg, '--wait')
    $tail = [string[]]@('--exit-file', $lease.ExitFile, '--', $exe, '-NoProfile', '-NonInteractive', '-EncodedCommand', $holderCmd)
    $logArg = [string]$lease.Log
    if ($deadline.At) {
        $waitMin = [Math]::Min([Math]::Max(($deadline.At - [DateTime]::UtcNow).TotalMinutes, 0.0), $maxMin)
        # The same static format and numeric read-back as above (adversary 84f4e8af-A2); a text that is not this wait launches 0m, never more.
        $num = [string]::Format($inv, '{0:0.##########}', $waitMin)
        $back = 0.0
        if ($num -cmatch '^\d+(\.\d+)?$' -and [double]::TryParse($num, [Globalization.NumberStyles]::AllowDecimalPoint, $inv, [ref]$back) -and
            [Math]::Abs($back - $waitMin) -le 0.01 -and $back -le $maxMin) { $waitArg = [string]::Concat($num, 'm') } else { $waitArg = '0m'; $waitMin = 0.0 }
        $giveUp = [TimeSpan]::FromMinutes($waitMin + $slackMin)
    }
    # cmd quoting, as heavy-slot itself starts a batch child: each argument double-quoted. Its stdout and stderr go to a
    # file, never a pipe, so nothing it writes while it holds the slot can block it (adversary A4).
    $quoted = ($head + [string[]]@([string]$waitArg) + $tail).ForEach({ '"' + ($_ -replace '"', '""') + '"' })
    $psi.Arguments = '/d /v:off /s /c "' + ($quoted -join ' ') + ' >"' + $logArg + '" 2>&1"'
    # The hung-tool clock starts before the launch and before any diagnostic line (r6 sol B1).
    $waitClock = [System.Diagnostics.Stopwatch]::StartNew()
    try { $lease.Process = [System.Diagnostics.Process]::Start($psi) } catch {
        Write-BuildGuardLog "HEAVY_SLOT_WARN label=$Label shim=$cmd start-failed: $($_.Exception.Message); building WITHOUT the machine heavy slot (fail open)"
        return $null
    }
    $admitted = $false
    # The cleanup try begins at the first statement after the launch, so nothing between them can skip its finally.
    try {
        foreach ($s in @($lease.Process.StandardOutput, $lease.Process.StandardError)) { try { $s.Close() } catch { } }
        # The wait printed is the one heavy-slot was given, never the raw option (fable r6b note).
        Write-BuildGuardLog ('heavy-slot: waiting label={0} wait={1} exit-file={2} shim={3}' -f $lease.Label, $waitArg, $lease.ExitFile, $cmd)
        if ($heldDropped) { Write-BuildGuardLog $heldDropped }
        # The class ASKED of heavy-slot, named once per guarded call (both classes). It is not the effective order: the first staged build
        # after the change is evidenced (a heuristic indication, not a proof, until HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1 lands; pass 12 A1)
        # by this line with demoted=false PLUS heavy-slot-order-proof.ps1's verdict=ahead over the ledger, run with
        # -TicketId taken from the BUILD_HEAVY_SLOT_TICKET ticket=<id> class=<class> line printed at admission (the admit line's class and
        # waitedMs are the ask and the wait; the script judges order from the append order plus the bounds those fields give, never from
        # an id stamp alone. Only ahead is a success and it needs heavy-slot's receipts to show one slot; `not-ahead` is retired, and every
        # pair the bounds cannot order prints unknown.)
        # demoted= is the state of the label's demotion key in the RECORD, read before the launch: true (the record names the key; heavy-slot
        # orders the ticket as shared while its state dir is writable), false, unknown
        # (state unreadable or absent: never read as false), or na for a shared ticket, which a demotion never reorders.
        Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_CLASS label={0} class={1} eta={2} demoted={3} utc={4}' -f $lease.Label, $classArg, $etaArg, $demotion.State, [DateTime]::UtcNow.ToString('o'))
        if ($demotion.State -ceq 'true') {
            Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_DEMOTED key={0} label={1} class={2} record=names-key utc={3}' -f $demotion.Key, $lease.Label, $classArg, [DateTime]::UtcNow.ToString('o'))
        } elseif ($demotion.State -ceq 'unknown') {
            Write-BuildGuardLog ('heavy-slot: demotion of key {0} unknown ({1}); read as unknown, not as false' -f $demotion.Key, $demotion.Why)
        }
        # The bound actually used, named once per guarded call and only when a deadline set it: the first staged build after the change
        # is read from this line (wait=, deadline=, and the 60 min default it replaced). After the launch, like every diagnostic here.
        if ($boundNote) {
            Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_WAIT_BOUND label={0} wait={1} source=deadline {2} default={3}m utc={4}' -f $Label, $waitArg, $boundNote, $script:BuildGuardDefaults.HeavySlotWaitMinutes, [DateTime]::UtcNow.ToString('o'))
        }
        while ($true) {
            Send-HeavySlotLines $lease
            # The ready file admits only while the holder it names still runs (checked after the file is seen, and again below).
            if (Test-Path -LiteralPath $lease.Ready -ErrorAction Ignore) {
                $holder = Get-HeavySlotHolderState $lease
                if ($holder -eq 'alive') { break }
                if ($holder -eq 'unreadable') { Exit-HeavySlotUnreadable $lease $Label }
                if ($holder -eq 'gone' -or $lease.Process.HasExited) { Exit-HeavySlotHolderGone $lease }
            }
            $why = ''
            $code = 1
            if ($lease.Process.HasExited) {
                if (Test-Path -LiteralPath $lease.Ready -ErrorAction Ignore) { Exit-HeavySlotHolderGone $lease }
                Send-HeavySlotLines $lease
                $code = $lease.Process.ExitCode
                if ($code -eq 9009) {
                    # cmd's "is not recognized": the shim started but its own interpreter did not (r1 adversary A2).
                    Write-BuildGuardLog "HEAVY_SLOT_WARN label=$Label shim=$cmd not-startable: exit 9009 before admission; building WITHOUT the machine heavy slot (fail open)"
                    Remove-HeavySlotFiles $lease
                    return $null
                }
                $why = Test-HeavySlotMarker $lease $code
                if (-not $why) {
                    Remove-HeavySlotFiles $lease
                    # The stop goes before the typed line here too (r8, 3e68ca85-A2 sibling).
                    if (Test-HeavySlotStopNeeded $lease) { Send-HeavySlotStop $lease }
                    Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REQUEUE label={0} code={1} ticket={2} reason={3} utc={4}' -f $Label, $code, $lease.Ticket, ($lease.Reason -replace '\s+', ' '), [DateTime]::UtcNow.ToString('o'))
                    exit 3
                }
                if ($code -lt 75 -or $code -gt 77) { $why = 'heavy-slot ended before admitting the build' }
            } elseif ($waitClock.Elapsed -ge $giveUp) {
                $why = 'no admission and no exit within the wait plus 15 min'
            }
            if ($why) {
                if ($code -eq 0) { $code = 1 }
                # The stop goes BEFORE the typed line (r6 sol B1): a stdout nobody drains may block that line, never the slot.
                if (Test-HeavySlotStopNeeded $lease) { Send-HeavySlotStop $lease }
                Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_COULD_NOT_CHECK label={0} code={1} reason={2} utc={3}' -f $Label, $code, $why, [DateTime]::UtcNow.ToString('o'))
                exit $code
            }
            Start-Sleep -Milliseconds 250
        }
        Send-HeavySlotLines $lease
        # A line still unfinished at admission is given up to 2 s to end (r4 adversary A2).
        for ($i = 0; $lease.Tail -and $i -lt 20; $i++) { [Threading.Thread]::Sleep(100); Send-HeavySlotLines $lease }
        if ((Get-HeavySlotHolderState $lease) -ne 'alive') { Exit-HeavySlotHolderGone $lease }
        if ($lease.LogUnread -or $lease.Tail) {
            # Its lines (a PIN MISMATCH among them) cannot be checked, so the slot is given back and nothing is built.
            $what = if ($lease.LogUnread) { 'heavy-slot log unreadable at admission' } else { 'heavy-slot log line unfinished at admission' }
            Exit-HeavySlot $lease
            Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_COULD_NOT_CHECK label={0} code=1 reason={1} utc={2}' -f $Label, $what, [DateTime]::UtcNow.ToString('o'))
            exit 1
        }
        # heavy-slot only warns when the script it runs is not the pin (it may have changed after the hash above), so
        # its own PIN MISMATCH line refuses here too, after the slot is given back (r1 adversary A4).
        if (@($lease.Lines | Where-Object { $_ -match 'PIN MISMATCH' }).Count -gt 0) {
            Exit-HeavySlot $lease
            Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REFUSED label={0} reason=pin-mismatch-at-run cli={1} utc={2}' -f $Label, $cli, [DateTime]::UtcNow.ToString('o'))
            exit 3
        }
        Write-HeavySlotTicketLine $lease $classArg
        Write-BuildGuardLog ('heavy-slot: admitted label={0} held={1}' -f $lease.Label, ((Get-Content -LiteralPath $lease.Ready -Raw -ErrorAction SilentlyContinue) -replace '\s', ''))
        $admitted = $true
        return $lease
    } finally {
        # Every way out before admission (exit, throw, Ctrl+C) leaves the stop file while heavy-slot still runs, even when a
        # ready file appeared after the last check, so its holder ends at once instead of holding the machine slot
        # (adversary A2; r1 adversary A1). A holder that outlived heavy-slot (its slot owner killed) gets it too.
        # It is written last, after any lease-file cleanup above, unless a stop was already sent (that one stays until its
        # holder is proven gone, Remove-HeavySlotFiles), and nothing deletes it on this path.
        if (-not $admitted -and -not $lease['StopSent'] -and (Test-HeavySlotStopNeeded $lease)) { Send-HeavySlotStop $lease }
    }
}

function Write-HeavySlotTicketLine($Lease, [string]$Class) {
    # G6 (Grok, r9): the id heavy-slot-order-proof.ps1 takes as -TicketId, printed once on stdout at admission, where no lease-file cleanup
    # reaches it (Remove-HeavySlotFiles / Remove-HeavySlotLeaseFiles delete the .log, .ready, .stop and .exit.json beside the lock, never stdout).
    # The id is on heavy-slot's own "HEAVY-SLOT TICKET <id> <nonce>" stderr line; without that line it is 'unknown', never guessed.
    foreach ($l in $Lease.Lines) { if ($l -match '^HEAVY-SLOT TICKET (\S+) ') { $Lease.Ticket = $Matches[1] } }
    $id = if ($Lease.Ticket) { $Lease.Ticket } else { 'unknown' }
    Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_TICKET ticket={0} class={1}' -f $id, $Class)
}

function Exit-HeavySlot($Lease, [switch]$ActionStarted) {
    # Gives the slot back: the holder sees the stop file and exits, so heavy-slot releases. The build's verdict
    # never depends on this; a release that does not end cleanly is a WARN only.
    if (-not $Lease) { return }
    # The holder (or heavy-slot) ended before the stop file: part of the build ran without the machine slot. The build
    # is not failed for it (the slot is a throttle, not a correctness lock), but the line lets a receipt call it unprotected.
    # Only a release after the action started says so (r10, sol r9 B1): every other one ran nothing, so a lost holder there
    # is the before-action REQUEUE line, and the caller's own refusal line and exit code follow it unchanged.
    $lost = $Lease.Process.HasExited -or (Get-HeavySlotHolderState $Lease) -ne 'alive'
    Send-HeavySlotStop $Lease
    if ($lost -and $ActionStarted) {
        $line = 'HEAVY_SLOT_LOST_DURING_ACTION label={0} code={1} utc={2}' -f $Lease.BuildLabel, (Get-HeavySlotExitCode $Lease), [DateTime]::UtcNow.ToString('o')
        Write-BuildGuardLog $line
        # Warning-only (r6b adversary A2) and bounded (r8, 3e68ca85-A2): a stdout that is closed, gone or undrained never turns a
        # finished action into a throw or a wait.
        Write-BuildGuardTyped $line
    }
    $code = 'unknown'
    if ($Lease.Process.WaitForExit(60000)) {
        $code = [string]$Lease.Process.ExitCode
        Send-HeavySlotLines $Lease
        if ($lost) { Write-BuildGuardLog ('heavy-slot: ended before release label={0}' -f $Lease.Label) }
        elseif ($Lease.Process.ExitCode -ne 0) { Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} heavy-slot ended with {1} after release' -f $Lease.Label, $Lease.Process.ExitCode) }
        else { Write-BuildGuardLog ('heavy-slot: released label={0}' -f $Lease.Label) }
        Remove-HeavySlotLeaseFiles $Lease
    } else {
        # The stop file stays: a holder that has not been scheduled yet must still see it (adversary A3).
        Send-HeavySlotLines $Lease
        Write-BuildGuardLog ('HEAVY_SLOT_WARN label={0} heavy-slot did not end within 60 s of release; the stop file stays at {1}' -f $Lease.Label, $Lease.Stop)
    }
    if ($lost -and -not $ActionStarted) {
        # The same line Exit-HeavySlotHolderGone prints before the action, written after the release like the refusals are.
        foreach ($l in $Lease.Lines) { if ($l -match '^HEAVY-SLOT TICKET (\S+) ') { $Lease.Ticket = $Matches[1] } }
        $gone = if ($Lease.Gone) { $Lease.Gone } else { 'holder-exited' }
        Write-BuildGuardTyped ('BUILD_HEAVY_SLOT_REQUEUE label={0} code={1} ticket={2} reason={3}-before-action utc={4}' -f $Lease.BuildLabel, $code, $Lease.Ticket, $gone, [DateTime]::UtcNow.ToString('o'))
    }
}

function Invoke-BuildGuard {
    param(
        [Parameter(Mandatory = $true)] [scriptblock]$Action,
        [string]$Label = 'build',
        [int]$RequestedJobs = 0,
        [string]$ExemptReason = '',
        [switch]$NoSlot,
        [hashtable]$Options = @{}
    )
    # r9 (adversary 46f83a19-A1, A2): the guard's own cmdlets run with no caller parameter defaults (a caller's
    # 'Get-Content:ErrorAction'='Continue' outranked every helper's Stop scope, so an error record reached the host) and no
    # verbose, debug, warning or information records (-Verbose on the command line made the CIM probes write verbose records the
    # host renders synchronously, past the bounded writers). Both are local to this call; the action gets the caller's back.
    # r10 (adversary a2bdda36-A1): nor WhatIf or a confirm prompt (an inherited $WhatIfPreference=$true made the stop file's
    # Set-Content a silent no-op, so the holder kept the slot after the release).
    # r11 (sol r10 B1): a caller's AllScope preference or defaults is ONE variable in every scope, so handing the action the
    # caller's value also handed it to every release after the action: the stop file's Set-Content and the lock and lease-file
    # deletes became successful WhatIf no-ops and the holder kept the machine slot. So the guard's own values are set again
    # after the action, before any release, and the caller's come back last, once both slots are given back. Both are
    # dot-sourced (they assign in the scope that runs them) and are plain assignments, never a cmdlet (r10, a2bdda36-A2).
    # Neither ever throws (r11 adversary 08736d55-A2): a variable the action made ReadOnly or Constant is skipped, never a
    # throw before a release; every release write and delete is a .NET call, never a cmdlet (r13). The guard's values are
    # set inside the try whose finally gives the caller's back, so no throw after them leaves them (08736d55-A1). Values the
    # guard cannot set on the way in (the caller made one ReadOnly) are a throw before anything is taken, never a run under
    # the caller's (6b8295aa-A1). $ErrorActionPreference comes back too: the guard's helpers set it to Stop, and an AllScope
    # one is the caller's own variable (6b8295aa-A3).
    $callerDefaults = $PSDefaultParameterValues
    $callerPrefs = @{ VerbosePreference = $VerbosePreference; DebugPreference = $DebugPreference; WarningPreference = $WarningPreference
        InformationPreference = $InformationPreference; WhatIfPreference = $WhatIfPreference; ConfirmPreference = $ConfirmPreference
        ErrorActionPreference = $ErrorActionPreference }
    # r13 (sol r12 B2): an action that locks the restored AllScope defaults (ReadOnly) makes the assignment below a no-op, and
    # every release cmdlet ran under them ('Set-Content:PassThru' wrote 'stop' into the action's output, 'Remove-Item:Exclude'
    # kept the lock and lease files). A ReadOnly variable still holds a dictionary that can be written, so its own 'Disabled'
    # switch turns every default off for the release, and the caller's value of that key comes back with the rest.
    $defaultsOff = $null
    $guardPrefs = {
        trap { continue }
        $PSDefaultParameterValues = @{}
        if (-not $defaultsOff -and $PSDefaultParameterValues -is [System.Collections.IDictionary] -and $PSDefaultParameterValues.Count) {
            $defaultsOff = @{ Map = $PSDefaultParameterValues; Had = $PSDefaultParameterValues.Contains('Disabled'); Value = $PSDefaultParameterValues['Disabled'] }
            $PSDefaultParameterValues['Disabled'] = $true
        }
        $VerbosePreference = 'SilentlyContinue'; $DebugPreference = 'SilentlyContinue'
        $WarningPreference = 'SilentlyContinue'; $InformationPreference = 'SilentlyContinue'
        $WhatIfPreference = $false; $ConfirmPreference = 'None'
    }
    $callerPrefsBack = {
        trap { continue }
        $VerbosePreference = $callerPrefs.VerbosePreference; $DebugPreference = $callerPrefs.DebugPreference
        $WarningPreference = $callerPrefs.WarningPreference; $InformationPreference = $callerPrefs.InformationPreference
        $WhatIfPreference = $callerPrefs.WhatIfPreference; $ConfirmPreference = $callerPrefs.ConfirmPreference
        $ErrorActionPreference = $callerPrefs.ErrorActionPreference
        $PSDefaultParameterValues = $callerDefaults
        if ($defaultsOff) {
            if ($defaultsOff.Had) { $defaultsOff.Map['Disabled'] = $defaultsOff.Value } else { $defaultsOff.Map.Remove('Disabled') }
            $defaultsOff = $null
        }
    }
    # The machine heavy slot is the OUTERMOST lock of a build: the memory floor and the build slot below nest inside it,
    # and the outer finally gives it back on every way out, a throw a Library caller catches included (adversary A2).
    $heavy = $null
    # Set only on the line before the action runs: a release reached before it never reports a loss "during" it (r10).
    $actionStarted = $false
    try {
        . $guardPrefs
        if ($PSDefaultParameterValues.Count -or $WhatIfPreference -or $ConfirmPreference -ne 'None' -or $VerbosePreference -ne 'SilentlyContinue' -or
            $DebugPreference -ne 'SilentlyContinue' -or $WarningPreference -ne 'SilentlyContinue' -or $InformationPreference -ne 'SilentlyContinue') {
            throw 'build-guard: a caller preference or $PSDefaultParameterValues is read-only, so the guard cannot run under its own values; nothing was taken'
        }
        $o = @{}
        foreach ($k in $script:BuildGuardDefaults.Keys) { $o[$k] = $script:BuildGuardDefaults[$k] }
        foreach ($k in $Options.Keys) { $o[$k] = $Options[$k] }
        $exempt = Get-BuildGuardExemptReason $ExemptReason
        if (-not $exempt) { $exempt = Get-BuildGuardExemptReason $env:MLV_BUILD_GUARD_EXEMPT }
        if ($exempt) {
            $line = 'BUILD_GUARD_EXEMPT label={0} reason={1} utc={2} pid={3}' -f $Label, $exempt, [DateTime]::UtcNow.ToString('o'), $PID
            Write-BuildGuardLog $line
            try {
                # Through the one resolver (r9): a log path that cannot be used is logged, never an error record.
                $log = Resolve-BuildGuardPath $o.ExemptLogPath -NeedParent
                if ($log.Why) { throw $log.Why }
                $why = New-BuildGuardDirectory $log.Parent
                if ($why) { throw $why }
                Add-BuildGuardLogLine -Path $log.Full -Line $line -Encoding ([Text.Encoding]::ASCII)
            } catch { Write-BuildGuardLog "exemption log not written: $($_.Exception.Message)" }
        }
        if ($NoSlot) {
            # -NoSlot is for a caller that builds nothing (-PrintJobs): it takes neither slot, so the bypass is a typed line a
            # receipt can classify, never a silent one (r4 adversary A1).
            Write-BuildGuardLog ('BUILD_GUARD_NO_SLOT label={0} reason=-NoSlot: no machine heavy slot and no build slot taken; for callers that build nothing' -f $Label)
            # r3 (adversary bc7014fd-A2 sibling): -NoSlot never reaches Enter-HeavySlot's frozen-variable refusal, yet its N and job count read
            # the defaults (the memory floor divides free memory into slots): defaults a caller froze before dot-sourcing kept the caller's.
            $frozen = $ExecutionContext.SessionState.PSVariable.Get('script:BuildGuardDefaults')
            if ($null -ne $frozen -and ($frozen.Options -band ([System.Management.Automation.ScopedItemOptions]::AllScope -bor [System.Management.Automation.ScopedItemOptions]::ReadOnly -bor [System.Management.Automation.ScopedItemOptions]::Constant))) {
                Write-BuildGuardTyped ('BUILD_GUARD_REFUSED label={0} reason=caller-frozen-variable name=BuildGuardDefaults utc={1}' -f $Label, [DateTime]::UtcNow.ToString('o'))
                exit 2
            }
        }
        # BUILD-SLOT-SCALE-TO-HOST-1 r2: the canonical machine heavy-slot count, read once from the registry (never this process's
        # environment): heavy-slot gets it as HEAVY_SLOT_COUNT, and it caps N below.
        $heavyCount = Get-HeavySlotCanonicalCount
        if (-not $NoSlot) {
            # The lock path is resolved once, before anything is taken, and every later use is the full path (r9, 2ab4b1b6-A1):
            # one that cannot be is a typed refusal here, never a throw the host renders past the bounded writer.
            $o.LockPath = (Get-BuildGuardLockPath $o $Label).Full
            $heavy = Enter-HeavySlot -Options $o -Label $Label -CanonicalCount $heavyCount
        }
        # r6 sol B4: the runspace the bounded lock reads use is opened before the deadline starts (see Initialize-BuildGuardScanRunspace).
        if ([double]$o.DeadlineMinutes -gt 0 -and -not $NoSlot) { Initialize-BuildGuardScanRunspace }
        $started = [DateTime]::UtcNow
        $deadline = $started.AddMinutes($o.DeadlineMinutes)
        # r12 (sol r11 B2): a positive deadline bounds the whole admission, the last look included. A deadline of 0 or less
        # is one look, admitted or refused, as before.
        $bounded = [double]$o.DeadlineMinutes -gt 0
        # The CIM probes (memory, processes, the OS processor count) take their timeout from what is left of it (adversary e4fa3319-A1).
        $o['DeadlineUtc'] = if ($bounded) { $deadline } else { $null }
        $ticket = $null
        $lastHeld = ''
        $mem = @{ PhysGB = 0.0; CommitGB = 0.0 }
        # BUILD-SLOT-SCALE-TO-HOST-1: the explicit slot count is judged once; a refused one is one typed stderr line and the computed N.
        $slotOverride = Resolve-BuildGuardSlotOverride $o['BuildSlots'] ([Environment]::GetEnvironmentVariable('MLV_BUILD_SLOTS'))
        if ($slotOverride.Refused) { Write-BuildGuardStderr $slotOverride.Refused }
        $slotCount = 1
        $slotBasis = 'computed'
        $slotProcs = $null
        # adversary 4921c603-A1, r2: the machine heavy slot is taken before the build slot, and admits at most the canonical count of
        # builds at once (heavy-slot runs with the registry count, $heavyCount). While a build runs under it (its own lease, or an
        # ancestor's exported HEAVY_SLOT_HELD) no more than that many guarded builds can run, so N is capped at the count
        # (slotBasis=heavy-slot-count:<n>:<scope>+<computed|override|override-memory-capped>): dividing the share by more would only
        # shrink the builds that run. -PrintJobs takes no slot, so it answers for the build it stands for: under the heavy slot when
        # a shim resolves. Without a usable heavy-slot (fail open) the count does not apply.
        # r3 (adversary bc7014fd-A1): only a CANONICAL holder counts (Test-BuildGuardUnderHeavySlot), never a nonblank inherited HEAVY_SLOT_HELD
        # or a lease heavy-slot admitted without its slot (owner=none): those builds run without the slot, at the computed N and its share.
        $under = Test-BuildGuardUnderHeavySlot -Lease $heavy -NoSlot ([bool]$NoSlot) -Options $o -CanonicalCount $heavyCount
        if ($under.Why) { Write-BuildGuardLog ('heavy-slot: {0}; the heavy-slot count does not cap N' -f $under.Why) }
        if ($under['Inherited'] -and [string]$o['HeavySlotClass'] -ceq 'exclusive-short') {
            Write-BuildGuardLog 'heavy-slot: exclusive-short was asked, but this build runs under an ancestor''s one shared slot (heavy-slot passes it through before its class): sized as one of the canonical count, not as the whole machine'
        }
        # r4 (fable B1): an exclusive-short build holds every slot of the set, so only ONE build runs and its share is not divided.
        $heavyCap = if ($under.Under -and $under.Whole) { 1 } elseif ($under.Under) { [int]$heavyCount.Count } else { 0 }
        $heavyBasisTag = if ($under.Under -and $under.Whole) { 'heavy-slot-whole' } else { 'heavy-slot-count' }
        while ($true) {
            $mem = Get-BuildGuardMemory -Options $o
            $memOk = [bool]$exempt -or ($mem.PhysGB -ge $o.MinFreePhysGB -and $mem.CommitGB -ge $o.MinFreeCommitGB)
            # N from this admission sample (header item 2). The processor count is read once, and only when memory alone allows N >= 2.
            $slotFree = Get-BuildGuardJobsFreeGB $mem
            # r4 (fable B2): each build keeps the 2-job minimum at the per-job budget, so N's memory bound divides by what ONE build costs at
            # that minimum, not by the floor alone: max(-MinFreePhysGB, 2 x per-job GB). The override's memory cap below uses it too.
            $floorGB = Get-BuildGuardSlotFloorGB $o
            if ($slotOverride.Slots -gt 0) {
                # adversary d060c362-A2: an override never goes past the memory bound, so every one of its N builds keeps its own floor
                # of the admission sample (8 slots on 10 GB gave 8 x -j2 against 10 GB). It may still go past the processor bound.
                $slotCount = $slotOverride.Slots
                $slotBasis = 'override'
                # 64 = 8 slots x 8 processors: only the memory bound applies to an override.
                $memCap = (Resolve-BuildGuardSlotCount -LogicalProcessors 64 -FreePhysGB $slotFree -FloorGB $floorGB).Slots
                if ($memCap -lt $slotCount) { $slotCount = $memCap; $slotBasis = 'override-memory-capped' }
            } else {
                $slotBasis = 'computed'
                # The processor count is not read when the heavy-slot count is 1: N is 1 whatever it says.
                if ($null -eq $slotProcs -and $heavyCap -ne 1 -and (-not ($floorGB -gt 0) -or [math]::Floor([math]::Max(0.0, $slotFree) / $floorGB) -ge 2)) { $slotProcs = Get-BuildGuardSlotProcs $o }
                $slotCount = (Resolve-BuildGuardSlotCount -LogicalProcessors ([int]($slotProcs ?? 0)) -FreePhysGB $slotFree -FloorGB $floorGB).Slots
            }
            if ($heavyCap -gt 0) {
                if ($heavyCap -lt $slotCount) { $slotCount = $heavyCap }
                # whole-machine: the registry count is named (not the cap of 1), so the line still shows what heavy-slot was given.
                $slotBasis = '{0}:{1}:{2}+{3}' -f $heavyBasisTag, $(if ($under.Whole) { [int]$heavyCount.Count } else { $heavyCap }), $heavyCount.Scope, $slotBasis
            }
            $o['SlotCount'] = $slotCount
            # r6 sol B1: this build's planned memory, an upper bound of what its job count will be (the processor count and the peer halving
            # only lower it; Get-BuildGuardJobs reads the same sample and slot count), recorded in its slot file so that a build admitted
            # beside it sees what it still has to allocate (Invoke-BuildSlotAcquire).
            $reserveJobs = (Get-BuildGuardJobChoice -LogicalProcessors 1024 -FreePhysGB $slotFree -PeersLive $false -PerJobGB ((Resolve-BuildGuardJobInputs -Options $o -ActualProcessors 1).PerJobGB) -Cap 16 -Slots $slotCount).Jobs
            if ($RequestedJobs -gt 0) { $reserveJobs = [math]::Min($reserveJobs, $RequestedJobs) }
            $o['ReserveGB'] = [math]::Round([double]$reserveJobs * [double](Resolve-BuildGuardJobInputs -Options $o -ActualProcessors 1).PerJobGB, 2)
            $o['AdmitFreePhysGB'] = [double]$slotFree
            $o['AdmitFreeCommitGB'] = [double]$mem.CommitGB
            $held = ''
            $scanTimedOut = $false
            if ($memOk) {
                if ($NoSlot) { break }
                # Never past the deadline (r12, sol r11 B2 sibling): the slot mutex waits at most what is left of it.
                $mutexWaitMs = 15000
                if ($bounded) { $mutexWaitMs = [int][math]::Max(0, [math]::Min(15000, [math]::Ceiling(($deadline - [DateTime]::UtcNow).TotalMilliseconds))) }
                $slot = Invoke-BuildSlotAcquire -Options $o -Label $Label -MutexWaitMs $mutexWaitMs -SlotCount $slotCount
                if ($slot.Acquired) { $ticket = $slot.Ticket; break }
                if ($slot['Refused']) {
                    # The heavy slot goes back before the typed refusal (r6 sol B1), as at the deadline below.
                    Exit-HeavySlot $heavy
                    $heavy = $null
                    Exit-BuildGuardPathRefused $Label 'LockPath' $o.LockPath $slot.Refused
                }
                $held = $slot.Held
                # r6 sol B4: a numbered-lock read that outlasted the look's bound (the admission deadline, or 1.5 s after the look began when
                # the deadline had already passed: Invoke-BuildSlotAcquire) is the end of admission: both holds go back now, typed BUSY,
                # with the reason of the last look that finished beside it.
                if ($slot['TimedOut']) {
                    $scanTimedOut = $true
                    if ($lastHeld) { $held = '{0} (last full look: {1})' -f $slot.Held, $lastHeld }
                } elseif ($held) { $lastHeld = $held }
            }
            if ($scanTimedOut -or [DateTime]::UtcNow -ge $deadline) {
                $waited = [int]([DateTime]::UtcNow - $started).TotalSeconds
                # The machine heavy slot is given back BEFORE the typed refusal (r6 sol B1): a stdout nobody drains may block
                # that line, never the slot. Nothing is built after it; $heavy is cleared only once the release has run.
                Exit-HeavySlot $heavy
                $heavy = $null
                if (-not $memOk) {
                    Write-BuildGuardTyped ('BUILD_MEM_REFUSED label={0} freePhysGB={1} freeCommitGB={2} need={3}/{4} waitedSec={5} utc={6}' -f $Label, $mem.PhysGB, $mem.CommitGB, $o.MinFreePhysGB, $o.MinFreeCommitGB, $waited, [DateTime]::UtcNow.ToString('o'))
                } else {
                    Write-BuildGuardTyped ('BUILD_SLOT_BUSY label={0} heldBy=[{1}] waitedSec={2} utc={3}' -f $Label, $held, $waited, [DateTime]::UtcNow.ToString('o'))
                }
                exit 3
            }
            # r11 (sol r10 B2): never past the deadline, on the memory wait and the local-slot-busy path alike: a -PollSeconds
            # longer than what is left (3600 against 0.6 s) slept that long with the machine heavy slot held. The next look is
            # at the deadline, which gives the slot back and refuses above. A NaN or negative poll is no sleep.
            $sleepMs = [math]::Min([double]$o.PollSeconds * 1000,[math]::Ceiling(($deadline - [DateTime]::UtcNow).TotalMilliseconds))
            if (-not ($sleepMs -gt 0)) { $sleepMs = 0 }
            Start-Sleep -Milliseconds ([int][math]::Min($sleepMs, [int]::MaxValue))
        }
        try {
            # The admission sample is the memory the job count scales to (BUILD-GUARD-JOBS-SCALE-TO-HOST-1).
            $o['JobsFreePhysGB'] = Get-BuildGuardJobsFreeGB $mem
            $choice = Get-BuildGuardJobs -Options $o -SelfPid $PID
            $jobs = $choice.Jobs
            if ($RequestedJobs -gt 0) { $jobs = [math]::Min($jobs, $RequestedJobs) }
            # The action starts only under a live heavy slot (r2 adversary A1): a slot lost while waiting for memory, the
            # build slot or the process census is a REQUEUE with nothing built, not a build classified as unprotected
            # afterwards. The check is the last step before the action (r3b adversary A1: the census can take seconds).
            # Every caller (command mode, build-release, qscreen-probe, the attr-3 assembler) reaches its action through here.
            # The admitted line is written between two checks: a write to a stderr nobody drains can block for as long as it
            # likes, so the slot is checked again after it, with nothing left between that check and the action (r4 sol B3).
            for ($check = 1; $check -le 2; $check++) {
                if ($heavy -and (Get-HeavySlotHolderState $heavy) -ne 'alive') {
                    $lost = $heavy
                    $heavy = $null
                    # The stop is sent even when the build-slot release throws (r6b adversary A1): $heavy is already
                    # cleared, so the outer finally would not send it.
                    try { Remove-BuildSlot $ticket } finally { $ticket = $null; Exit-HeavySlotHolderGone $lost 'before-action' }
                }
                # r12 (sol r11 B2, adversary d4a586f2-A1): the one deadline check after every way in, at the gate itself.
                # The clamped sleep wakes at the deadline, so a look that then passed (memory back, a slot freed, a slow
                # acquisition) broke out of the wait and started the action after expiry, and so did a slow census. Past a
                # positive deadline the build slot goes back, then the machine slot, then the typed refusal; nothing is built.
                if ($bounded -and [DateTime]::UtcNow -ge $deadline) {
                    try { Remove-BuildSlot $ticket } finally { $ticket = $null }
                    Exit-HeavySlot $heavy
                    $heavy = $null
                    Write-BuildGuardTyped ('BUILD_SLOT_BUSY label={0} heldBy=[deadline-expired-before-admission] waitedSec={1} utc={2}' -f $Label, [int]([DateTime]::UtcNow - $started).TotalSeconds, [DateTime]::UtcNow.ToString('o'))
                    exit 3
                }
                if ($check -eq 1) {
                    Write-BuildGuardLog ('admitted label={0} jobs={1} reason={2} peers=[{3}] freePhysGB={4} freeCommitGB={5} slot={6} hostProcs={7} perJobGB={8} jobsCap={9} bound={10} requested={11} slots={12} slotBasis={13} slotIndex={14}' -f $Label, $jobs, $choice.Reason, ($choice.Peers -join ','), $mem.PhysGB, $mem.CommitGB, $(if ($ticket) { 'held' } else { 'none' }), ($choice.Procs ?? 'na'), [string]($choice.PerJobGB ?? 'na'), ($choice.Cap ?? 'na'), ($choice.Bound ?? 'na'), $RequestedJobs, $slotCount, $slotBasis, $(if ($ticket) { $ticket.Index } else { 'none' }))
                }
            }
            $actionStarted = $true
            & {
                param($Jobs)
                # Plain assignments, never a cmdlet: one run with the caller's defaults just restored ('Set-Variable:PassThru',
                # say) would write into the action's output (r10, adversary a2bdda36-A2).
                . $callerPrefsBack
                & $Action $Jobs
            } $jobs
        } finally {
            # The guard's own values again before the build-slot release: an AllScope caller value restored above is the one
            # this scope reads too, and so is anything the action set in one (r11).
            . $guardPrefs
            Remove-BuildSlot $ticket
        }
    } finally {
        # Queued guard lines go out last, once nothing is held (r7b, adversary 8d0c73bd-A1), the typed lines with them (r8).
        # The caller's preferences come back after both (r11): for an AllScope one this is the caller's own variable.
        . $guardPrefs
        try {
            try { Exit-HeavySlot $heavy -ActionStarted:$actionStarted } finally { Close-BuildGuardScanRunspace; Complete-BuildGuardOutput }
        } finally { . $callerPrefsBack }
    }
}

if ($Library) { return }

function Exit-BuildGuardError($ErrorRecord, [string]$Label) {
    # r9 backstop (adversary 2ab4b1b6-A1 class): in command mode nothing caught a throw out of Invoke-BuildGuard, and the host
    # rendered it to stderr synchronously, past the bounded writer, while an ancestor's heavy slot may be held. A Library caller
    # still gets the throw. Invoke-BuildGuard's finally has given back every slot of its own by now, so the throw becomes one
    # typed line, bounded like the others, and exit 1.
    if ($ErrorRecord.Exception -is [System.Management.Automation.PipelineStoppedException]) { throw $ErrorRecord }
    $e = $ErrorRecord.Exception
    if ($e -is [System.Management.Automation.MethodInvocationException] -and $e.InnerException) { $e = $e.InnerException }
    Write-BuildGuardTyped ('BUILD_GUARD_ERROR label={0} code=1 reason={1}: {2} utc={3}' -f $Label, $e.GetType().Name, ($e.Message -replace '\s+', ' '), [DateTime]::UtcNow.ToString('o'))
    Complete-BuildGuardOutput
    exit 1
}

$guardOptions = @{
    MinFreePhysGB     = $MinFreePhysGB
    MinFreeCommitGB   = $MinFreeCommitGB
    PollSeconds       = $PollSeconds
    DeadlineMinutes   = $DeadlineMinutes
    LockExpiryMinutes = $LockExpiryMinutes
    LockPath          = $LockPath
    MutexName         = $MutexName
    ExemptLogPath     = $ExemptLogPath
    MemoryProbeFile   = $MemoryProbeFile
    ProcessTableFile  = $ProcessTableFile
    HostLogicalProcessors = $HostLogicalProcessors
    PerJobPeakGB      = $PerJobPeakGB
    HeavySlotCmd         = $HeavySlotCmd
    HeavySlotSha256      = $HeavySlotSha256
    HeavySlotEtaMinutes  = $HeavySlotEtaMinutes
    HeavySlotWaitMinutes = $HeavySlotWaitMinutes
    HeavySlotClass       = $HeavySlotClass
    BuildSlots           = $BuildSlots
}
if ($PrintJobs) {
    try { Invoke-BuildGuard -Label $Label -RequestedJobs $RequestedJobs -ExemptReason $ExemptReason -NoSlot -Options $guardOptions -Action {
        param($Jobs)
        Write-Output "-j$Jobs"
    } } catch { Exit-BuildGuardError $_ $Label }
    exit 0
}

# The two usage errors are bounded like every guard line (r8, 3e68ca85-A2 sibling): an ancestor's heavy slot may be held until
# this guard ends.
if (-not $Command.Trim()) {
    Write-BuildGuardStderr 'build-guard: no build command given. Use -PrintJobs, or: build-guard.ps1 -Command "<fragment with {JOBS}>"'
    Complete-BuildGuardStderr
    exit 2
}

# The verdict is the FIRST failure in the fragment, which is a sequence (BUILD-GUARD BG-01, BG-02, BG-03):
#   - a native command that exits non-zero stops the fragment, and its own code is returned (9 stays 9), so
#     a failed qmake cannot be hidden by a later make that exits 0 (PSNativeCommandUseErrorActionPreference);
#   - a command that cannot start, an error record or a throw stops the fragment and exits 1 (these never
#     touch LASTEXITCODE, so the guard used to exit 0);
#   - an error record written with an explicit -ErrorAction Continue does not stop the fragment, but it is
#     collected by -ErrorVariable and still fails the verdict. This fails closed: a record that was
#     silenced (SilentlyContinue) or caught by a try/catch in the fragment is collected too. Only
#     -ErrorAction Ignore drops a record.
#   - a native failure the fragment caught, or ran in a child scope or under SilentlyContinue, is collected
#     the same way, so a later command that exits 0 cannot overwrite it (BG-04): the verdict is the first
#     failing native code. A fragment that turns native errors off ($PSNativeCommandUseErrorActionPreference
#     = $false, or Ignore) leaves no record, and only its final code is judged.
# Every way out of the fragment reaches Resolve-BuildGuardFragmentVerdict: falling off the end, a failing
# native command, a terminating error, and an 'exit', 'break' or 'continue' that leaves the fragment. That
# last group cannot be caught, so the verdict is taken in a finally and replaces the fragment's own exit
# (the slot is still released by Invoke-BuildGuard's finally). Each 'exit' statement in the fragment is
# rewritten to record its code first; a fragment that leaves any other way records nothing and fails.
# Native stderr (compiler warnings, with or without 2>&1) is not an error record here and fails nothing.
function Set-BuildGuardFragmentExit($Code) {
    # Records the code of an 'exit' in the fragment, then hands it back to that exit unchanged.
    $script:BuildGuardFragmentExit = [int]$Code
    return $script:BuildGuardFragmentExit
}

function ConvertTo-BuildGuardFragment([string]$Text) {
    # 'exit X' becomes 'exit (Set-BuildGuardFragmentExit (X))' and a bare 'exit' records 0, which is what
    # pwsh exits with. Text that does not parse, before or after, is returned as given: it then fails as a
    # parse error, or leaves unrecorded, and both are failures.
    $tokens = $null
    $parseErrors = $null
    $ast = [System.Management.Automation.Language.Parser]::ParseInput($Text, [ref]$tokens, [ref]$parseErrors)
    if (@($parseErrors).Count -gt 0) { return $Text }
    $edits = @(foreach ($node in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.ExitStatementAst] }, $true)) {
            if ($node.Pipeline) {
                [pscustomobject]@{ At = $node.Pipeline.Extent.EndOffset; Order = 0; Text = '))' }
                [pscustomobject]@{ At = $node.Pipeline.Extent.StartOffset; Order = 1; Text = '(Set-BuildGuardFragmentExit (' }
            } else {
                [pscustomobject]@{ At = $node.Extent.EndOffset; Order = 0; Text = ' (Set-BuildGuardFragmentExit 0)' }
            }
        })
    if ($edits.Count -eq 0) { return $Text }
    $rewritten = $Text
    foreach ($edit in ($edits | Sort-Object -Property @{ Expression = 'At'; Descending = $true }, Order)) {
        $rewritten = $rewritten.Insert($edit.At, $edit.Text)
    }
    $parseErrors = $null
    [void][System.Management.Automation.Language.Parser]::ParseInput($rewritten, [ref]$tokens, [ref]$parseErrors)
    if (@($parseErrors).Count -gt 0) { return $Text }
    return $rewritten
}

function Resolve-BuildGuardFragmentVerdict {
    # The one verdict for every way out of the fragment. $Code is the fragment's own code: the failing native
    # command's, the one its 'exit' gave, or 0. Every native failure is observed from its record, even one the
    # fragment caught or ran in a child scope (BG-04), and the first one is remembered:
    #   - a non-zero code is kept (9 stays 9, 'exit 5' stays 5);
    #   - a zero code with a native failure observed becomes that FIRST native code (a later success, a catch,
    #     'exit $LASTEXITCODE' or 'return' cannot overwrite it), reason native-failure-overwritten;
    #   - a zero code with only other error records becomes 1.
    # BUILD_GUARD_COMMAND_FAILED is printed for any record the code does not already report. The code reports
    # one record only: the last native failure, when its exit code is the code.
    param([string]$Label, [string]$Via, [int]$Code, $Collected, $Failure, [string]$Unrecorded = '')
    $native = [System.Management.Automation.NativeCommandExitException]
    $records = [System.Collections.Generic.List[object]]::new()
    $natives = [System.Collections.Generic.List[object]]::new()
    $all = @(@($Collected) | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] })
    if ($Failure) { $all += $Failure }
    foreach ($item in $all) {
        $exception = if ($item -is [System.Management.Automation.ErrorRecord]) { $item.Exception } else { $item }
        $list = $records
        if ($exception -is $native) { $list = $natives }
        $seen = $false
        foreach ($r in $list) { if ([object]::ReferenceEquals($r, $exception)) { $seen = $true } }
        if (-not $seen) { $list.Add($exception) }
    }
    $unreported = $natives.Count
    if ($Code -ne 0 -and $natives.Count -gt 0 -and $natives[$natives.Count - 1].ExitCode -eq $Code) { $unreported-- }
    if ($records.Count -eq 0 -and $unreported -eq 0 -and -not $Unrecorded) { return $Code }
    $overwritten = $Code -eq 0 -and $natives.Count -gt 0
    $verdict = if ($Code -ne 0) { $Code } elseif ($overwritten) { [int]$natives[0].ExitCode } else { 1 }
    if ($overwritten) {
        $reason = 'native-failure-overwritten: ' + $natives[0].GetType().Name + ': ' + $natives[0].Message
    } elseif ($records.Count -gt 0) {
        $reason = $records[0].GetType().Name + ': ' + $records[0].Message
    } elseif ($unreported -gt 0) {
        $reason = 'earlier-native-failure: ' + $natives[0].GetType().Name + ': ' + $natives[0].Message
    } else {
        $reason = $Unrecorded
    }
    Write-BuildGuardStderr (('BUILD_GUARD_COMMAND_FAILED label={0} lastNativeExit={1} errors={2} exit={3} via={4} reason={5}' -f $Label, [int]$global:LASTEXITCODE, ($records.Count + $unreported), $verdict, $Via, ($reason -replace '\s+', ' ')))
    return $verdict
}

if ($PSVersionTable.PSVersion -lt [version]'7.4') {
    Write-BuildGuardStderr "build-guard: command mode needs PowerShell 7.4+ (native exit codes stop the fragment); this is $($PSVersionTable.PSVersion)"
    Complete-BuildGuardStderr
    exit 2
}
$script:BuildGuardCommandExit = 0
# The action catches every way out of the fragment, so the backstop sees only an admission throw (r9).
try { Invoke-BuildGuard -Label $Label -RequestedJobs $RequestedJobs -ExemptReason $ExemptReason -Options $guardOptions -Action {
    param($Jobs)
    $fragment = ConvertTo-BuildGuardFragment ($Command -replace '\{JOBS\}', [string]$Jobs)
    $script:BuildGuardFragmentExit = $null
    $global:LASTEXITCODE = 0
    $ErrorActionPreference = 'Stop'
    $PSNativeCommandUseErrorActionPreference = $true
    $fragmentErrors = $null
    $failure = $null
    $code = 0
    $via = ''   # stays empty only when the fragment left by exit, break or continue
    try {
        & ([scriptblock]::Create("[CmdletBinding()] param()`n" + $fragment)) -ErrorVariable fragmentErrors
        $via = 'end'
        $code = [int]$global:LASTEXITCODE
    } catch [System.Management.Automation.NativeCommandExitException] {
        $via = 'native-exit'
        $code = [int]$_.Exception.ExitCode
        $failure = $_
        Write-BuildGuardLog ('fragment stopped at its first failing native command: exit={0} {1}' -f $_.Exception.ExitCode, $_.Exception.Message)
    } catch {
        $via = 'error'
        $failure = $_
    } finally {
        $left = -not $via
        $unrecorded = ''
        if ($left -and $null -ne $script:BuildGuardFragmentExit) {
            $via = 'exit'
            $code = $script:BuildGuardFragmentExit
        } elseif ($left) {
            $via = 'left'
            $unrecorded = 'the fragment left by an exit, break or continue that recorded no code'
        }
        $script:BuildGuardCommandExit = Resolve-BuildGuardFragmentVerdict -Label $Label -Via $via -Code $code -Collected $fragmentErrors -Failure $failure -Unrecorded $unrecorded
        # The fragment's own exit is still unwinding: replace it with the verdict. Invoke-BuildGuard's
        # finally runs after this and releases the slot.
        if ($left) { exit $script:BuildGuardCommandExit }
    }
} } catch { Exit-BuildGuardError $_ $Label }
exit $script:BuildGuardCommandExit
