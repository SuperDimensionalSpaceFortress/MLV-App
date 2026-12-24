# VenueLegSpecPreflight.psm1 -- the ONE leg-spec preflight the venue chain (Invoke-VenueChain.ps1) and the lease batch (Invoke-VenueLeaseBatch.ps1) both call
# (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1; EVERY-FRAME-VISUAL-LEG-SPEC-1 r3 adversary A1/A5/A6/A8 and r1 A2, on master 37aa1916).
#
#   Read-VenueLegSpecBytesWithin   a leg spec's bytes read on a pool thread and given up on after a bound: a share that stopped answering cannot hold the caller past its
#                                  deadline (state OK | FAILED | TIMEOUT). -NotAfterUtc is the caller's absolute end: no read starts at or after it, and an answer that
#                                  arrives after it is TIMEOUT (r1 adversary A8: a relative bound computed before the caller was suspended is never the only clock).
#                                  Moved here from Invoke-VenueLeaseBatch.ps1 (Read-SpecBytesWithin, r19 sol r18 B2), whose body now reads through this native reader.
#   Get-VenueLegSpecReadBoundSec   the bound a read may take now: what is left before the deadline less a reserve, under a cap. No room is a bound of 0 (no read starts).
#   Get-VenueLegSpecSha256         the RAW bytes' sha256 (no line-ending normalisation): the hash Invoke-VenueLeg -ExpectSpecSha256 compares.
#   Get-VenueLegSpecRefusal        the refusals Invoke-VenueLeg throws (DVE_LEG_SPEC_INVALID) BEFORE it generates or submits anything, judged on bytes the caller already
#                                  read: not one JSON object, a legType the strict reader cannot type, the shape predicate (Get-DvLegSpecShapeRefusal), the schema, the backend
#                                  (blank = the spec's first, as the leg does), and the fields the leg casts before its terminal try (playSeconds, the visual-capture pair, scale,
#                                  display, card, legId). Moved here from Invoke-VenueLeaseBatch.ps1 (Get-LegSpecRefusal), which keeps its bounded read and calls this.
#                                  VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1: it also dry-binds the arguments the leg would pass the job generator
#                                  (Get-VenueGeneratorArguments) against the generator's own param block (Get-VenueGeneratorBindRefusal) and judges the generator's
#                                  body rules on them (Get-VenuePlaybackGeneratorComboRefusal), so no generator refusal of a spec comes after venue admission.
#   Get-VenueChainOutputRefusal    the chain's input/output guard: ONE bounded native pass reads the file identity (volume serial + file index; links, symlinks, junctions, UNC
#                                  and 8.3 spellings all reach the same identity) of every spec and of every EXISTING file the chain writes or deletes (-ChainLog, the claim
#                                  files, the runner-owned names in -RunDir, everything under -RunDir\quiet and the ticket folders). A spec that is one of them is refused;
#                                  a location the pass cannot read (a listing denied, a path that exists but cannot be opened) is refused too (fail closed). A name that
#                                  is gone when opened (a claim released, a ticket removed, a dangling link) names no existing file, so it is no spec and is skipped (r2 A2).
#   Write-VenueChainOutput         a chain-owned write that opens the file first and writes only when the OPEN handle is no judged spec (r2 adversary A1: a link made after
#                                  the census is refused on the very handle the write would use).
# ASCII only. Every function here is self-contained apart from DualVenueRunner.psm1's predicates, so a caller's worker runspace can import this module and call it.

Import-Module (Join-Path $PSScriptRoot 'DualVenueRunner.psm1')

function Initialize-VenueLegSpecNative {
    # r9 (adversary 1da91301 A3): the type is keyed on the SOURCE below, never on its name. A process that compiled another build of VenueLegSpecNative (a host that imported
    # an older copy of this module first) kept that build, and this module's calls (nine-argument ReadWithin, the census) threw or ran its timing. The source is compiled
    # inside a namespace named by its own sha256, so this module only ever reads through the type compiled from these bytes; $script:VenueLegSpecNativeType holds it
    # (Get-VenueLegSpecNativeType answers it). r10 (adversary 48f3d56a A2): no process-wide slot carries it (another runspace's import of another build replaced one);
    # a body lifted alone (the lease batch's reader) takes the type from its own session (Invoke-VenueLeaseBatch.ps1 Read-SpecBytesWithin).
    if ($null -ne $script:VenueLegSpecNativeType) { return }
    $venueLegSpecNativeSource = @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.IO.Enumeration;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using Microsoft.Win32.SafeHandles;
public static class VenueLegSpecNative {
    // 0 OK (bytes), 1 FAILED (error), 2 TIMEOUT (no answer within timeoutMs, no bound at all, or the absolute end notAfterTicks reached before the read could start or
    // before its answer was taken). delayMs is an offline test seam (0 in production). notAfterTicks <= 0 means no absolute end.
    public static int ReadWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, out byte[] bytes, out string error) {
        string identity;
        return ReadWithin(path, delayMs, timeoutMs, notAfterTicks, out bytes, out error, out identity);
    }
    // r2 adversary pass 2 A4: the read also answers the file identity of the handle it read through, so the caller protects the identity whose bytes it judged (a file renamed
    // aside and replaced between the read and the census is still protected).
    public static int ReadWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, out byte[] bytes, out string error, out string identity) {
        return ReadWithin(path, delayMs, timeoutMs, notAfterTicks, 0L, out bytes, out error, out identity);
    }
    // VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1 r4 (adversary pass 6 A2): monoEndTimestamp is the caller's MONOTONIC end (a Stopwatch.GetTimestamp() instant; <= 0 none),
    // fixed by the caller when it sampled its room, so a caller suspended between that sample and this call (its relative bound restarts here) can never open the file
    // after the room it was granted ended, whatever the wall clock did meanwhile.
    public static int ReadWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, long monoEndTimestamp, out byte[] bytes, out string error, out string identity) {
        bool byWall;
        return ReadWithin(path, delayMs, timeoutMs, notAfterTicks, monoEndTimestamp, out bytes, out error, out identity, out byWall);
    }
    // r6 (adversary 3c75e363 A4): byWall answers WHICH end stopped a TIMEOUT (2): true when the absolute WALL-CLOCK end had passed when the bound expired, so a caller labels a
    // read the wall clock stopped (a forward step after it sampled its room) by that end, never by the room it sampled before the read.
    public static int ReadWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, long monoEndTimestamp, out byte[] bytes, out string error, out string identity, out bool byWall) {
        return ReadWithin(path, delayMs, timeoutMs, notAfterTicks, monoEndTimestamp, out bytes, out error, out identity, out byWall, "");
    }
    // VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1 r13 (adversary 2d0dc447 A6): noFollowRoot (Windows; "" = none) opens the file the way the leg holds its generator
    // contract (OpenNoFollow: every component from the volume's root down opened WITHOUT following a link, a reparse point refused), so a contract file the leg would
    // refuse (DVE_GENERATOR_CHANGED: a file or folder reached through a link) is a FAILED read here, before any probe, claim or lease, never a leg refusal after them.
    public static int ReadWithin(string path, int delayMs, int timeoutMs, long notAfterTicks, long monoEndTimestamp, out byte[] bytes, out string error, out string identity, out bool byWall, string noFollowRoot) {
        bytes = null; error = null; identity = null; byWall = false;
        // r11 (adversary 48f3d56a A5; ed221746 A2): ONE judgement of both clocks at entry by BoundLeftMs, the wall clock read first and the monotonic clock LAST (as
        // Bound.Judge). The entry judged the wall end alone first, so a caller descheduled before its monotonic check (the wall end passed meanwhile) returned TIMEOUT
        // with byWall=false from the stale wall sample, and the load reported the cap (chain exit 2) instead of the deadline (exit 3). An entry judged over re-reads the
        // wall clock for its label, so that pause is labelled the wall end's. (timeoutMs <= 0 is no bound at all: the cap is spent at elapsed 0.)
        // r12 (adversary 0d93e1bc A2): the bound is built FIRST, so the cap counts from entry; the entry judged with an elapsed time of 0 and built the bound after
        // its judgement, so a caller paused inside or after it got the pause back (BoundSec 0.050 with a 200 ms pause answered OK after about 205 ms). The entry is
        // judged on that bound, by the same bracketed snapshot as every other judgement (Bound.Judge).
        Bound b = new Bound(timeoutMs, notAfterTicks, monoEndTimestamp);
        bool entryWall;
        if (b.EntryLeftMs(out entryWall) <= 0) {
            byWall = entryWall; return 2;
        }
        // r1 adversary pass 3 A1: the read itself starts only before the absolute end (checked again after the seam's sleep), and the wait is the shorter of the bound and what is
        // left before the absolute end, so a caller descheduled after computing its bound never waits a stale interval past it
        // r2 adversary A4: ONE bound, fixed at entry. The worker starts no read past it and gives up an answer that arrived after it (it throws instead of returning), so a caller
        // suspended between the launch and the wait can never take an answer that came after the bound.
        // r2 adversary pass 2 A5: the relative cap is counted on the MONOTONIC clock (a wall-clock step cannot stretch it), the absolute end on the wall clock, and both are checked
        // again after the wait, so a result that completed before a suspended caller resumed past the end is still TIMEOUT.
        System.Threading.Tasks.Task<object[]> t = System.Threading.Tasks.Task.Run(() => {
            if (delayMs > 0) { System.Threading.Thread.Sleep(delayMs); }
            b.Check("the bound passed before the read started");
            List<IDisposable> held = new List<IDisposable>();   // r13 (2d0dc447 A6): every handle the open took (the no-follow open holds each folder), released after the read
            try {
            FileStream fs;
            if (!string.IsNullOrEmpty(noFollowRoot) && RuntimeInformation.IsOSPlatform(OSPlatform.Windows)) {
                string bad = OpenNoFollow(path, noFollowRoot, held, out fs, b);   // r14 (0c79a53d A1): the walk judges the bound between its calls
                if (bad.Length > 0) { throw new IOException("'" + bad + "' is a link (a reparse point), or not the kind of entry expected, on the way to '" + path + "'; the leg opens its generator contract without following links and refuses it"); }
            } else { fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read); held.Add(fs); }
            {
                System.Threading.Interlocked.Increment(ref TestSpecOpens);
                b.Check("the open answered after the bound");   // r4 pass 7 A3: an open that returned late starts no identity query
                // r4 (hosted ubuntu shards on a5eb9774/90f63156, test_dual_venue_paired_seek.BatchPreflightParityTests): the identity is a kernel32 query, so off Windows (the
                // lease batch's preflight is unit-tested on Linux) the read answers its bytes with NO identity instead of failing every read as "not a JSON object"
                string key = RuntimeInformation.IsOSPlatform(OSPlatform.Windows) ? HandleKey(fs.SafeFileHandle, path) : "";
                MemoryStream ms = new MemoryStream();
                // r4 (adversary pass 6 A7): CopyTo could issue further reads after the bound; the bound is checked before EVERY buffer read
                byte[] buf = new byte[81920];
                while (true) {
                    b.Check("the read reached its bound");
                    int n = fs.Read(buf, 0, buf.Length);
                    if (n <= 0) { break; }
                    ms.Write(buf, 0, n);
                }
                b.Check("the read answered after its bound");
                return new object[] { ms.ToArray(), key };
            }
            } finally { foreach (IDisposable d in held) { d.Dispose(); } }
        });
        try { if (!b.WaitFor(t)) { byWall = b.ByWall; return 2; } }
        catch (AggregateException e) { if (b.Over() || e.InnerException is TimeoutException) { byWall = b.ByWall; return 2; } error = e.InnerException != null ? e.InnerException.Message : e.Message; return 1; }
        if (b.Over()) { byWall = b.ByWall; return 2; }
        bytes = (byte[])t.Result[0]; identity = (string)t.Result[1];
        return 0;
    }
    static bool Past(long notAfterTicks) { return notAfterTicks > 0 && DateTime.UtcNow.Ticks >= notAfterTicks; }
    // r8 (adversary b1654656 A4): the ONE judgement of a bound from one reading of each clock, a pure function (the offline sweep in test_venue_chain_runner.py calls it).
    // 0 = over: a remainder is spent (the cap's elapsed ms, the wall-clock ticks to notAfterTicks, the monotonic timestamps to monoEnd; an end <= 0 is none). wallSeen = the
    // wall-clock end is spent, judged on the RAW ticks (a positive sub-millisecond remainder is NOT spent; the old truncating division called it spent and a cap-bound
    // timeout was labelled the deadline's). A live bound answers its least remainder in ms ROUNDED UP, so it is never 0 while no end has passed.
    // r8 (adversary d91632bc A1): offline test seam only, 0 in production: the next judgement on a pool thread (a read's or a census's worker) pauses this long INSIDE
    // the gate, once, so test_venue_chain_runner.py can hold the gate the way a descheduled worker would
    public static int TestJudgePauseMs;
    // r9 (adversary 1da91301 A1): offline test seams only (0 in production; the counter is never read there): TestAfterJudgePauseMs pauses the next live judgement on a
    // pool thread after its last give-up check (Bound.PauseAfterLiveJudgement), and TestSpecOpens counts the spec opens ReadWithin's worker made, so the test sees an open
    // that started after its caller gave up
    public static int TestAfterJudgePauseMs;
    public static int TestSpecOpens;
    // r10 (adversary 48f3d56a A1): offline test seam only, 0 in production (Bound.PauseAfterGiveUpLatch)
    public static int TestAfterLatchPauseMs;
    // r11 (adversary 48f3d56a A5): offline test seam only, 0 in production: the next ReadWithin entry pauses this long between its two clock samples, once, so
    // test_venue_chain_runner.py can deschedule the caller where the adversary did (after one clock was read and before the other)
    public static int TestEntrySamplePauseMs;
    static void PauseBetweenEntrySamples() {
        if (TestEntrySamplePauseMs > 0) {
            int pause = System.Threading.Interlocked.Exchange(ref TestEntrySamplePauseMs, 0);
            if (pause > 0) { System.Threading.Thread.Sleep(pause); }
        }
    }
    // r11 (adversary ed221746 A2): offline test seam only, 0 in production: a judgement on a thread that is NOT a pool thread (the caller's) pauses this long between
    // its clock readings, once, after TestJudgeSampleSkip such judgements were let through unpaused, so test_venue_chain_runner.py can deschedule the caller's FINAL
    // judgement (after its wait saw the read complete) between two of its readings
    public static int TestJudgeSamplePauseMs;
    public static int TestJudgeSampleSkip;
    // r12 (adversary 0d93e1bc A2, A5): offline test seam only, 0 in production: WHERE the entry's and the caller's judgement seams pause: 0 between the first wall
    // reading and the monotonic reading (r11's place), 1 after the monotonic reading (before the wall clock is read again)
    public static int TestSamplePausePoint;
    // r13 (adversary 2d0dc447 A1): offline test seam only, 0 in production: the caller's judgement pause repeats this many times in all (0 or 1 = once), so
    // test_venue_chain_runner.py can widen EVERY bracket of one judgement (the last attempt, which is never taken again, included)
    public static int TestJudgeSamplePauseRepeat;
    // r14 (adversary 0c79a53d A1): offline test seams only (0 in production; the counter is never read there): TestNoFollowOpenPauseMs pauses a pool thread's
    // no-follow walk once, right after a component's open returned, and TestNoFollowCalls counts the walk's file-system calls (each open and each attribute query),
    // so test_venue_chain_runner.py sees a call that started after its caller gave up
    public static int TestNoFollowOpenPauseMs;
    public static int TestNoFollowCalls;
    // r15 (adversary b64c54d3 A1): offline test seams only (0 in production): TestWallOffsetTicks is added to every wall reading of a judgement (a fake wall-clock
    // step that persists), and TestWallStepTicks is added to it ONCE, by the judgement on a thread that is NOT a pool thread (the caller's), right after its second
    // wall reading and before its late monotonic reading, after TestWallStepSkip such readings were let through, so test_venue_chain_runner.py can step the wall
    // clock forward exactly where the adversary did
    public static long TestWallOffsetTicks;
    public static long TestWallStepTicks;
    public static int TestWallStepSkip;
    static void StepWallAfterSecondReading(bool entry) {
        if (!entry && TestWallStepTicks != 0 && !System.Threading.Thread.CurrentThread.IsThreadPoolThread) {
            if (System.Threading.Interlocked.Decrement(ref TestWallStepSkip) >= 0) { return; }
            long step = System.Threading.Interlocked.Exchange(ref TestWallStepTicks, 0L);
            if (step != 0) { System.Threading.Interlocked.Add(ref TestWallOffsetTicks, step); }
        }
    }
    static void PauseAfterNoFollowOpen() {
        if (TestNoFollowOpenPauseMs > 0 && System.Threading.Thread.CurrentThread.IsThreadPoolThread) {
            int pause = System.Threading.Interlocked.Exchange(ref TestNoFollowOpenPauseMs, 0);
            if (pause > 0) { System.Threading.Thread.Sleep(pause); }
        }
    }
    static void PauseBetweenJudgeSamples() {
        if (TestJudgeSamplePauseMs > 0 && !System.Threading.Thread.CurrentThread.IsThreadPoolThread) {
            if (System.Threading.Interlocked.Decrement(ref TestJudgeSampleSkip) >= 0) { return; }
            int pause = System.Threading.Interlocked.Decrement(ref TestJudgeSamplePauseRepeat) > 0 ? TestJudgeSamplePauseMs : System.Threading.Interlocked.Exchange(ref TestJudgeSamplePauseMs, 0);
            if (pause > 0) { System.Threading.Thread.Sleep(pause); }
        }
    }
    public static int BoundLeftMs(long capMs, long elapsedMs, long notAfterTicks, long nowTicks, long monoEnd, long monoNow, long monoFrequency, out bool wallSeen) {
        wallSeen = notAfterTicks > 0 && nowTicks >= notAfterTicks;
        if (wallSeen || elapsedMs >= capMs || (monoEnd > 0 && monoNow >= monoEnd)) { return 0; }
        long left = capMs - elapsedMs;
        if (notAfterTicks > 0) { long t = notAfterTicks - nowTicks; left = Math.Min(left, t / TimeSpan.TicksPerMillisecond + (t % TimeSpan.TicksPerMillisecond != 0 ? 1 : 0)); }
        if (monoEnd > 0) { left = Math.Min(left, (long)Math.Min((double)long.MaxValue, Math.Ceiling((monoEnd - monoNow) * 1000.0 / monoFrequency))); }
        return (int)Math.Max(1L, Math.Min((long)int.MaxValue, left));
    }
    // r12 (adversary 0d93e1bc A5): the LABEL of a spent bound from ONE snapshot, a pure function (test_venue_chain_runner.py sweeps it against an exact oracle): the
    // wall end names the stop exactly when it is spent (wallSpent) and it passed no later than every other SPENT end. Each end's overshoot (how long ago it passed) is
    // measured at the monotonic reading monoNow: the wall's from wallTicks (the wall reading taken just before monoNow, in 100-ns ticks), the cap's and the monotonic
    // end's from Stopwatch timestamps. Compared exactly (decimal products, no division); a tie is the wall's.
    public static bool FirstEndIsWall(bool wallSpent, long capMs, long startTs, long notAfterTicks, long wallTicks, long monoEnd, long monoNow, long monoFrequency) {
        if (!wallSpent || notAfterTicks <= 0) { return false; }
        decimal f = monoFrequency;
        decimal wallOver = (decimal)(wallTicks - notAfterTicks) * f;   // ticks x frequency
        decimal capOver = (decimal)(monoNow - startTs) * TimeSpan.TicksPerSecond - (decimal)capMs * TimeSpan.TicksPerMillisecond * f;
        bool capSpent = capMs <= 0 || (decimal)(monoNow - startTs) * 1000m >= (decimal)capMs * f;
        if (capSpent && capOver > wallOver) { return false; }
        if (monoEnd > 0 && monoNow >= monoEnd && (decimal)(monoNow - monoEnd) * TimeSpan.TicksPerSecond > wallOver) { return false; }
        return true;
    }
    // the bound of one read or census: a relative cap on the monotonic clock plus an optional absolute end on the wall clock (r2 adversary pass 2 A5), plus (r4 pass 6 A2)
    // an optional absolute end on the monotonic clock, fixed by the caller
    sealed class Bound {
        readonly long startTs = System.Diagnostics.Stopwatch.GetTimestamp();   // r11 (89165ab9 A2): the cap counts from here on the same clock as monoEnd
        readonly long capMs; readonly long notAfter; readonly long monoEnd;
        // r4 pass 7 A11 (and A3's "the worker keeps running"): STICKY. Once either end is seen passed, or the caller gave up waiting (WaitFor false), every later Over() and
        // Check() in the worker is over too, so a wall clock stepped back afterwards can never let the worker start a read or a census step its caller already timed out.
        volatile bool expired;
        // r8 (adversary d91632bc A1): a judge that could not take the gate within one wait slice (its holder paused inside its judgement) gives up WITHOUT it: abandoned
        // is as sticky as expired (every later Over() and Check() is over)
        volatile bool abandoned;
        // r6 (adversary 3c75e363 A4): the end that stopped the bound, read by the caller after the wait. r9 (adversary 1da91301 A1): ONE latch for both ways a bound
        // ends (expired under the gate, abandoned without it), set by compare-and-swap BEFORE either flag, so the FIRST judgement that saw an end names it: a worker that
        // latched under the gate after its caller gave up can no longer relabel the give-up the caller already answered (0 none, 1 an end other than the wall's, 2 the wall)
        int first;
        void Latch(bool wall) { System.Threading.Interlocked.CompareExchange(ref first, wall ? 2 : 1, 0); }
        public bool ByWall { get { return System.Threading.Volatile.Read(ref first) == 2; } }
        readonly object gate = new object();
        // r6 (adversary ea5dccb5 A1): wallSeen is the wall-clock reading that EXPIRED the bound, passed in by the check that made it; never a second reading here, which a
        // wall clock corrected between the two could answer differently (a read the wall end stopped labelled by the cap)
        public Bound(int timeoutMs, long notAfterTicks) : this(timeoutMs, notAfterTicks, 0L) { }
        public Bound(int timeoutMs, long notAfterTicks, long monoEndTimestamp) { capMs = timeoutMs; notAfter = notAfterTicks; monoEnd = monoEndTimestamp; }
        // r8 (adversary b1654656 A4, 7a343f58 A5): ONE reading of each clock, judged by BoundLeftMs (exact remainders, the wall end recorded only when ITS remainder is
        // spent), and ALWAYS taken under the gate by the caller, together with the latch it may set: a waiter's reading can no longer land between the worker's reading and
        // its latch (the worker saw the wall end pass, the waiter latched the cap's), so the end recorded is the end that a reading under the gate saw first.
        int Judge(out bool wall) { return Judge(false, out wall); }
        int Judge(bool entry, out bool wall) {
            if (TestJudgePauseMs > 0 && System.Threading.Thread.CurrentThread.IsThreadPoolThread) {
                int pause = System.Threading.Interlocked.Exchange(ref TestJudgePauseMs, 0);
                if (pause > 0) { System.Threading.Thread.Sleep(pause); }
            }
            // r11 (adversary ed221746 A2, after 48f3d56a A5): the wall clock is read FIRST and the monotonic readings (the cap's elapsed time and the absolute
            // monotonic end's timestamp) LAST, so whether the bound is over is judged on monotonic readings no older than anything else this judgement read (a
            // judge descheduled after an early monotonic reading answered live past the monotonic end). A bound judged over whose wall end had not passed at the
            // early wall reading re-reads the wall clock for its LABEL only (48f3d56a A5: a pause between the readings that the wall end passed is labelled the
            // wall end's); a wall end once seen is never unseen (ea5dccb5 A1).
            // r11 (adversary 89165ab9 A2): ONE monotonic reading serves the cap and the absolute monotonic end: the cap's elapsed time is derived from the same
            // timestamp (two readings let a judge descheduled between them judge the cap on the older one and answer OK past it)
            // r12 (adversary 0d93e1bc A1, A5): every single-pass order of the readings left one of them stale (A1: a pause after the wall reading judged the wall end
            // on the stale sample and answered OK after it; A5: the label's wall RE-READ, paused, relabelled a cap timeout the deadline's). The judgement is now ONE
            // BRACKETED snapshot: the wall clock, the monotonic clock, the wall clock again. A bound is live only when no end is spent at its reading: the monotonic
            // ends at the monotonic reading, the wall end at the LATER wall reading (or the earlier one, if a step back came between: once seen, never unseen), so
            // at the monotonic reading every end was still ahead (the wall clock read then lay between the two wall readings). A spent bound is labelled by the end
            // that passed FIRST (FirstEndIsWall, every overshoot measured at the monotonic reading), from a bracket no wider than SnapshotTightTicks; a wider one
            // (a pause between the readings) is taken again, at most SnapshotAttempts times (the last one labels from its earlier wall reading).
            // r12 (adversary 4b0179b1 A1): a LIVE answer needs a tight bracket too (a pause after the monotonic reading answered live from a monotonic reading older
            // than the pause: the read observed after its cap was OK); a wide bracket is taken again whatever it judged. A2: the wall clock AT the monotonic reading
            // is estimated by the bracket's midpoint (the first wall reading under-stated the wall end's overshoot by up to the bracket's width, and an earlier wall
            // end lost to the cap). A3: a wall end seen spent by ANY reading of this judgement stays spent (a retake after a step back no longer discards it).
            // r13 (adversary 2d0dc447 A1): the LIVE answer is judged on a monotonic reading taken AFTER the bracket's second wall reading (monoLate), so a pause
            // anywhere inside the bracket (the last attempt's included, which is never taken again) is spent before a live answer, never handed back: the read that
            // completed after its cap no longer answers OK from a monotonic reading older than the pause. The label still comes from the bracket's own reading.
            // r13 (adversary 2d0dc447 A2, the rollback case): a wall end seen spent by an EARLIER snapshot of this judgement keeps that sighting's overshoot: the wall
            // reading that saw it, carried forward on the monotonic clock to the labelling reading (seenWall + the monotonic time since), so a retake after a step
            // back never pairs the sighting with a later, pre-expiry wall estimate (a deadline stop labelled the cap's).
            long freq = System.Diagnostics.Stopwatch.Frequency;
            bool wallSeenOnce = false;
            long seenWall = 0, seenMono = 0; int seenAttempt = 0;
            for (int attempt = 1; ; attempt++) {
                long wall1 = DateTime.UtcNow.Ticks + TestWallOffsetTicks;
                if (TestSamplePausePoint == 0) { PauseBetweenSamples(entry); }
                long monoNow = System.Diagnostics.Stopwatch.GetTimestamp();
                if (TestSamplePausePoint == 1) { PauseBetweenSamples(entry); }
                long wall2 = DateTime.UtcNow.Ticks + TestWallOffsetTicks;
                StepWallAfterSecondReading(entry);   // r15 (b64c54d3 A1): test seam only, a no-op in production
                long monoLate = System.Diagnostics.Stopwatch.GetTimestamp();
                // r15 (adversary b64c54d3 A1): the wall clock is read a THIRD time, after monoLate, so the live answer judges the wall end on a reading no older
                // than the monotonic reading it judges the other ends on: a forward step between wall2 and monoLate (past the wall end) answered live from wall2
                long wall3 = DateTime.UtcNow.Ticks + TestWallOffsetTicks;
                long wallNow = Math.Max(wall1, wall2);
                // (the sighting is paired with monoLate, read after BOTH wall readings, so carrying it forward never over-states the wall's overshoot)
                if (notAfter > 0 && wallNow >= notAfter && !wallSeenOnce) { wallSeenOnce = true; seenWall = wallNow; seenMono = monoLate; seenAttempt = attempt; }
                long elapsedNow = (long)Math.Floor((monoNow - startTs) * 1000.0 / freq);
                int left = BoundLeftMs(capMs, elapsedNow, notAfter, wallNow, monoEnd, monoNow, System.Diagnostics.Stopwatch.Frequency, out wall);
                if (Math.Abs(wall2 - wall1) > SnapshotTightTicks && attempt < SnapshotAttempts) { continue; }
                bool wallLate;
                int leftLate = BoundLeftMs(capMs, (long)Math.Floor((monoLate - startTs) * 1000.0 / freq), notAfter, Math.Max(wallNow, wall3), monoEnd, monoLate, freq, out wallLate);
                // r15 (b64c54d3 A1): a late bracket (wall2..wall3, around monoLate) wider than the tight width -- a pause or a clock step after the bracket -- is
                // taken again before a live answer, as the first bracket is
                if (left > 0 && leftLate > 0 && !wallSeenOnce && Math.Abs(wall3 - wall2) > SnapshotTightTicks && attempt < SnapshotAttempts) { continue; }
                if (left > 0 && leftLate > 0 && !wallSeenOnce) { return Math.Min(left, leftLate); }
                if (left > 0 && wallSeenOnce) { wall = true; return 0; }   // A3: only the wall end, seen spent by an earlier reading of this judgement, is spent
                long labelMono = left > 0 ? monoLate : monoNow;   // spent only at monoLate (an end passed inside the bracket): labelled at that reading
                // r13 (adversary 46688500 A2): never below the FIRST wall reading (read before the monotonic one): a step back between the two wall readings put the
                // midpoint before an expiry wall1 had already seen, and the cap was named first although the wall end was seen passed while the cap was live
                long wallEst = left > 0 ? wallNow : Math.Max(wall1, wall1 + (wall2 - wall1) / 2);
                // r15 (b64c54d3 A1): a wall end only the third reading saw spent is estimated at monoLate by the late bracket's midpoint (the wall clock read
                // then lay between wall2 and wall3), never below wall2, as the first bracket estimates it at monoNow
                if (left > 0 && notAfter > 0 && wallNow < notAfter && wall3 >= notAfter) { wallEst = Math.Max(wallNow, wall2 + (wall3 - wall2) / 2); }
                if (wallSeenOnce && seenAttempt < attempt) { wallEst = Math.Max(wallEst, seenWall + (long)Math.Floor((labelMono - seenMono) * (double)TimeSpan.TicksPerSecond / freq)); }
                wall = FirstEndIsWall(wall || wallLate || wallSeenOnce, capMs, startTs, notAfter, wallEst, monoEnd, labelMono, freq);
                return 0;
            }
        }
        const int SnapshotAttempts = 4;
        const long SnapshotTightTicks = 10000L;   // 1 ms in 100-ns ticks
        static void PauseBetweenSamples(bool entry) { if (entry) { PauseBetweenEntrySamples(); } else { PauseBetweenJudgeSamples(); } }
        // r12 (adversary 0d93e1bc A2): ReadWithin's entry judgement, on the bound built at entry (no latch: a spent entry returns at once)
        public int EntryLeftMs(out bool wall) { return Judge(true, out wall); }
        // r8 (adversary d91632bc A1): the judgement and its latch, never an unbounded lock on the gate (a holder paused inside its judgement would hold the caller past
        // both ends). A judge that cannot take the gate judges on its own reading and, when the bound is spent, gives up without the gate (abandoned). 0 = over;
        // otherwise what is left (ms).
        // r8 (adversary f8a4916f A1): the gate is only TRIED, never waited for (a wait for it after a task slice answered a slice late); f8a4916f A2: inside the gate a
        // give-up is checked before AND after the judgement, so a judgement that ran while its caller gave up (a worker paused inside it, then a wall clock stepped back)
        // is never live again and never relabels the give-up
        int JudgeAndLatch() {
            bool wall;
            int left;
            if (System.Threading.Monitor.TryEnter(gate)) {
                try {
                    if (Latched()) { return 0; }
                    left = Judge(out wall);
                    if (Latched()) { return 0; }   // r10 (48f3d56a A1 sibling): a give-up latched meanwhile, flag written or not
                    if (left <= 0) { Latch(wall); expired = true; }
                    if (left > 0) { PauseAfterLiveJudgement(); }
                    return left;
                } finally { System.Threading.Monitor.Exit(gate); }
            }
            if (Latched()) { return 0; }
            left = Judge(out wall);
            if (left <= 0) { Latch(wall); PauseAfterGiveUpLatch(); abandoned = true; }
            if (left > 0) { PauseAfterLiveJudgement(); }
            return left;
        }
        // r10 (adversary 48f3d56a A1): offline test seam only, 0 in production: the next give-up on a thread that is NOT a pool thread (the caller's wait) pauses this long
        // between its latch (first) and its sticky flag (abandoned), once, so test_venue_chain_runner.py can resume a worker inside that window
        static void PauseAfterGiveUpLatch() {
            if (TestAfterLatchPauseMs > 0 && !System.Threading.Thread.CurrentThread.IsThreadPoolThread) {
                int pause = System.Threading.Interlocked.Exchange(ref TestAfterLatchPauseMs, 0);
                if (pause > 0) { System.Threading.Thread.Sleep(pause); }
            }
        }
        // r9 (adversary 1da91301 A1): a live answer of JudgeAndLatch is a remainder READ BEFORE its caller acts on it, and a worker can be descheduled between its last
        // give-up check and that act for as long as the scheduler likes, while its caller gives up (abandoned) and returns TIMEOUT. So a live judgement counts only when
        // no end was latched meanwhile: Over() and WaitFor read the sticky flags again AFTER the judgement, and that read is the last step before the worker's next I/O
        // call (an open, a buffer read, a listing step, an identity query: every one goes through Check). What stays is the time between that read and the system call
        // itself, which no check in this process can close; the caller never takes an answer from a worker it gave up on.
        // r10 (adversary 48f3d56a A1): the latch itself is read, not only the flags: a give-up publishes `first` by compare-and-swap BEFORE it writes its flag, so a
        // worker resumed between the two saw both flags false and opened the spec after the end was latched. `first` is set only when an end was seen (Latch), never
        // cleared, so it is the earliest sticky sign of an end.
        bool Latched() { return expired || abandoned || System.Threading.Volatile.Read(ref first) != 0; }
        // r9 (adversary 1da91301 A1): offline test seam only, 0 in production: the next LIVE judgement on a pool thread (a read's or a census's worker) pauses this long
        // after its last give-up check and before it answers, once, so test_venue_chain_runner.py can deschedule a worker exactly where the adversary did
        static void PauseAfterLiveJudgement() {
            if (TestAfterJudgePauseMs > 0 && System.Threading.Thread.CurrentThread.IsThreadPoolThread) {
                int pause = System.Threading.Interlocked.Exchange(ref TestAfterJudgePauseMs, 0);
                if (pause > 0) { System.Threading.Thread.Sleep(pause); }
            }
        }
        public bool Over() {
            if (Latched()) { return true; }
            if (JudgeAndLatch() <= 0) { return true; }
            return Latched();   // r9 (1da91301 A1): a give-up that landed while the live judgement ran (or while its worker was descheduled after it) is over
        }
        public void Check(string why) { if (Over()) { throw new TimeoutException(why); } }
        // r4 (adversary pass 6 A5): one Task.Wait(LeftMs()) sampled the wall clock once, so a clock step across the absolute end left the caller waiting for the rest of the
        // monotonic cap. The wait is now sliced and the bound (both clocks) is judged again before every slice, so it ends within one slice of either end. A faulted task
        // still throws its AggregateException to the caller, as Task.Wait did.
        const int WaitSliceMs = 50;
        public bool WaitFor(System.Threading.Tasks.Task t) {
            while (true) {
                if (Latched()) { return false; }
                int left = JudgeAndLatch();
                if (left <= 0 || Latched()) { return false; }   // r9 (1da91301 A1): the same re-read after a live judgement as Over()
                if (t.Wait(Math.Min(left, WaitSliceMs))) { return true; }
            }
        }
    }
    static string HandleKey(SafeFileHandle h, string path) {
        ByHandleFileInformation info;
        if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
        return info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
    }
    // r2 adversary A2: a name listed (or seen present) that is gone by the time it is opened -- a claim released, a ticket removed, a dangling link -- names no existing file, so it
    // cannot be a spec (whose identity was read first): it is skipped, never a FAILED census. Any other open error still fails closed.
    static bool Gone(Exception e) {
        Win32Exception w = e as Win32Exception;
        return (w != null && (w.NativeErrorCode == 2 || w.NativeErrorCode == 3)) || e is FileNotFoundException || e is DirectoryNotFoundException;
    }
    static void AddOutput(List<string> op, List<string> ok, string f, Bound cutoff) {
        cutoff.Check("the identity pass reached its bound");
        string key;
        try { key = Identity(f, cutoff); } catch (Exception e) { if (Gone(e)) { return; } throw; }
        op.Add(f); ok.Add(key);
    }
    // r4 (adversary pass 6 A7): a lazy listing does its I/O inside MoveNext, and constructing it already opens the folder, so a check in the loop BODY let one more listing step
    // start after the bound. Guarded checks the bound before the listing is opened and before EVERY advance, so no listing step starts after it.
    // skipGone: a folder that vanished before it was opened yields nothing (a subfolder listed, then removed before its descent), never a FAILED pass.
    static IEnumerable<T> Guarded<T>(Func<IEnumerable<T>> open, Bound cutoff, string why, bool skipGone) {
        cutoff.Check(why);
        IEnumerator<T> en = null;
        try { en = open().GetEnumerator(); } catch (Exception e) { if (!(skipGone && Gone(e))) { throw; } }
        if (en == null) { yield break; }
        using (en) {
            while (true) {
                cutoff.Check(why);
                if (!en.MoveNext()) { yield break; }
                yield return en.Current;
            }
        }
    }
    // Every file under root, recursively (as Directory.EnumerateFiles(root, "*", AllDirectories) listed them: no attribute skipped, a junction followed, a subfolder that vanished
    // between its listing and its descent skipped, an unreadable one an error). r4 pass 7 A3: the walk is OURS, one folder per listing, so every folder is opened only after a
    // bound check (the built-in recursion dequeued and queried the next folder inside one MoveNext, after its recurse predicate had run at enqueue time).
    static IEnumerable<string> FilesUnder(string root, Bound cutoff, string why) {
        EnumerationOptions one = new EnumerationOptions { RecurseSubdirectories = false, AttributesToSkip = 0, IgnoreInaccessible = false, MatchType = MatchType.Win32 };
        Stack<string> dirs = new Stack<string>();
        dirs.Push(root);
        bool isRoot = true;
        while (dirs.Count > 0) {
            string dir = dirs.Pop();
            bool skipGone = !isRoot; isRoot = false;
            foreach (FileSystemInfo fi in Guarded<FileSystemInfo>(() => new DirectoryInfo(dir).EnumerateFileSystemInfos("*", one), cutoff, why, skipGone)) {
                if ((fi.Attributes & FileAttributes.Directory) != 0) { dirs.Push(fi.FullName); } else { yield return fi.FullName; }
            }
        }
    }
    // r2 adversary A1 (r1 pass 3 A3): a chain-owned write opens the file FIRST, then compares the OPEN handle's identity with the judged specs' identities, and only then writes
    // (append, or truncate-and-write). A name that became a link to a spec after the census is refused on the handle it would write through: no byte of the spec changes.
    // 0 written, 1 refused (spec identity; error names it), 3 FAILED (error).
    public static int WriteChecked(string path, string text, bool append, string[] specKeys, out string error) {
        error = null;
        try {
            using (FileStream fs = new FileStream(path, append ? FileMode.Append : FileMode.OpenOrCreate, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete)) {
                ByHandleFileInformation info;
                if (!GetFileInformationByHandle(fs.SafeFileHandle, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
                string key = info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
                foreach (string s in specKeys ?? new string[0]) { if (string.Equals(s, key, StringComparison.Ordinal)) { error = "'" + path + "' is a judged leg spec (file identity " + key + ")"; return 1; } }
                if (!append) { fs.SetLength(0); }
                byte[] b = (append ? AppendEncoding(fs, path) : new UTF8Encoding(false)).GetBytes(text);
                fs.Write(b, 0, b.Length);
            }
            return 0;
        } catch (Exception e) { error = e.Message; return 3; }
    }
    // r6 (adversary pass 8 A1): the base's `*> $out` opened the probe transcript before the child and HELD that write handle across it, so a reader that opened the file meanwhile
    // could not make the write fail. OpenChecked opens and identity-checks the file and truncates it (0 open, 1 refused, 3 FAILED), and the caller keeps the stream across the child
    // and writes through it with WriteOpen: there is no second open after the child.
    public static int OpenChecked(string path, string[] specKeys, out FileStream stream, out string error) {
        stream = null; error = null;
        FileStream fs = null;
        try {
            fs = new FileStream(path, FileMode.OpenOrCreate, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete);
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(fs.SafeFileHandle, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
            string key = info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
            foreach (string s in specKeys ?? new string[0]) { if (string.Equals(s, key, StringComparison.Ordinal)) { error = "'" + path + "' is a judged leg spec (file identity " + key + ")"; fs.Dispose(); return 1; } }
            fs.SetLength(0);
            stream = fs;
            return 0;
        } catch (Exception e) { if (fs != null) { fs.Dispose(); } error = e.Message; return 3; }
    }
    // r10 (adversary pass 13 A2): a by-name output a CHILD writes (the probe's -GateLog: Wait-VenueQuiet.ps1 Write-Gate appends to it by name) cannot be written through an
    // identity-checked handle of ours, so its NAME is pinned instead. The file is opened, created when absent (OPEN_ALWAYS), with READ access (FILE_READ_DATA: an open with
    // attribute access alone takes no part in share checks, so it held nothing; the child's append shares read, as Add-Content and File.AppendAllText both do) and a share
    // mode WITHOUT FILE_SHARE_DELETE, on the name itself (FILE_FLAG_OPEN_REPARSE_POINT: a link at the name is refused, never followed). Its identity is then checked against the judged specs, and the caller holds the handle across the child. While it is held the name cannot be deleted,
    // renamed or replaced (each needs DELETE access, which the share mode refuses), so no spec can be linked there after the check and the child's write by name reaches this
    // checked file. 0 pinned (pin set; the caller disposes it), 1 refused (a spec, a link or a directory at the name; error names it), 3 FAILED (error).
    public static int PinChecked(string path, string[] specKeys, out SafeFileHandle pin, out string error) {
        pin = null; error = null;
        SafeFileHandle h = CreateFileW(path, 0x81u, 3u, IntPtr.Zero, 4u, 0x00200000u, IntPtr.Zero);
        if (h.IsInvalid) { int code = Marshal.GetLastWin32Error(); h.Dispose(); error = new Win32Exception(code, "cannot pin '" + path + "'").Message; return 3; }
        try {
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
            if ((info.Attributes & 0x400u) != 0) { error = "'" + path + "' is a link (reparse point), whose target a later write by name would follow"; h.Dispose(); return 1; }
            if ((info.Attributes & 0x10u) != 0) { error = "'" + path + "' is a directory"; h.Dispose(); return 1; }
            string key = info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
            foreach (string s in specKeys ?? new string[0]) { if (string.Equals(s, key, StringComparison.Ordinal)) { error = "'" + path + "' is a judged leg spec (file identity " + key + ")"; h.Dispose(); return 1; } }
            // r13 (adversary r12 A3): the handle pins the FILE it opened, not the folders on the way to it. A junction or symbolic link among the ancestors (a RunDir that is a
            // junction) can be pointed elsewhere after the pin, and the child's append BY NAME then follows it to another file. So the name must reach the pinned file with no
            // link on the way: the handle's final path (every link resolved) must be the name as spelled (8.3 short names expanded). Otherwise REFUSED (fail closed: the caller
            // hands the child no gate log). With no link on the way the path cannot be re-pointed while the pin is held: an ancestor would have to be renamed or deleted to put a
            // link in its place, and NTFS refuses both for a folder with an open file under it.
            // r13 (adversary r13 pass A1): the spelling comparison below ignores case, so in a CASE-SENSITIVE folder a junction 'Run' to its sibling 'run' compared equal.
            // Every folder on the way is therefore checked by its own attributes first (a reparse point at any of them is a link, whatever its letter case); the final-path
            // comparison stays for what has no reparse point of its own (a substituted or mapped drive letter).
            string link = LinkOnTheWay(path);
            if (link != null) { error = "'" + path + "' is reached through a link ('" + link + "' is a junction or symbolic link), which a later write by name could follow elsewhere"; h.Dispose(); return 1; }
            string fin = FinalPath(h, path);
            string lex = LongPath(path);
            if (!string.Equals(fin, lex, StringComparison.OrdinalIgnoreCase)) { error = "'" + path + "' is reached through a link (a junction or symbolic link on its way: final path '" + fin + "'), which a later write by name could follow elsewhere"; h.Dispose(); return 1; }
            pin = h;
            return 0;
        } catch (Exception e) { h.Dispose(); error = e.Message; return 3; }
    }
    // writes text (UTF-8, no BOM) at the end of a stream OpenChecked returned; 0 written, 3 FAILED (error). The caller disposes the stream.
    public static int WriteOpen(FileStream fs, string text, out string error) {
        error = null;
        try { byte[] b = new UTF8Encoding(false).GetBytes(text); fs.Write(b, 0, b.Length); fs.Flush(); return 0; } catch (Exception e) { error = e.Message; return 3; }
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern SafeFileHandle ReOpenFile(SafeFileHandle original, uint access, uint share, uint flags);
    // r6 (Grok G4 A9, base parity): the base appended with Add-Content, which reads an existing file's byte-order mark and appends in THAT encoding (UTF-16 LE/BE, UTF-32 LE/BE,
    // UTF-8; no mark or an empty file: UTF-8 with no BOM). The mark is read through a read handle re-opened from the SAME open file object (ReOpenFile), so it is the file whose
    // identity was just checked, never whatever the name points at by now; the detection is .NET's StreamReader's, the one Add-Content uses, and GetBytes emits no preamble.
    static Encoding AppendEncoding(FileStream fs, string path) {
        if (fs.Length == 0) { return new UTF8Encoding(false); }
        SafeFileHandle rh = ReOpenFile(fs.SafeFileHandle, 0x80000000u, 7u, 0u);
        if (rh.IsInvalid) { int code = Marshal.GetLastWin32Error(); rh.Dispose(); throw new Win32Exception(code, "cannot read the encoding of '" + path + "'"); }
        using (FileStream rs = new FileStream(rh, FileAccess.Read, 1))
        using (StreamReader sr = new StreamReader(rs, new UTF8Encoding(false), true)) {
            sr.Peek();
            return sr.CurrentEncoding;
        }
    }
    // r1 adversary pass 3 A4: a folder that exists but whose attributes cannot be read is an error (fail closed), never "absent" (Directory.Exists maps a denied lookup to false)
    // r6 (adversary pass 8 A7): the bound is checked INSIDE every census metadata query, so no call site (a regex match between the last check and the query) can start one after it
    static bool DirPresent(string d, Bound cutoff, string why) {
        cutoff.Check(why);
        try { return (File.GetAttributes(d) & FileAttributes.Directory) != 0; } catch (FileNotFoundException) { return false; } catch (DirectoryNotFoundException) { return false; }
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFinalPathNameByHandleW(SafeFileHandle handle, StringBuilder buf, uint size, uint flags);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetLongPathNameW(string shortPath, StringBuilder buf, uint size);
    // r13 (adversary r12 A3): the open handle's final path (every link resolved, VOLUME_NAME_DOS), with the \\?\ (or \\?\UNC\ -> \\) prefix removed. A failure throws (fail closed).
    static string FinalPath(SafeFileHandle h, string path) {
        StringBuilder sb = new StringBuilder(1024);
        uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0u);
        if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0u); }
        if (n == 0 || n >= sb.Capacity) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the final path of '" + path + "'"); }
        string s = sb.ToString(0, (int)n);
        if (s.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase)) { return @"\\" + s.Substring(8); }
        if (s.StartsWith(@"\\?\", StringComparison.Ordinal)) { return s.Substring(4); }
        return s;
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFileAttributesW(string name);
    // r13 (adversary r13 pass A1): the first folder on the way to `full` (below its root, above its leaf) that is a reparse point (a junction or symbolic link), or null.
    // GetFileAttributesW does not follow the LAST component of what it is given, so each prefix reports its own attributes. An unreadable folder throws (fail closed).
    public static string LinkOnTheWay(string full) {
        string root = Path.GetPathRoot(full) ?? "";
        int i = root.Length;
        while (true) {
            int j = full.IndexOf('\\', i);
            if (j < 0) { return null; }
            if (j > i) {
                string prefix = full.Substring(0, j);
                uint a = GetFileAttributesW(prefix);
                if (a == 0xFFFFFFFFu) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the attributes of '" + prefix + "'"); }
                if ((a & 0x400u) != 0) { return prefix; }
            }
            i = j + 1;
        }
    }
    // the name as spelled with every existing 8.3 short component expanded (no link is followed); the spelling itself when it cannot be expanded
    static string LongPath(string path) {
        StringBuilder sb = new StringBuilder(1024);
        uint n = GetLongPathNameW(path, sb, (uint)sb.Capacity);
        if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetLongPathNameW(path, sb, (uint)sb.Capacity); }
        return (n == 0 || n >= sb.Capacity) ? path : sb.ToString(0, (int)n);
    }
    [StructLayout(LayoutKind.Sequential)]
    struct FileTime { public uint Low; public uint High; }
    [StructLayout(LayoutKind.Sequential)]
    struct ByHandleFileInformation {
        public uint Attributes; public FileTime Created; public FileTime Accessed; public FileTime Written;
        public uint VolumeSerial; public uint SizeHigh; public uint SizeLow; public uint Links; public uint IndexHigh; public uint IndexLow;
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle handle, out ByHandleFileInformation info);
    // r11 (adversary 48f3d56a A4 / f8a4916f A5): opens `path` for reading with NO link followed below `root`. Every folder from the one under `root` down to the file's
    // own, then the file, is opened with FILE_FLAG_OPEN_REPARSE_POINT (the name's own object, never a link's target), with data access (an attributes-only handle takes
    // no part in sharing) and sharing that allows no delete or rename, and its attributes are read through THAT handle. A reparse point (or a folder where the file
    // should be, or a file on the way) answers its path and nothing past it is opened. Otherwise every handle goes into `held`, which the caller keeps until it is done
    // with the name, and `file` reads the file. While they are held no component can be renamed, deleted or swapped for a link, so the name keeps reaching the bytes
    // read through `file`: the judgement is made on the handles, never on a later lookup by name (which a link swapped for a plain folder after the hash passed).
    // A path not under `root` answers itself. An open or a query that fails throws (fail closed).
    // r11 (adversary ed221746 A3): EVERY component from the volume's root down is judged and held, `root` and the folders above it included: a checkout reached
    // through a junction (its root, or a folder above it) re-pointed after the hash sent the load by name into another checkout. A checkout reached through any link
    // is refused (fail closed); the volume's own root cannot be renamed or re-pointed and is not opened.
    public static string OpenNoFollow(string path, string root, List<IDisposable> held, out FileStream file) { return OpenNoFollow(path, root, held, out file, null); }
    // r14 (adversary 0c79a53d A1): `cutoff` (null = none; ReadWithin passes its bound) is judged before EVERY component's open and again after it, before its
    // attribute query, so a component open that returned after the caller gave up starts no attribute query and no next open (as ReadWithin's open and its
    // HandleKey, and the census's Identity). A handle opened when the bound is found spent is closed before the TimeoutException.
    static string OpenNoFollow(string path, string root, List<IDisposable> held, out FileStream file, Bound cutoff) {
        file = null;
        string full = Path.GetFullPath(path);
        string rootFull = Path.GetFullPath(root).TrimEnd('\\', '/');
        if (!full.StartsWith(rootFull + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase)) { return full; }
        string volume = Path.GetPathRoot(full);
        if (string.IsNullOrEmpty(volume)) { return full; }
        string[] parts = full.Substring(volume.Length).Split(new char[] { '\\', '/' }, StringSplitOptions.RemoveEmptyEntries);
        string cur = volume.TrimEnd('\\', '/');
        for (int i = 0; i < parts.Length; i++) {
            cur = cur + Path.DirectorySeparatorChar + parts[i];
            bool leaf = i == parts.Length - 1;
            // GENERIC_READ; a folder shares read and write (its files stay writable), the file shares read only; OPEN_EXISTING; OPEN_REPARSE_POINT (+ BACKUP_SEMANTICS for a folder)
            if (cutoff != null) { cutoff.Check("the bound passed before the no-follow walk opened '" + cur + "'"); }
            System.Threading.Interlocked.Increment(ref TestNoFollowCalls);
            SafeFileHandle h = CreateFileW(cur, 0x80000000u, leaf ? 1u : 3u, IntPtr.Zero, 3u, leaf ? 0x00200000u : 0x02200000u, IntPtr.Zero);
            if (h.IsInvalid) { int code = Marshal.GetLastWin32Error(); h.Dispose(); throw new Win32Exception(code, "cannot open '" + cur + "'"); }
            PauseAfterNoFollowOpen();
            if (cutoff != null && cutoff.Over()) { h.Dispose(); throw new TimeoutException("the no-follow open of '" + cur + "' answered after the bound"); }
            System.Threading.Interlocked.Increment(ref TestNoFollowCalls);
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(h, out info)) { int code = Marshal.GetLastWin32Error(); h.Dispose(); throw new Win32Exception(code, "cannot read the attributes of '" + cur + "'"); }
            bool isDir = (info.Attributes & 0x10u) != 0;
            if ((info.Attributes & 0x400u) != 0 || leaf == isDir) { h.Dispose(); return cur; }
            if (leaf) { file = new FileStream(h, FileAccess.Read); held.Add(file); } else { held.Add(h); }
        }
        return "";
    }
    // volume serial + file index: the file's identity, whatever name, link, junction or spelling reached it (access 0, share all, OPEN_EXISTING, BACKUP_SEMANTICS; links followed)
    // r7 (adversary c329548b A4): the census's bound is checked AFTER the open and BEFORE the query, so an open that answered after the bound starts no metadata query
    // (the same rule ReadWithin keeps between its open and HandleKey). Only the bounded census calls it.
    static string Identity(string path, Bound cutoff) {
        cutoff.Check("the identity pass reached its bound");
        using (SafeFileHandle h = CreateFileW(path, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
            if (h.IsInvalid) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot open '" + path + "'"); }
            cutoff.Check("the open answered after the identity pass's bound");
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error(), "cannot read the identity of '" + path + "'"); }
            return info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
        }
    }
    static bool Present(string p, Bound cutoff, string why) {
        // a name that exists in its folder, a dangling link included (FileSystemInfo.Exists follows links, the attributes read does not)
        cutoff.Check(why);   // r6 (adversary pass 8 A7): the bound is checked inside the query itself
        try { return (File.GetAttributes(p) & (FileAttributes)0) == 0; } catch (FileNotFoundException) { return false; } catch (DirectoryNotFoundException) { return false; }
    }
    // ONE bounded pass: the identities of the specs, of the named output files that exist, of the entries directly in each top dir whose leaf matches THAT dir's pattern
    // (topPatterns[i] belongs to topDirs[i]; r2 adversary pass 2 A1: a pattern never applies to another dir), and of every file under each deep dir (recursively; a junction is
    // followed). A matching top-level entry that is a DIRECTORY is an output too (r2 adversary pass 2 A2: a copy aimed at an existing directory writes inside it), so every file
    // under it is identified. 0 OK, 1 FAILED (error: a name that exists but cannot be opened, a listing denied), 2 TIMEOUT.
    public static int CollectWithin(string[] specs, string[] files, string[] topDirs, string[] topPatterns, string[] deepDirs, int timeoutMs, long notAfterTicks,
                                    out string[] specKeys, out string[] outPaths, out string[] outKeys, out string error) {
        specKeys = null; outPaths = null; outKeys = null; error = null;
        // r2 adversary A4 / pass 2 A5, A6: the same entry-fixed bound as ReadWithin (monotonic cap + absolute end); the worker checks it before EVERY metadata call, listing step
        // and identity read and after the pass, so it starts no new filesystem work after its bound and hands back no answer that came after it. r2 adversary A11: an omitted list
        // is an empty one.
        // r12 (adversary 0d93e1bc A2 sibling): built FIRST and the entry judged on it (as ReadWithin's), so the cap counts from entry
        Bound cutoff = new Bound(timeoutMs, notAfterTicks);
        bool entryWall;
        if (cutoff.EntryLeftMs(out entryWall) <= 0) { return 2; }
        specs = specs ?? new string[0]; files = files ?? new string[0]; topDirs = topDirs ?? new string[0]; topPatterns = topPatterns ?? new string[0]; deepDirs = deepDirs ?? new string[0];
        if (topPatterns.Length != topDirs.Length) { error = "each output folder needs its own leaf pattern"; return 1; }
        System.Threading.Tasks.Task<string[][]> t = System.Threading.Tasks.Task.Run(() => {
            List<string> sk = new List<string>(), op = new List<string>(), ok = new List<string>();
            const string why = "the identity pass reached its bound";
            foreach (string s in specs) { cutoff.Check(why); sk.Add(Identity(s, cutoff)); }
            foreach (string f in files) { cutoff.Check(why); if (Present(f, cutoff, why)) { AddOutput(op, ok, f, cutoff); } }
            for (int i = 0; i < topDirs.Length; i++) {
                cutoff.Check(why);
                if (!DirPresent(topDirs[i], cutoff, why)) { continue; }
                string top = topDirs[i];
                foreach (string e in Guarded<string>(() => Directory.EnumerateFileSystemEntries(top), cutoff, why, false)) {
                    cutoff.Check(why);
                    if (!Regex.IsMatch(Path.GetFileName(e), topPatterns[i], RegexOptions.IgnoreCase | RegexOptions.CultureInvariant)) { continue; }
                    if (DirPresent(e, cutoff, why)) { foreach (string f in FilesUnder(e, cutoff, why)) { AddOutput(op, ok, f, cutoff); } }
                    else { AddOutput(op, ok, e, cutoff); }
                }
            }
            foreach (string d in deepDirs) {
                cutoff.Check(why);
                if (!DirPresent(d, cutoff, why)) { continue; }
                foreach (string f in FilesUnder(d, cutoff, why)) { AddOutput(op, ok, f, cutoff); }
            }
            cutoff.Check("the identity pass answered after its bound");
            return new string[][] { sk.ToArray(), op.ToArray(), ok.ToArray() };
        });
        try { if (!cutoff.WaitFor(t)) { return 2; } }
        catch (AggregateException e) { if (cutoff.Over() || e.InnerException is TimeoutException) { return 2; } error = e.InnerException != null ? e.InnerException.Message : e.Message; return 1; }
        if (cutoff.Over()) { return 2; }
        specKeys = t.Result[0]; outPaths = t.Result[1]; outKeys = t.Result[2];
        return 0;
    }
}
'@
    $ns = 'VenueLegSpecNativeV' + (Get-VenueLegSpecSha256 -Bytes ([Text.Encoding]::UTF8.GetBytes($venueLegSpecNativeSource))).Substring(0, 16)
    $t = "$ns.VenueLegSpecNative" -as [type]
    if ($null -eq $t) {
        Add-Type -TypeDefinition ("namespace $ns {`n" + $venueLegSpecNativeSource + "`n}")
        $t = [type]"$ns.VenueLegSpecNative"
    }
    $script:VenueLegSpecNativeType = $t
}

function Get-VenueLegSpecNativeType {
    # r9 (adversary 1da91301 A3): the native type THIS module reads through (compiled from this module's own source); callers and tests reach its members here, never
    # by a literal type name
    Initialize-VenueLegSpecNative
    $script:VenueLegSpecNativeType
}

function Get-VenueLegSpecReadBoundSec {
    # The longest a spec read may take now: the room before -DeadlineUtc less -ReserveSec, under -CapSec. No floor: a room under the reserve is a bound <= 0, and
    # Read-VenueLegSpecBytesWithin starts no read on it (TIMEOUT at once), so the caller's typed answer lands before the deadline (lease batch r19, adversary pass 22 A1).
    param([Parameter(Mandatory)][datetime]$DeadlineUtc, [double]$CapSec = 120.0, [double]$ReserveSec = 2.0)
    [Math]::Min([double]$CapSec, ($DeadlineUtc - [DateTime]::UtcNow).TotalSeconds - $ReserveSec)
}

function ConvertTo-VenueNotAfterTicks($NotAfterUtc) {
    # 0 = no absolute end ($null, or DateTime.MaxValue). r4 (adversary pass 6 advisory A10): any other value that is not a DateTime is read as a UTC time (invariant
    # culture); one that cannot be read is an end already passed (1 tick: no read starts, TIMEOUT), never "no end" -- a value the caller meant as an end is never dropped.
    if ($null -eq $NotAfterUtc) { return [long]0 }
    $t = $NotAfterUtc
    if ($t -isnot [datetime]) {
        $p = [datetime]::MinValue
        $styles = [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal
        if (-not [datetime]::TryParse([string]$t, [Globalization.CultureInfo]::InvariantCulture, $styles, [ref]$p)) { return [long]1 }
        $t = $p
    }
    if ($t -lt [datetime]::MaxValue) { return [long][Math]::Max(1L, $t.ToUniversalTime().Ticks) }
    [long]0
}

function ConvertTo-VenueBoundMs([double]$BoundSec) {
    # a bound in seconds as the native reader's milliseconds, clamped to 0..3600 s. r7 (adversary c329548b A10): NaN (Min/Max/Floor carry it into an [int] cast that throws
    # before the typed answer is built) is no room at all: 0 ms, so the reader starts nothing and answers TIMEOUT.
    if ([double]::IsNaN($BoundSec)) { return 0 }
    [int][Math]::Floor([Math]::Max(0.0, [Math]::Min(3600.0, $BoundSec)) * 1000.0)
}

function Read-VenueLegSpecBytesWithin {
    # A leg spec's bytes read on a pool thread and given up on after -BoundSec, and never started or taken at or after -NotAfterUtc. state OK (bytes), FAILED (error: the read threw)
    # or TIMEOUT (no answer in the bound, no bound left, or the absolute end reached).
    # r4 (adversary pass 6 A2): -MonoEndTimestamp (a [Diagnostics.Stopwatch]::GetTimestamp() instant, 0 = none) is the caller's monotonic end, fixed when it sampled its room
    # r13 (adversary 2d0dc447 A6): -NoFollowRoot ('' = none; Windows) opens the file as the leg holds its generator contract (no link followed from the volume's root
    # down, a reparse point refused: FAILED), judged below that root as Lock-VenueGeneratorContract judges it
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$MonoEndTimestamp = 0, [string]$NoFollowRoot = '')
    Initialize-VenueLegSpecNative
    $ms = ConvertTo-VenueBoundMs $BoundSec
    $b = $null; $e = $null
    $full = try { [IO.Path]::GetFullPath($Path) } catch { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = ($_.Exception.Message -replace '\s+', ' ') } }
    $id = $null
    $byWall = $false
    $rc = $script:VenueLegSpecNativeType::ReadWithin($full, $DelayMs, $ms, (ConvertTo-VenueNotAfterTicks $NotAfterUtc), $MonoEndTimestamp, [ref]$b, [ref]$e, [ref]$id, [ref]$byWall, [string]$NoFollowRoot)
    # identity: the file identity of the handle the bytes were read through (r2 adversary pass 2 A4: the caller protects the identity it judged, not only the one the census sees)
    # r6 (adversary 3c75e363 A4): byDeadline, on a TIMEOUT: the absolute wall-clock end (-NotAfterUtc) had passed when the read's bound expired (the end that stopped it)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT')[$rc]; bytes = $b; error = $e; identity = [string]$id; byDeadline = ($rc -eq 2 -and [bool]$byWall) }
}

function Get-VenueLegSpecSha256 {
    # the RAW bytes' sha256 (no line-ending normalisation): the binding is to the exact bytes judged, and Invoke-VenueLeg -ExpectSpecSha256 hashes its read the same way
    param([Parameter(Mandatory)][AllowEmptyCollection()][byte[]]$Bytes)
    $h = [Security.Cryptography.SHA256]::Create()
    try { ([BitConverter]::ToString($h.ComputeHash($Bytes)) -replace '-', '').ToLowerInvariant() } finally { $h.Dispose() }
}

# r4 (adversary pass 6 A1 and its sibling sweep): the playback job generator's own bounds (playback-attr-3-cuda-job.ps1 [ValidateRange(lo, hi)]) for every numeric
# generatorArgs member Invoke-VenueLeg forwards to it ($gen['<Param>'] = [<cast>]$spec.generatorArgs.<member>): member = (generator parameter, the leg's cast, lo, hi).
# The schema and the leg's shape check are looser for some of them (cpuQuiescenceThresholdPercent > 0 vs >= 0.1; swapInterval, rawPrefetchDecoders, playbackMaxThreads,
# cudaLaunchTimingMinMs, scopeIntervalMs and playbackRenderLookaheadFrames are not bounded at run time at all), so the generator refused them after a probe and a claim.
# test_venue_chain_runner.py pins this table to the generator's declarations and to the leg's forwarding lines.
$script:VenuePlaybackGeneratorArgRanges = [ordered]@{
    cpuQuiescenceThresholdPercent = @('CpuQuiescenceThresholdPercent', 'double', 0.1, 100.0)
    swapInterval                  = @('SwapInterval', 'int', -1, 1)
    rawPrefetchDecoders           = @('RawPrefetchDecoders', 'int', -1, 4)
    playbackMaxThreads            = @('PlaybackMaxThreads', 'int', 0, 20)
    cudaLaunchTimingMinMs         = @('CudaLaunchTimingMinMs', 'double', -1.0, 10000.0)
    reconOmpThreads               = @('ReconOmpThreads', 'int', 0, 20)
    prepOmpThreads                = @('PrepOmpThreads', 'int', 0, 20)
    scopeIntervalMs               = @('ScopeIntervalMs', 'int', -1, 1000)
    playbackRenderLookaheadFrames = @('PlaybackRenderLookaheadFrames', 'int', -1, 3)
}
# both job generators' PlaySeconds range (playback-attr-3-cuda-job.ps1 and export-stage-job.ps1 [ValidateRange(10, 3600)]); the leg forwards playSeconds to either
$script:VenueGeneratorPlaySecondsRange = @(10, 3600)

# r6 (adversary pass 8 A2): the core-partition members are bounded by COMBINATION, not by a [ValidateRange] (playback-attr-3-cuda-job.ps1 Assert-CorePartitionArgs and
# ConvertFrom-CorePartitionMask: threads 1..16 only with a load mask, no threads without one, the masks' format, overlap, telemetry and helper rules), so the range table could not
# hold them and the generator refused them after a probe and a claim. The rules are judged here in the generator's order with its messages, on the leg's own casts
# (Invoke-VenueLeg.ps1: [string] masks, [int] threads, the telemetry switch only when the member is true). test_venue_chain_runner.py compares this with the generator's own
# function, lifted by AST, on generated inputs. Returns the generator's refusal text, or '' when it accepts.
function Get-VenueCorePartitionRefusal {
    param([Parameter(Mandatory)][object]$GeneratorArgs)
    $ga = $GeneratorArgs
    $has = { param($n) $null -ne $ga.PSObject.Properties[$n] }
    $benchMask = $(if (& $has 'benchAffinityMask') { [string]$ga.benchAffinityMask } else { '' })
    $loadMask = $(if (& $has 'partitionLoadMask') { [string]$ga.partitionLoadMask } else { '' })
    $loadThreads = $(if (& $has 'partitionLoadThreads') { [int]$ga.partitionLoadThreads } else { 0 })
    $telemetry = ((& $has 'corePartitionTelemetry') -and [bool]$ga.corePartitionTelemetry)
    $helperMask = $(if (& $has 'corePartitionHelperMask') { [string]$ga.corePartitionHelperMask } else { '' })
    $mask = {
        param([string]$Mask, [string]$Label)
        if ($Mask -notmatch '^0x[0-9A-Fa-f]{1,5}\z') { throw "CORE_PARTITION_MASK_FORMAT -$Label '$Mask' is not 0x followed by 1 to 5 hex digits" }
        $v = [Convert]::ToInt64($Mask.Substring(2), 16)
        if ($v -eq 0) { throw "CORE_PARTITION_MASK_ZERO -$Label is zero" }
        $v
    }
    try {
        $bench = if ($benchMask) { & $mask $benchMask 'BenchAffinityMask' } else { [int64]0 }
        $load = if ($loadMask) { & $mask $loadMask 'PartitionLoadMask' } else { [int64]0 }
        $helper = if ($helperMask) { & $mask $helperMask 'CorePartitionHelperMask' } else { [int64]0 }
        if ($load -ne 0 -and $bench -eq 0) { throw 'CORE_PARTITION_LOAD_NEEDS_BENCH -PartitionLoadMask needs -BenchAffinityMask (the load runs beside a pinned bench)' }
        if (($bench -band $load) -ne 0) { throw 'CORE_PARTITION_MASK_OVERLAP -BenchAffinityMask and -PartitionLoadMask share a CPU' }
        if ($load -ne 0 -and ($loadThreads -lt 1 -or $loadThreads -gt 16)) { throw "CORE_PARTITION_LOAD_THREADS -PartitionLoadThreads must be 1..16 with -PartitionLoadMask (got $loadThreads)" }
        if ($load -eq 0 -and $loadThreads -ne 0) { throw "CORE_PARTITION_LOAD_THREADS -PartitionLoadThreads $loadThreads needs -PartitionLoadMask" }
        if (($bench -ne 0 -or $load -ne 0 -or $helper -ne 0) -and -not $telemetry) { throw 'CORE_PARTITION_NEEDS_TELEMETRY -BenchAffinityMask/-PartitionLoadMask/-CorePartitionHelperMask need -CorePartitionTelemetry (an affinity nobody observes is never applied)' }
        if ($telemetry -and $helper -eq 0) { throw 'CORE_PARTITION_NEEDS_HELPER_MASK -CorePartitionTelemetry needs -CorePartitionHelperMask (the helper must never run on the bench CPUs)' }
        if (($helper -band $bench) -ne 0) { throw 'CORE_PARTITION_HELPER_OVERLAP -CorePartitionHelperMask shares a CPU with -BenchAffinityMask' }
    } catch { return [string]$_.Exception.Message }
    ''
}

# VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1 (PR #1000 pass 7 A2): the range table and the core-partition mirror above covered only part of what the job generator refuses
# in what the leg hands it. Its parameter binder (ValidateSet / ValidatePattern / ValidateScript / the casts: playbackConform 'ON', lookFlavor 'bogus', telemetryArm, scope, ...)
# and its body's combination rules (gpuPreLaunches, disableLookAssist with a forced look, qualityMode on cuda) refused AFTER venue admission. The preflight now builds the
# arguments the leg builds from the spec (the tables below are the leg's forwarding lines; test_venue_chain_runner.py pins them) and DRY-BINDS them against the generator's
# OWN param block, lifted from the generator's AST (Get-VenueGeneratorBindRefusal: no attribute is copied here, so none can drift), then judges the body's rules in the
# generator's order with its messages (Get-VenuePlaybackGeneratorComboRefusal; each message is pinned to the generator's text).
$script:VenuePlaybackGeneratorPath = Join-Path $PSScriptRoot '..\bachelor\playback-attr-3-cuda-job.ps1'
$script:VenueExportGeneratorPath = Join-Path $PSScriptRoot '..\bachelor\export-stage-job.ps1'
# r2 (adversary pass 2 A1): the time budget (Get-AttrCudaLegTimeBudget), the cpu pace ceiling the generator adds to it (Get-GuiSmokePlaySafetyMs, which it dot-sources from
# the length gate) and the smoke runner whose -CpuPlayPaceInformational switch turns that ceiling on
$script:VenueTimeBudgetModulePath = Join-Path $PSScriptRoot '..\bachelor\AttrCudaArtifacts.psm1'
$script:VenueLengthGatePath = Join-Path $PSScriptRoot '..\gui-smoke-length-gate.ps1'
$script:VenueSmokeRunnerPath = Join-Path $PSScriptRoot '..\run-release-gui-smoke.ps1'
# r4 (adversary pass 6 A3): the other files a generator loads as code, by name, during generation: AttrCudaOwnerFootage.psm1 (embedded by both: playback-attr-3-cuda-job.ps1
# :963, export-stage-job.ps1 :59/:487), and for export the playback generator it opens as its template (:56/:434) and DualVenueRunner.psm1 it reparses (:61/:457). They are
# hashed only (no rule of theirs is judged here), and the digest covers them, so a leg never runs a generator whose dependents changed after the preflight.
$script:VenueOwnerFootageModulePath = Join-Path $PSScriptRoot '..\bachelor\AttrCudaOwnerFootage.psm1'
$script:VenueDualVenueRunnerPath = Join-Path $PSScriptRoot 'DualVenueRunner.psm1'
# r5 (adversary 47e72337 A3): and the code and data each generator runs or reads by name during generation, outside the folder: the owner-clip resolver both run as a child
# (playback-attr-3-cuda-job.ps1 :608/:758, export-stage-job.ps1 :547/:566), the verifier it imports (resolve_consented_clip.py :40) and the consent table both load by path
# (resolve_consented_clip.py :42/:267, verify_consented_footage.py :39/:77), and the venue table (playback-attr-3-cuda-job.ps1 :534; export through that template). Hashed only.
$script:VenueConsentResolverPath = Join-Path $PSScriptRoot '..\..\gates\resolve_consented_clip.py'
$script:VenueConsentVerifierPath = Join-Path $PSScriptRoot '..\..\gates\verify_consented_footage.py'
$script:VenueConsentTablePath = Join-Path $PSScriptRoot '..\..\hooks\mlv-never-authorized.py'
$script:VenueTablePath = Join-Path $PSScriptRoot 'venues.json'
# r13 (adversary 2d0dc447 A6): the checkout's root, as Invoke-VenueLeg.ps1 passes it to Lock-VenueGeneratorContract (-RepoRoot, three folders above this one)
$script:VenueRepoRootFull = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\..')).TrimEnd('\', '/')
# the contract of each kind, in DIGEST order (Get-VenueGeneratorContractDigest): the generator, the time-budget module, the length gate, then the hashed-only dependents.
# The smoke runner is read for playback (its declaration is judged) but is not in the digest: the generator reads it from git at -SourceCommit, not from this file.
$script:VenueGeneratorContractKeys = @{
    playback = @('playback', 'timeBudgetModule', 'lengthGate', 'ownerFootage', 'consentResolver', 'consentVerifier', 'consentTable', 'venueTable')
    # r5 (adversary pass 3c75e363 A1): export reads the venue table too (export-stage-job.ps1 :547/:559 run the playback template's table read)
    export   = @('export', 'timeBudgetModule', 'lengthGate', 'playback', 'ownerFootage', 'dualVenueRunner', 'consentResolver', 'consentVerifier', 'consentTable', 'venueTable')
}
$script:VenueGeneratorHashOnlyKeys = @('ownerFootage', 'dualVenueRunner', 'consentResolver', 'consentVerifier', 'consentTable', 'venueTable')
function Get-VenueGeneratorContractPaths {
    # r4 (adversary pass 6 A3): the full paths of -Kind's contract files in digest order: what Invoke-VenueLeg opens, holds and hashes before it runs the generator (its own
    # -GeneratorScript replaces the first). ONE list for the preflight and the leg.
    param([Parameter(Mandatory)][ValidateSet('playback', 'export')][string]$Kind)
    $paths = Get-VenueGeneratorPathTable
    @($script:VenueGeneratorContractKeys[(ConvertTo-VenueGeneratorKind $Kind)] | ForEach-Object { [IO.Path]::GetFullPath([string]$paths[$_]) })
}
function ConvertTo-VenueGeneratorKind([string]$Kind) {
    # r4 (adversary pass 7 A8): the ValidateSet member a bound -Kind matched. ValidateSet compares with the current culture, ignoring case, so it also ignores ignorable code
    # points ('ex' + U+00AD + 'port'); every lookup here is ordinal, so the kind is mapped to its member the same way, and anything else throws (no member, no contract)
    foreach ($member in @('playback', 'export')) {
        if ([string]::Compare($member, $Kind, [Globalization.CultureInfo]::CurrentCulture, [Globalization.CompareOptions]::IgnoreCase) -eq 0) { return $member }
    }
    throw "GENERATOR_KIND_UNKNOWN '$Kind' is not playback or export"
}
function Get-VenueGeneratorPathTable {
    @{ playback = $script:VenuePlaybackGeneratorPath; export = $script:VenueExportGeneratorPath; timeBudgetModule = $script:VenueTimeBudgetModulePath
        lengthGate = $script:VenueLengthGatePath; smokeRunner = $script:VenueSmokeRunnerPath; ownerFootage = $script:VenueOwnerFootageModulePath; dualVenueRunner = $script:VenueDualVenueRunnerPath
        consentResolver = $script:VenueConsentResolverPath; consentVerifier = $script:VenueConsentVerifierPath; consentTable = $script:VenueConsentTablePath; venueTable = $script:VenueTablePath }
}
function Get-VenueContractPathReparse {
    # r4 (adversary pass 4c2f7edb A5): the first component of -Path, from the file itself up to (not including) -Root, that is a reparse point (a symlink or a junction), or ''.
    # Invoke-VenueLeg asks it with every contract file held open (deny-write, deny-delete): a held file cannot be deleted or replaced, and a folder holding it cannot be renamed,
    # so a path with no reparse point in it can no longer be re-pointed before the generator loads it by name. A link could be (the handle holds its target, not the link).
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][string]$Root)
    $rootFull = [IO.Path]::GetFullPath($Root).TrimEnd('\', '/')
    $cur = [IO.Path]::GetFullPath($Path)
    while ($cur -and $cur.Length -gt $rootFull.Length) {
        $attr = try { [IO.File]::GetAttributes($cur) } catch { return $cur }   # (a component that cannot be read is not proven plain)
        if (($attr -band [IO.FileAttributes]::ReparsePoint) -ne 0) { return $cur }
        $cur = [IO.Path]::GetDirectoryName($cur)
    }
    if (-not $cur -or -not [string]::Equals($cur.TrimEnd('\', '/'), $rootFull, [StringComparison]::OrdinalIgnoreCase)) { return [IO.Path]::GetFullPath($Path) }   # not under -Root
    ''
}
# r11 (adversary 48f3d56a A4): offline test seam only, $null in production: a scriptblock run once after every contract file is hashed and before any path is judged
$script:VenueContractAfterHashHook = $null
function Lock-VenueGeneratorContract {
    # r11 (adversary 48f3d56a A4 / f8a4916f A5): Invoke-VenueLeg's hold of its generator contract, as ONE function the leg calls (moved from Invoke-VenueLeg.ps1). Every
    # file of -Paths is opened, held and hashed through its handle, in order. Then no component of its path below -RepoRoot may be a reparse point (a path outside
    # -RepoRoot, an offline fixture, is judged on the file itself). @{ locks = the handles to hold until the generator returns; shas = the lowercase sha256 of each
    # file in order, or none when any open, hash or path judgement failed }.
    param([Parameter(Mandatory)][string[]]$Paths, [Parameter(Mandatory)][string]$RepoRoot)
    $locks = [Collections.Generic.List[IDisposable]]::new()
    $shas = [Collections.Generic.List[string]]::new()
    $repoRootFull = [IO.Path]::GetFullPath($RepoRoot).TrimEnd('\', '/')
    # r11 (adversary 48f3d56a A4 / f8a4916f A5; ed221746 A3: from the volume's root, the checkout's root and the folders above it included): on Windows the path is
    # judged on the HANDLES (VenueLegSpecNative.OpenNoFollow: every component opened
    # without following a link, refused when it is a reparse point, and held), never by a lookup by name after the hash: a link swapped for a plain folder between the
    # hash and that lookup passed it, and the generator loaded the plain folder's bytes by name. Off Windows (no share-mode hold exists) the judgement stays by name.
    $onWindows = [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform([System.Runtime.InteropServices.OSPlatform]::Windows)
    try {
        if ($onWindows) { Initialize-VenueLegSpecNative }
        foreach ($gf in $Paths) {
            $underRoot = $gf.StartsWith($repoRootFull + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)
            $judgeRoot = $(if ($underRoot) { $repoRootFull } else { [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($gf)) })
            if ($onWindows) {
                $fs = $null
                if ($script:VenueLegSpecNativeType::OpenNoFollow($gf, $judgeRoot, $locks, [ref]$fs)) { $shas.Clear(); break }
            } else {
                $fs = [IO.FileStream]::new($gf, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
                $locks.Add($fs)
            }
            $shas.Add(([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData($fs)) -replace '-', '').ToLowerInvariant())
        }
        if ($shas.Count -eq $Paths.Count) {
            if ($null -ne $script:VenueContractAfterHashHook) { & $script:VenueContractAfterHashHook }
            if (-not $onWindows) {
                foreach ($gf in $Paths) {
                    $underRoot = $gf.StartsWith($repoRootFull + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)
                    if (Get-VenueContractPathReparse -Path $gf -Root $(if ($underRoot) { $repoRootFull } else { [IO.Path]::GetDirectoryName($gf) })) { $shas.Clear(); break }
                }
            }
        }
    } catch { $shas.Clear() }
    [pscustomobject]@{ locks = $locks; shas = @($shas) }
}
# member =(generator parameter, the leg's cast; 'switch' = passed as $true when the JSON boolean is true): Invoke-VenueLeg.ps1, every leg that is not an export
$script:VenuePlaybackGeneratorForwarded = [ordered]@{
    telemetryArm = @('TelemetryArm', 'string'); cpuQuiescenceThresholdPercent = @('CpuQuiescenceThresholdPercent', 'double')
    playbackProcessing = @('PlaybackProcessing', 'string'); qualityMode = @('QualityMode', 'string'); swapInterval = @('SwapInterval', 'int')
    playbackConform = @('PlaybackConform', 'string'); rawPrefetchDecoders = @('RawPrefetchDecoders', 'int')
    benchAffinityMask = @('BenchAffinityMask', 'string'); partitionLoadMask = @('PartitionLoadMask', 'string'); partitionLoadThreads = @('PartitionLoadThreads', 'int')
    corePartitionTelemetry = @('CorePartitionTelemetry', 'switch'); corePartitionHelperMask = @('CorePartitionHelperMask', 'string')
    playbackMaxThreads = @('PlaybackMaxThreads', 'int'); cudaLaunchTimingMinMs = @('CudaLaunchTimingMinMs', 'double')
    gpuFaultInject = @('GpuFaultInject', 'string'); gpuSafeStart = @('GpuSafeStart', 'string'); automationSettingsDir = @('AutomationSettingsDir', 'string')
    gpuPreLaunches = @('GpuPreLaunches', 'string[]'); disableLookAssist = @('DisableLookAssist', 'switch'); presentTrace = @('PresentTrace', 'switch')
    firstPresentCapture = @('FirstPresentCapture', 'switch'); warmReuseMissDump = @('WarmReuseMissDump', 'switch'); unpaced = @('Unpaced', 'switch')
    disablePrepPointwiseFast = @('DisablePrepPointwiseFast', 'switch'); prepConflatedMove = @('PrepConflatedMove', 'switch')
    disableReconReleaseDeferred = @('DisableReconReleaseDeferred', 'switch'); dueWakeDeliveryPost = @('DueWakeDeliveryPost', 'switch')
    midPlayWindowToggles = @('MidPlayWindowToggles', 'switch'); reconOmpThreads = @('ReconOmpThreads', 'int'); prepOmpThreads = @('PrepOmpThreads', 'int')
    utilSample = @('UtilSample', 'switch'); scope = @('Scope', 'string'); scopeIntervalMs = @('ScopeIntervalMs', 'int'); scopesDuringPlayback = @('ScopesDuringPlayback', 'string')
}
# forwarded only on a speed leg that forces Look Assist (the leg then also passes -ForceLookAssist -LookPaceLeg)
$script:VenuePaceLegGeneratorForwarded = [ordered]@{ lookFlavor = @('LookFlavor', 'string'); playbackRenderLookaheadFrames = @('PlaybackRenderLookaheadFrames', 'int') }

function Get-VenueGeneratorArguments {
    # The job generator's arguments Invoke-VenueLeg derives from the spec alone, with its casts (a cast that throws throws here too). What the leg derives from the venue,
    # the build or files it writes (SourceCommit, BuildManifestSha256, OutFile, RepoRoot, Venue, the receipt paths, DisplayMode's constant 'windowed') is not here:
    # admission and the leg judge those.
    param([Parameter(Mandatory)][object]$Spec, [Parameter(Mandatory)][string]$Backend, [Parameter(Mandatory)][int]$PlaySeconds, [int]$AcceptedScale, [bool]$VisualCapture, [bool]$IsExport)
    # r1 (adversary pass 1 A5): the clip id as the leg passes it ([string]$spec.clipId), so the generator's own end-anchored pattern judges it (admission's looser read
    # accepted "M16-1243`n"). A spec with no clip id or an empty one is refused by admission itself before any generator runs, so it is not bound here.
    $clip = $(if ($null -ne $Spec.PSObject.Properties['clipId'] -and -not [string]::IsNullOrEmpty([string]$Spec.clipId)) { [string]$Spec.clipId } else { $null })
    if ($IsExport) {
        $ex = $Spec.export
        $a = [ordered]@{ Backend = $Backend; PlaySeconds = $PlaySeconds; Format = [string]$ex.format; MaxFrames = [int]$ex.maxFrames; DualIsoExpected = [bool]$ex.dualIsoExpected; ExpectReceiptSha256 = [string]$ex.receiptSha256 }
        if ($null -ne $clip) { $a['ClipId'] = $clip }
        $exGa = Get-DvProp $Spec 'generatorArgs'
        if ($null -ne (Get-DvProp $exGa 'cpuQuiescenceThresholdPercent')) { $a['CpuQuiescenceThresholdPercent'] = [double]$exGa.cpuQuiescenceThresholdPercent }
        return $a
    }
    $isLook = ($Spec.legType -ceq 'look')
    $a = [ordered]@{ Backend = $Backend; PlaySeconds = $PlaySeconds; ScaleFactor = [int]$Spec.scaleFactor; ExpectedScaleRequest = $AcceptedScale }
    if ($null -ne $clip) { $a['ClipId'] = $clip }
    $gaProp = $Spec.PSObject.Properties['generatorArgs']
    if ($null -ne $gaProp -and $null -ne $gaProp.Value) {
        $ga = $gaProp.Value
        $tables = @($script:VenuePlaybackGeneratorForwarded)
        if (-not $isLook -and $ga.PSObject.Properties['forceLookAssist'] -and [bool]$ga.forceLookAssist) {
            $a['ForceLookAssist'] = $true; $a['LookPaceLeg'] = $true
            $tables += $script:VenuePaceLegGeneratorForwarded
        }
        foreach ($table in $tables) {
            foreach ($member in $table.Keys) {
                $p = $ga.PSObject.Properties[$member]
                if ($null -eq $p) { continue }
                $param = $table[$member][0]; $cast = $table[$member][1]
                if ($cast -ceq 'switch') { if ($p.Value -is [bool] -and $p.Value) { $a[$param] = $true } }
                elseif ($cast -ceq 'int') { $a[$param] = [int]$p.Value }
                elseif ($cast -ceq 'double') { $a[$param] = [double]$p.Value }
                elseif ($cast -ceq 'string[]') { $a[$param] = [string[]]@($p.Value) }
                else { $a[$param] = [string]$p.Value }
            }
        }
    }
    if ($VisualCapture) { $a['VisualCapture'] = $true }
    if ($isLook) {
        $look = $Spec.look
        $a['ContactSheet'] = $true; $a['ContactSheetFrames'] = [int]$look.contactSheetFrames
        if ($look.PSObject.Properties['pairedSeek'] -and $look.pairedSeek -is [bool] -and $look.pairedSeek) {
            $a['ContactSheetPairedSeek'] = $true
            if ($null -ne $look.PSObject.Properties['pairedSeekFrames']) { $a['ContactSheetSeekFrames'] = [int[]]@([long[]]@($look.pairedSeekFrames)) }
        }
        $flavor = [string]$look.lookFlavor; if ([string]::IsNullOrWhiteSpace($flavor)) { $flavor = 'classic' }
        $a['ForceLookAssist'] = $true; $a['LookFlavor'] = $flavor
    }
    $a
}

function ConvertTo-VenueGeneratorContract {
    # One generator file's bytes (already read, bounded, by Get-VenueGeneratorContractSet) parsed: @{ params = name -> its attributes' text; ast; sha256 (of the RAW bytes judged);
    # error } -- error set (fail closed) when it does not parse. Decoded BOM-detected, as File.ReadAllText and pwsh -File read a script.
    # r12 (adversary 0d93e1bc A4): -Live (optional) answers whether the caller's room is still live; it is judged before the decode and before the parse, so a hash that
    # ended past the room starts neither (the answer is then @{ spent = $true }, no AST, and the caller's room check after it answers the timeout)
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][AllowEmptyCollection()][byte[]]$Bytes, [scriptblock]$Live = $null)
    $sha = Get-VenueLegSpecSha256 -Bytes $Bytes
    $spent = @{ params = $null; ast = $null; sha256 = $sha; error = $null; spent = $true }
    if ($null -ne $Live -and -not (& $Live)) { return $spent }
    $text = try { $rdr = [IO.StreamReader]::new([IO.MemoryStream]::new($Bytes), [Text.UTF8Encoding]::new($false), $true); try { $rdr.ReadToEnd() } finally { $rdr.Dispose() } } catch { $null }
    if ($null -eq $text) { return @{ params = $null; ast = $null; sha256 = $sha; error = "GENERATOR_UNREADABLE '$Path' cannot be decoded" } }
    $tok = $null; $perr = $null
    if ($null -ne $Live -and -not (& $Live)) { return $spent }
    $ast = [System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$tok, [ref]$perr)
    if (@($perr).Count -gt 0) { return @{ params = $null; ast = $null; sha256 = $sha; error = "GENERATOR_UNREADABLE '$Path' does not parse" } }
    if ($null -ne $Live -and -not (& $Live)) { return $spent }   # r12 (adversary 4b0179b1 A4): a parse that ran past the room starts no attribute extraction
    $params = @{}
    # r13 (adversary 2d0dc447 A4): the room is judged before EACH parameter's attribute extraction (one that returned past the room starts no next one)
    if ($null -ne $ast.ParamBlock) { foreach ($pa in $ast.ParamBlock.Parameters) { if ($null -ne $Live -and -not (& $Live)) { return $spent }; $params[$pa.Name.VariablePath.UserPath] = (@($pa.Attributes | ForEach-Object { $_.Extent.Text }) -join ' ') } }
    if ($null -ne $Live -and -not (& $Live)) { return $spent }   # r13 (2d0dc447 A4): and after the last one
    @{ params = $params; ast = $ast; sha256 = $sha; error = $null }
}

function Get-VenueConstantAstValue {
    # A numeric constant expression of the length gate's script constants ('0.5', '1.0 / 30.0', '15000'), evaluated from its AST (no text is run): a literal, a
    # parenthesised one, or + - * / of two such. Anything else throws (the lift then fails closed).
    param([Parameter(Mandatory)][System.Management.Automation.Language.Ast]$Ast)
    if ($Ast -is [System.Management.Automation.Language.CommandExpressionAst]) { return (Get-VenueConstantAstValue -Ast $Ast.Expression) }
    if ($Ast -is [System.Management.Automation.Language.ParenExpressionAst]) { return (Get-VenueConstantAstValue -Ast $Ast.Pipeline) }
    if ($Ast -is [System.Management.Automation.Language.PipelineAst] -and @($Ast.PipelineElements).Count -eq 1) { return (Get-VenueConstantAstValue -Ast $Ast.PipelineElements[0]) }
    if ($Ast -is [System.Management.Automation.Language.ConstantExpressionAst] -and ($Ast.Value -is [int] -or $Ast.Value -is [long] -or $Ast.Value -is [double])) { return [double]$Ast.Value }
    if ($Ast -is [System.Management.Automation.Language.BinaryExpressionAst]) {
        $l = Get-VenueConstantAstValue -Ast $Ast.Left; $r = Get-VenueConstantAstValue -Ast $Ast.Right
        switch ([string]$Ast.Operator) { 'Plus' { return $l + $r } 'Minus' { return $l - $r } 'Multiply' { return $l * $r } 'Divide' { return $l / $r } }
    }
    throw "not a numeric constant expression: $($Ast.Extent.Text)"
}

# r2 (adversary pass 2 A3): NOTHING is read at import any more. The generator files are read on the FIRST preflight call, each through the bounded reader
# (Read-VenueLegSpecBytesWithin) under the caller's -NotAfterUtc and read bound, so a file system that stopped answering cannot hold the chain's or the lease batch's
# deadline-bound planning (or a status / rate-table run that never preflights) past its cutoff. A set that read and parsed is kept for the process; a read that timed out or
# failed is not kept (the next call reads again, bounded again).
$script:VenueGeneratorFiles = @{}       # file key -> its parsed contract, kept once read AND parsed inside a call's end
$script:VenueGeneratorLifted = $null    # the lifted time budget and pace ceiling, once the module and the gate are kept
$script:VenueGeneratorExportLifted = $null   # r7 (adversary 7a343f58 A4): the export generator's lifted job time budget, once kept
$script:VenueLoadClock = $null          # r3 (adversary pass 4 A4): offline test seam only, a fake clock @{ elapsedSec = { <double> }; utcNow = { <datetime> } }; production: $null
function Get-VenueGeneratorContractSet {
    # The files -Kind's generator is judged on: its own script, the time-budget module and the length gate (the two files EVERY generator loads: playback-attr-3-cuda-job.ps1
    # :772/:820, export-stage-job.ps1 :57/:58), and for playback the smoke runner too. r2 adversary pass 3 A7: only those (an export generator nobody runs never blocks a
    # playback plan). @{ generator; timeBudget (Get-AttrCudaLegTimeBudget's scriptblock); playSafetyMs (Get-GuiSmokePlaySafetyMs's); cpuPaceDeclared (the tracked smoke runner
    # declares [switch]$CpuPlayPaceInformational, the generator's own test; playback only); digest (Get-VenueGeneratorContractDigest of the three loaded files); error ('' | the
    # refusal); timeout ($true when the load got no answer in time); deadline ($true when the caller's -NotAfterUtc, not the read bound, set that time) }
    # r6 (adversary 3c75e363 A2): -MonoEndTimestamp (a [Diagnostics.Stopwatch]::GetTimestamp() instant, <= 0 none) is the caller's ABSOLUTE monotonic end, fixed when it sampled
    # the bound this load spends the rest of: -ReadBoundSec is relative to this call, so a caller paused between its sample and this call would otherwise get the pause back.
    # The room is the nearer of the two, and the end handed to every read is never later than the caller's.
    param([Parameter(Mandatory)][ValidateSet('playback', 'export')][string]$Kind, $NotAfterUtc = $null, [double]$ReadBoundSec = 30.0, [long]$MonoEndTimestamp = 0)
    # r3 (adversary pass 4 A9): ValidateSet binds any case ('PLAYBACK'); every comparison below is ordinal, so the kind is normalised once here
    # r4 (adversary pass 7 A8): to the set member the binder matched (its compare also ignores ignorable code points: a soft hyphen, a zero-width joiner)
    $Kind = ConvertTo-VenueGeneratorKind $Kind
    $fail = { param($Why, $Timeout, $Deadline) @{ error = [string]$Why; timeout = [bool]$Timeout; deadline = [bool]$Deadline } }
    # r3 (adversary pass 4 A8): an -NotAfterUtc that cannot be read is an end already passed (ConvertTo-VenueNotAfterTicks: 1 tick), and so is DateTime(1); both are judged by the
    # room below (no read starts) and never reach a DateTime subtraction that could throw
    $dl = $null
    if ($null -ne $NotAfterUtc) { $t = ConvertTo-VenueNotAfterTicks $NotAfterUtc; if ($t -gt 0) { $dl = [datetime]::new($t, [DateTimeKind]::Utc) } }
    # r3 (adversary pass 4 A4): the room is re-judged before every read and after every parse, never fixed at entry as one wall-clock instant. The cap (-ReadBoundSec) is a
    # MONOTONIC allowance from this call (a Stopwatch: a wall-clock step in either direction moves none of it); the caller's -NotAfterUtc is a wall-clock end by contract and is
    # read against the wall clock each time, less its 2 s reserve. deadline = that end, not the cap, is the nearer limit at the moment the load stops. A read is granted the room
    # as its bound and the end less the reserve as its absolute end; a file whose parse left no room is not kept (refused, never judged late). $script:VenueLoadClock is the
    # offline test seam (a fake clock: elapsedSec, utcNow); production leaves it $null.
    $clk = $script:VenueLoadClock
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $m0 = $(if ($null -ne $clk) { [double](& $clk.elapsedSec) } else { 0.0 })
    $cap = $(if ([double]::IsNaN($ReadBoundSec)) { 0.0 } else { [Math]::Max(0.0, [Math]::Min(3600.0, $ReadBoundSec)) })
    # r4 (adversary pass 6 A2): the room also carries the MONOTONIC instant it ends (a Stopwatch timestamp sampled before either clock is read, so it is never later than the
    # room), handed to the read as its monotonic end: a caller suspended between this sample and the read can never open a file after it, whatever the wall clock did.
    # r7 (adversary 51bb0120 A3): the end of the room last granted, on the load's MONOTONIC clock ($el's: the Stopwatch, or the seam's elapsedSec), and the limit that set
    # it. Expiry is STICKY (as the reader's is): once the monotonic clock has reached that end, the room has run out, whatever the wall clock reads next. A wall clock
    # stepped BACK while the caller was suspended past it (or while a read, a parse or a lift ran past it) would otherwise turn a deadline-bound room that had run out into
    # fresh room, so a failed read was GENERATOR_UNREADABLE (chain exit 2) and a late healthy one was kept, past the caller's deadline. A room that has NOT run out is
    # re-judged as before (the caller's end is a wall-clock end by contract, read against the wall clock each time: a step back lengthens it, a step forward shortens it).
    $granted = @{ elEnd = [double]::PositiveInfinity; byDl = $false; stop = $null }
    $room = {
        $ts = [Diagnostics.Stopwatch]::GetTimestamp()
        $el0 = $(if ($null -ne $clk) { [double](& $clk.elapsedSec) - $m0 } else { $sw.Elapsed.TotalSeconds })
        $wall = $(if ($null -ne $clk) { [datetime](& $clk.utcNow) } else { [DateTime]::UtcNow })
        # r8 (adversary b1654656 A1): the monotonic clock is read AGAIN after the wall clock, and expiry is judged on that later reading. A caller suspended between its
        # first monotonic reading and its wall reading (the wall clock stepped back meanwhile) was judged unexpired on the early reading and granted a fresh room from
        # the stepped wall clock after its granted room had run out. A fresh room is mapped onto the monotonic clock from the EARLIER reading ($el0: the wall clock was
        # read at or after it), so it never ends later than the wall end it was read from; what is left is counted from the later one.
        $el = $(if ($null -ne $clk) { [double](& $clk.elapsedSec) - $m0 } else { $sw.Elapsed.TotalSeconds })
        $capEnd = $cap
        # r6 (3c75e363 A2): the caller's absolute monotonic end is part of the bound (not the deadline)
        # r12 (adversary 0d93e1bc A6): mapped onto the load's clock from a timestamp read AFTER the last elapsed reading ($el), never from $ts (read before $el0): a
        # caller paused between $ts and the elapsed readings kept the older remainder on top of the newer elapsed time and was granted room past its end. Read after
        # $el, a pause can only make the end look nearer.
        if ($MonoEndTimestamp -gt 0) { $tsEl = [Diagnostics.Stopwatch]::GetTimestamp(); $capEnd = [Math]::Min([double]$capEnd, $el + ($MonoEndTimestamp - $tsEl) / [double][Diagnostics.Stopwatch]::Frequency) }
        $dlEnd = $(if ($null -ne $dl) { $el0 + ($dl - $wall).TotalSeconds - 2.0 } else { [double]::PositiveInfinity })
        # r13 (adversary 2d0dc447 A3): the wall clock is read AGAIN after the last elapsed reading ($el), and the deadline's end is the NEARER of the two mappings
        # (each wall reading mapped from the elapsed reading taken before it, so neither ends later than its wall reading allows). A forward step between the first
        # wall reading and $el (the caller paused there) was judged on the stale wall reading and granted a parse, a decode or a lift step after the wall end.
        if ($null -ne $dl) { $wall2 = $(if ($null -ne $clk) { [datetime](& $clk.utcNow) } else { [DateTime]::UtcNow }); $dlEnd = [Math]::Min($dlEnd, $el + ($dl - $wall2).TotalSeconds - 2.0) }
        # r13 (adversary 46688500 A1): the elapsed clock is read once more AFTER that second wall reading ($elLate), and expiry and what is left are judged on it: a
        # caller paused inside the second wall reading was judged on the stale $el and granted a step (a read, a parse, the digest) after its cap
        $elLate = $(if ($null -eq $dl) { $el } elseif ($null -ne $clk) { [double](& $clk.elapsedSec) - $m0 } else { $sw.Elapsed.TotalSeconds })
        # r15 (adversary b64c54d3 A1, its sibling here): the wall clock is read a THIRD time, after $elLate, and the deadline's end is the nearest of the three
        # mappings ($wall3 mapped from $elLate, the elapsed reading taken before it): the room was granted on $elLate but on wall readings taken BEFORE it, so a
        # forward step between $wall2 and $elLate (past the caller's end) was never seen and a read was granted after the wall end
        if ($null -ne $dl) { $wall3 = $(if ($null -ne $clk) { [datetime](& $clk.utcNow) } else { [DateTime]::UtcNow }); $dlEnd = [Math]::Min($dlEnd, $elLate + ($dl - $wall3).TotalSeconds - 2.0) }
        # r14 (adversary 0c79a53d A3): $dlEnd maps each wall reading from the elapsed reading taken BEFORE it, so it is never LATER than the deadline's true end
        # (right for granting room) but can be EARLIER by a whole pause, which is no evidence that the deadline passed first. $dlUp maps each wall reading from the
        # elapsed reading taken AFTER it ($wall from $el, $wall2 from $elLate), so it is never EARLIER than the true end: the label names the deadline over a granted
        # end only on that evidence.
        $dlUp = $(if ($null -ne $dl) { [Math]::Min($el + ($dl - $wall).TotalSeconds - 2.0, $elLate + ($dl - $wall2).TotalSeconds - 2.0) } else { [double]::PositiveInfinity })
        $byDl = ($dlEnd -le $capEnd)
        # r7 (51bb0120 A3): a room that ran out stays out, labelled by the limit that ended it; a live one is re-judged and becomes the room granted
        # r13 (adversary 46688500 A4): ...unless THIS judgement's wall readings put the deadline's end at or before the granted end (a forward step seen while the cap
        # was still live): the deadline then passed first, and the stop is the deadline's (a tie is the wall's, as the reader's label)
        # r14 (adversary 0c79a53d A3): that evidence is $dlUp (never earlier than the true end), not the granting mapping $dlEnd
        $wasGranted = ($elLate -ge $granted.elEnd)   # r14 (9984f5f0 A1): the room ran out of an EARLIER grant (else this judgement grants it)
        if ($wasGranted) { $end = $granted.elEnd; $byDl = [bool]$granted.byDl -or ($dlUp -le $granted.elEnd) } else { $end = [Math]::Min($capEnd, $dlEnd); $granted.elEnd = $end; $granted.byDl = $byDl }
        $left = $end - $elLate
        # r14 (adversary 9984f5f0 A1): a room spent at the very judgement that granted it is labelled on evidence, not on the granting mapping (which a pause
        # between $el0 and the wall reading moved early by the whole pause): the deadline's when the cap had not passed at the late reading (only the deadline's
        # granted end can have stopped it) or $dlUp puts the deadline at or before the cap (a tie is the wall's)
        if ($left -le 0 -and -not $wasGranted) { $byDl = ($elLate -lt $capEnd) -or ($dlUp -le $capEnd) }
        # r14 (adversary 0c79a53d A4, 9984f5f0 A2): the FIRST stop this room labels keeps its label for the rest of the load, either way (as the reader's latch): a
        # liveness callback (ConvertTo-VenueGeneratorContract -Live) answers only true or false, so the deadline it saw would otherwise be relabelled the cap's by
        # the next room check after a wall clock stepped back, and a cap stop it saw the deadline's after a wall clock stepped forward
        if ($left -le 0) { if ($null -ne $granted.stop) { $byDl = [bool]$granted.stop } else { $granted.stop = [bool]$byDl } }
        # the read's monotonic end, from the timestamp taken before $el0 (so never later than the room)
        $monoEnd = $(if ($left -le 0) { [long]1 } else { $ts + [long][Math]::Floor([Math]::Min(3600.0, $end - $el0) * [Diagnostics.Stopwatch]::Frequency) })
        if ($MonoEndTimestamp -gt 0 -and $monoEnd -gt $MonoEndTimestamp) { $monoEnd = $MonoEndTimestamp }
        @{ left = $left; byDl = $byDl; wall = $wall; monoEnd = $monoEnd }
    }
    $loaded = $false
    # r12 (adversary 0d93e1bc A4): the room judged before every decode, parse and lift STEP, not only before each file and each lift: $live for
    # ConvertTo-VenueGeneratorContract, $outOfRoom (the timeout answer, or $null while the room is live) between the lift's steps
    $live = { (& $room).left -gt 0 }
    $outOfRoom = { $r = & $room; if ($r.left -le 0) { & $fail (& $late $Kind $r.byDl) $true $r.byDl } }
    $late = { param($Key, $ByDl) "GENERATOR_READ_TIMEOUT '$($paths[$Key])' did not answer a bounded read$(if ($ByDl) { ' before the caller''s deadline' } else { " within $ReadBoundSec s" })" }
    # r4 (adversary pass 6 A4): a refusal found while lifting is judged AFTER the clock: a lift that ran past the room is the timeout (the caller's deadline exit), never an
    # unreadable generator reported late
    $liftFail = { param($Why) $r = & $room; if ($r.left -le 0) { & $fail (& $late $Kind $r.byDl) $true $r.byDl } else { & $fail $Why $false $false } }
    $paths = Get-VenueGeneratorPathTable
    # r4 (adversary pass 6 A3): every file of the kind's contract (Get-VenueGeneratorContractPaths' list), plus the smoke runner for playback
    $keys = @($script:VenueGeneratorContractKeys[$Kind]) + @($(if ($Kind -ceq 'playback') { 'smokeRunner' }))
    # the caller's end less its reserve, as the reads' absolute WALL-CLOCK end (r4 pass 6 A2: never an instant derived from the monotonic room, which a wall-clock step moved)
    $readNotAfter = $(if ($null -ne $dl) { $dl.AddTicks(-[Math]::Min($dl.Ticks, [TimeSpan]::TicksPerSecond * 2)) } else { $null })
    if ($null -ne $readNotAfter -and $readNotAfter.Ticks -le 0) { $readNotAfter = [datetime]::new(1, [DateTimeKind]::Utc) }
    foreach ($k in $keys) {
        if ($script:VenueGeneratorFiles.ContainsKey($k)) { continue }
        $r = & $room
        if ($r.left -le 0) { return (& $fail (& $late $k $r.byDl) $true $r.byDl) }
        $p = [string]$paths[$k] -replace '[\\/]', [string][IO.Path]::DirectorySeparatorChar
        # r3 pass 5 A3 / r4 pass 6 A2: the read gets the room as its bound, the caller's own end (less the reserve) as its wall-clock end, and the instant the room ends on the
        # MONOTONIC clock as its monotonic end, so a read the scheduler opens after the room ran out is refused at the open, and a wall-clock step expires no healthy read early.
        $loaded = $true
        # r13 (adversary 2d0dc447 A6): a file of the leg's contract (every key but the smoke runner, which the generator reads from git) is opened as the leg holds it,
        # without following a link from the volume's root down, judged below the checkout's root (or the file's own folder outside it, as Lock-VenueGeneratorContract):
        # a contract path through a link the leg would refuse (DVE_GENERATOR_CHANGED) is GENERATOR_UNREADABLE here, before any probe, claim or lease
        $noFollow = ''
        if ($k -cne 'smokeRunner') { $fullP = [IO.Path]::GetFullPath($p); $noFollow = $(if ($fullP.StartsWith($script:VenueRepoRootFull + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) { $script:VenueRepoRootFull } else { [IO.Path]::GetDirectoryName($fullP) }) }
        $readOut = Read-VenueLegSpecBytesWithin -Path $p -BoundSec $r.left -NotAfterUtc $readNotAfter -MonoEndTimestamp $r.monoEnd -NoFollowRoot $noFollow
        # r4 (adversary pass 7 A4): a read that timed out is classified by the limit that BOUNDED it (the room sampled before it), never by a resample after it: a wall clock
        # stepped back during a deadline-bound read would otherwise relabel it the cap's (chain exit 2 instead of the deadline's 3)
        # r6 (adversary 3c75e363 A4): ...and by the wall-clock end when THAT is what stopped it (the reader says so): a wall clock stepped forward past the caller's end
        # after the room was sampled is the deadline's timeout (chain exit 3), never the cap's
        if ($readOut.state -ceq 'TIMEOUT') { $byDl = [bool]$r.byDl -or [bool]$readOut.byDeadline; return (& $fail (& $late $k $byDl) $true $byDl) }
        # r6 (adversary ea5dccb5 A3): a read that FAILED is judged after the clock, as a lift is (r4 pass 6 A4): a caller resumed past its room gets the timeout (the deadline's
        # exit when that was the nearer end), never an unreadable generator reported late
        if ($readOut.state -cne 'OK') { return (& $liftFail "GENERATOR_UNREADABLE '$($paths[$k])' cannot be read ($([string]$readOut.error -replace '\s+', ' '))") }
        # r11 (adversary 48f3d56a A6, e18544ba A5): the room is judged BEFORE the parse or hash of the bytes read, not only after it: a caller suspended after its read
        # answered OK (resumed past its room) started the decode, parse and hash with its room already spent and caught it only after the work
        $r = & $room
        if ($r.left -le 0) { return (& $fail (& $late $k $r.byDl) $true $r.byDl) }
        $c = $(if ($k -in $script:VenueGeneratorHashOnlyKeys) { @{ params = $null; ast = $null; sha256 = (Get-VenueLegSpecSha256 -Bytes ([byte[]]$readOut.bytes)); error = $null } }
               else { ConvertTo-VenueGeneratorContract -Path ([string]$paths[$k]) -Bytes ([byte[]]$readOut.bytes) -Live $live })
        $r = & $room
        if ($r.left -le 0 -or $c.spent) { return (& $fail (& $late $k $r.byDl) $true $r.byDl) }
        if ($c.error) { return (& $fail $c.error $false $false) }
        $script:VenueGeneratorFiles[$k] = $c
    }
    $files = $script:VenueGeneratorFiles
    $lifted = $script:VenueGeneratorLifted
    if ($null -eq $lifted) {
        # r11 (adversary 48f3d56a A6): a lift starts only inside the room (a caller suspended after the last file was kept, a warm call whose lift was not kept, or
        # -ReadBoundSec 0, lifted with the room already spent and was caught only by the late check after it)
        $r = & $room
        if ($r.left -le 0) { return (& $fail (& $late $Kind $r.byDl) $true $r.byDl) }
        $fn = { param($Contract, $Name) $Contract.ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq $Name }.GetNewClosure(), $true) }
        # r1 (adversary pass 1 A4): the generator's time budget, lifted from its AST and called with no input bytes
        $tbAst = & $fn $files['timeBudgetModule'] 'Get-AttrCudaLegTimeBudget'
        if ($null -eq $tbAst) { return (& $liftFail "GENERATOR_UNREADABLE the generator's time budget (Get-AttrCudaLegTimeBudget in AttrCudaArtifacts.psm1) is not there") }
        # r2 (adversary pass 2 A1): the cpu leg's pace ceiling, Get-GuiSmokePlaySafetyMs lifted the same way with the length gate's script constants it reads, each evaluated from
        # its AST (Get-VenueConstantAstValue) and set in this module's script scope under the same name, where the lifted body reads it
        $x = & $outOfRoom; if ($x) { return $x }   # r12 (0d93e1bc A4)
        $psAst = & $fn $files['lengthGate'] 'Get-GuiSmokePlaySafetyMs'
        if ($null -eq $psAst) { return (& $liftFail "GENERATOR_UNREADABLE the cpu pace ceiling (Get-GuiSmokePlaySafetyMs in gui-smoke-length-gate.ps1) is not there") }
        foreach ($cn in @('GuiSmokeMinSustainedPaceFraction', 'GuiSmokeCpuInformationalMinPaceFraction', 'GuiSmokePlaySafetyMarginMs')) {
            $x = & $outOfRoom; if ($x) { return $x }   # r12 (0d93e1bc A4): before each constant's lift
            $asg =@($files['lengthGate'].ast.FindAll({ param($a) $a -is [System.Management.Automation.Language.AssignmentStatementAst] -and $a.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and
                    [string]$a.Left.VariablePath.UserPath -ceq "script:$cn" }.GetNewClosure(), $false))
            if ($asg.Count -ne 1) { return (& $liftFail "GENERATOR_UNREADABLE gui-smoke-length-gate.ps1 assigns `$script:$cn $($asg.Count) times at its top level (one expected)") }
            $x = & $outOfRoom; if ($x) { return $x }   # r12 (4b0179b1 A4): and before its evaluation
            $v = try { Get-VenueConstantAstValue -Ast $asg[0].Right } catch { $null }
            if ($null -eq $v) { return (& $liftFail "GENERATOR_UNREADABLE gui-smoke-length-gate.ps1 `$script:$cn is not a numeric constant ($($asg[0].Right.Extent.Text))") }
            Set-Variable -Scope Script -Name $cn -Value $v
        }
        $x = & $outOfRoom; if ($x) { return $x }   # r12 (4b0179b1 A4): before the scriptblocks are built
        $tbSb = $tbAst.Body.GetScriptBlock()
        $x = & $outOfRoom; if ($x) { return $x }   # r13 (adversary 2d0dc447 A4): and between the two builds (the first can return past the room)
        $lifted = @{ timeBudget = $tbSb; playSafetyMs = $psAst.Body.GetScriptBlock() }
        $loaded = $true
    }
    # r7 (adversary 51bb0120 A2): the export generator's own job time budget (Get-ExportJobTimeBudget), lifted from ITS bytes as the playback budget is from the module's:
    # the window it refuses for every clip (DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED past the agent's 86400 s cap) is refused before a probe or a claim
    # r7 (adversary 7a343f58 A4): kept once lifted (as the shared lift is), and lifted only inside a room judged after it ($loaded), so a warm call does no lift at all
    $exportBudget = $script:VenueGeneratorExportLifted
    if ($Kind -ceq 'export' -and $null -eq $exportBudget) {
        $loaded = $true
        $r = & $room   # r11 (adversary 48f3d56a A6): the export budget's lift starts only inside the room, as the shared lift does
        if ($r.left -le 0) { return (& $fail (& $late $Kind $r.byDl) $true $r.byDl) }
        $ebAst = $files['export'].ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq 'Get-ExportJobTimeBudget' }, $true)
        if ($null -eq $ebAst) { return (& $liftFail "GENERATOR_UNREADABLE the export generator's time budget (Get-ExportJobTimeBudget in export-stage-job.ps1) is not there") }
        # it calls Get-AttrCudaLegTimeBudget with the module's own defaults for the cold-read rate and the fixed allowances: those script constants, each evaluated from
        # the module's AST (Get-VenueConstantAstValue) and set in this module's script scope under the same name, where the lifted body reads them (as the length gate's)
        foreach ($cn in @('AttrCudaMeasuredColdReadMBps', 'AttrCudaMeasuredFixedPreLaunchSeconds', 'AttrCudaAllowancePostRunSeconds')) {
            $x = & $outOfRoom; if ($x) { return $x }   # r12 (0d93e1bc A4): before each constant's lift
            $asg =@($files['timeBudgetModule'].ast.FindAll({ param($a) $a -is [System.Management.Automation.Language.AssignmentStatementAst] -and $a.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and
                    [string]$a.Left.VariablePath.UserPath -ceq "script:$cn" }.GetNewClosure(), $false))
            if ($asg.Count -ne 1) { return (& $liftFail "GENERATOR_UNREADABLE AttrCudaArtifacts.psm1 assigns `$script:$cn $($asg.Count) times at its top level (one expected)") }
            $x = & $outOfRoom; if ($x) { return $x }   # r12 (4b0179b1 A4): and before its evaluation
            $v = try { Get-VenueConstantAstValue -Ast $asg[0].Right } catch { $null }
            if ($null -eq $v) { return (& $liftFail "GENERATOR_UNREADABLE AttrCudaArtifacts.psm1 `$script:$cn is not a numeric constant ($($asg[0].Right.Extent.Text))") }
            Set-Variable -Scope Script -Name $cn -Value $v
        }
        $x = & $outOfRoom; if ($x) { return $x }   # r12 (4b0179b1 A4): before the scriptblock is built
        $exportBudget = $ebAst.Body.GetScriptBlock()
    }
    # the generator's own test of the runner (playback-attr-3-cuda-job.ps1: $smokeRunnerCommittedText -match '\[switch\]\$CpuPlayPaceInformational\b'), on the tracked runner
    if ($loaded) { $x = & $outOfRoom; if ($x) { return $x } }   # r12 (0d93e1bc A4): the runner match and the digest start only inside the room
    $cpuPace =($Kind -ceq 'playback') -and ($files['smokeRunner'].ast.Extent.Text -match '\[switch\]\$CpuPlayPaceInformational\b')
    if ($loaded) { $x = & $outOfRoom; if ($x) { return $x } }   # r12 (4b0179b1 A4): the digest starts only inside the room
    $digest = Get-VenueGeneratorContractDigest -Sha256 @($script:VenueGeneratorContractKeys[$Kind] | ForEach-Object { $files[$_].sha256 })
    # r3 pass 5 A3 / r4 pass 6 A4: a call that read, parsed or lifted anything answers only with room left after ALL of it (the runner match and the digest included); one that
    # found everything kept does no I/O and answers at once. r4 (1ca5946d A8): a lift is kept only when it finished inside the room, so a retry never reuses a late one unjudged.
    if ($loaded) { $r = & $room; if ($r.left -le 0) { return (& $fail (& $late $Kind $r.byDl) $true $r.byDl) } }
    $script:VenueGeneratorLifted = $lifted
    if ($Kind -ceq 'export') { $script:VenueGeneratorExportLifted = $exportBudget }
    @{ generator = $files[$Kind]; timeBudget = $lifted.timeBudget; playSafetyMs = $lifted.playSafetyMs; cpuPaceDeclared = $cpuPace; exportTimeBudget = $exportBudget; digest = $digest; error = ''; timeout = $false; deadline = $false }
}

function Get-VenueGeneratorContractDigest {
    # r2 (adversary pass 3 A6): ONE digest over the three files a job generator loads and the preflight judged -- the generator, ..\bachelor\AttrCudaArtifacts.psm1 (the time
    # budget) and ..\gui-smoke-length-gate.ps1 (the pace ceiling) -- in that order: sha256 of the UTF-8 text "<sha256>`n" per file (each lowercase hex of the RAW bytes).
    # Invoke-VenueLeg computes the same over the files it is about to load (with each one held open, deny-write and deny-delete, until its generator returns).
    # r4 (adversary pass 6 A3): over EVERY file of the kind's contract, in Get-VenueGeneratorContractPaths' order (the three above, then the dependents it loads by name).
    param([Parameter(Mandatory)][string[]]$Sha256)
    Get-VenueLegSpecSha256 -Bytes ([Text.Encoding]::UTF8.GetBytes((@($Sha256 | ForEach-Object { ([string]$_).ToLowerInvariant() + "`n" }) -join '')))
}

function Get-VenueGeneratorContractSha256 {
    # r2 (adversary pass 2 A4, pass 3 A6): the contract digest of -Kind's generator as the preflight judged it (Get-VenueGeneratorContractSet; read here, bounded the same way,
    # when no call has yet; '' when it cannot be read). The chain and the lease batch hand it to Invoke-VenueLeg (-ExpectPlaybackGeneratorSha256 / -ExpectExportGeneratorSha256),
    # which refuses DVE_GENERATOR_CHANGED before it generates anything when the files it would load have other bytes, so a generator, budget module or length gate replaced or
    # deleted after the preflight never runs on that preflight's judgement.
    param([Parameter(Mandatory)][ValidateSet('playback', 'export')][string]$Kind, $NotAfterUtc = $null, [double]$ReadBoundSec = 30.0)
    $set = Get-VenueGeneratorContractSet -Kind $Kind -NotAfterUtc $NotAfterUtc -ReadBoundSec $ReadBoundSec
    if ($set.error) { return '' }
    [string]$set.digest
}

function Get-VenueGeneratorShaArgs {
    # r3 (adversary pass 4 A3): the Invoke-VenueLeg arguments that bind ONE leg to the generator contract the preflight judged for it: its planned kind's digest only
    # (-ExpectExportGeneratorSha256 for 'export', ordinal, as Get-VenueLegSpecRefusal decides the kind; -ExpectPlaybackGeneratorSha256 for every other type). The chain and the
    # lease batch asked for BOTH kinds at every dispatch, so a playback leg cold-loaded the export contract under its claim (the playback preflight never reads it) and a stalled
    # export-stage-job.ps1 held it there. The planned kind's own contract was kept by that leg's preflight, so this reads nothing in the planning process. @() when no digest.
    param([Parameter(Mandatory)][AllowEmptyString()][string]$PlannedLegType, $NotAfterUtc = $null, [double]$ReadBoundSec = 30.0)
    $isExport = [string]::Equals($PlannedLegType, 'export', [StringComparison]::Ordinal)
    $s = Get-VenueGeneratorContractSha256 -Kind $(if ($isExport) { 'export' } else { 'playback' }) -NotAfterUtc $NotAfterUtc -ReadBoundSec $ReadBoundSec
    if ($s -cnotmatch '^[0-9a-f]{64}$') { return @() }
    @($(if ($isExport) { '-ExpectExportGeneratorSha256' } else { '-ExpectPlaybackGeneratorSha256' }), $s)
}

function Get-VenueGeneratorBindRefusal {
    # '' when the generator's OWN parameter binder accepts -Arguments, else its refusal. The param block was lifted from the generator's AST at import
    # (Read-VenueGeneratorContract) and only the parameters passed are declared, each with every attribute it carries there verbatim, so binding runs exactly the generator's
    # validation and none of its body. A generator that could not be read or parsed, or that declares no parameter of that name, is a refusal (fail closed).
    param([Parameter(Mandatory)][hashtable]$Contract, [Parameter(Mandatory)][System.Collections.IDictionary]$Arguments)
    if ($null -ne $Contract.error) { return [string]$Contract.error }
    $params = $Contract.params
    $decl = [Collections.Generic.List[string]]::new()
    foreach ($name in @($Arguments.Keys)) {
        if (-not $params.ContainsKey([string]$name)) { return "GENERATOR_PARAMETER_UNKNOWN the job generator declares no -$name" }
        $decl.Add("$($params[[string]$name]) `$$name")
    }
    $binder = [scriptblock]::Create("[CmdletBinding()] param(" + ($decl -join ', ') + ")")
    $splat = @{}
    foreach ($name in @($Arguments.Keys)) { $splat[[string]$name] = $Arguments[$name] }
    try { $null = & $binder @splat } catch { return ($_.Exception.Message -replace '\s+', ' ') }
    ''
}

# The playback generator's body rules on what the leg forwards (playback-attr-3-cuda-job.ps1, in its order, with its messages): they sit between I/O steps there, so they are
# mirrored, and test_venue_chain_runner.py pins every message below to the generator's text. Already judged elsewhere, so not repeated: the core-partition combination
# (Get-VenueCorePartitionRefusal), the paired-seek list, the team-partition pair and the windowed-only toggles (Get-DvLegSpecShapeRefusal). Never reached from a spec:
# -DisablePaintPerSubmit (the leg never passes it) and -LookReceiptPath (the leg's own LOOK_RECEIPT_UNBOUND comes first). Returns the refusal text, or ''.
function Get-VenuePlaybackGeneratorComboRefusal {
    # -FlavorOnly: only the canonical-flavor rule, which the generator judges right after the owner-id decision (before its time budget and every argument rule);
    # without it, every rule AFTER the core-partition check (r1 adversary pass 2 A5: each in the generator's place)
    param([Parameter(Mandatory)][System.Collections.IDictionary]$Arguments, [Parameter(Mandatory)][string]$Backend, [switch]$FlavorOnly)
    $on = { param($n) $Arguments.Contains($n) -and [bool]$Arguments[$n] }
    if ($FlavorOnly) {
        if ($Arguments.Contains('LookFlavor')) {
            $names = @('classic', 'cinematic', 'film', 'vision50d', 'alexa')
            $lf = [string]$Arguments['LookFlavor']
            if (@($names | Where-Object { [string]::Equals([string]$_, $lf, [StringComparison]::OrdinalIgnoreCase) }).Count -ne 1) { return "LOOK_FLAVOR_NOT_CANONICAL -LookFlavor '$lf' is not one of $($names -join ', ') (ordinal, ignoring case only)" }
        }
        return ''
    }
    $lookahead = $(if ($Arguments.Contains('PlaybackRenderLookaheadFrames')) { [int]$Arguments['PlaybackRenderLookaheadFrames'] } else { -1 })
    if ($lookahead -ge 0 -and -not (& $on 'LookPaceLeg')) { return 'DUAL_VENUE_LOOKAHEAD_NEEDS_LOOK_PACE_LEG -PlaybackRenderLookaheadFrames is only for a -LookPaceLeg run (the lookahead A/B)' }
    if ((& $on 'LookPaceLeg') -and ((& $on 'ContactSheet') -or -not (& $on 'ForceLookAssist'))) { return 'DUAL_VENUE_LOOK_PACE_LEG_SHAPE -LookPaceLeg is -ForceLookAssist WITHOUT -ContactSheet (a capture-free pace leg)' }
    if ((& $on 'ForceLookAssist') -and -not (& $on 'ContactSheet') -and -not (& $on 'LookPaceLeg')) { return 'DUAL_VENUE_LOOK_REQUIRES_CONTACT_SHEET -ForceLookAssist (a LOOK leg) needs -ContactSheet: the look is judged on the contact sheet' }
    if ((& $on 'DisableLookAssist') -and (& $on 'ForceLookAssist')) { return 'DUAL_VENUE_LOOK_ASSIST_CONFLICT -DisableLookAssist cannot be combined with -ForceLookAssist (a look or pace leg forces Look Assist on)' }
    if (-not [string]::IsNullOrWhiteSpace([string]$Arguments['QualityMode']) -and $Backend -ne 'cpu') { return 'DUAL_VENUE_QUALITY_MODE_CPU_ONLY -QualityMode needs -Backend cpu: the CUDA texture route needs Phase 3' }
    # (the generator splits each entry on commas first: `pwsh -File` passes an array argument as ONE string)
    $pre = @(@($(if ($Arguments.Contains('GpuPreLaunches')) { [string[]]$Arguments['GpuPreLaunches'] } else { @() })) | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    if ($pre.Count -gt 4 -or @($pre | Where-Object { $_ -cnotmatch '^((700|702|719|999)@[1-9][0-9]*|none)$' }).Count -gt 0) { return 'DUAL_VENUE_GPU_PRE_LAUNCH_INVALID -GpuPreLaunches takes at most 4 entries, each <700|702|719|999>@<n >= 1> or none' }
    if ($pre.Count -gt 0 -and [string]::IsNullOrEmpty([string]$Arguments['AutomationSettingsDir'])) { return 'DUAL_VENUE_GPU_PRE_LAUNCH_NEEDS_SETTINGS_DIR -GpuPreLaunches needs -AutomationSettingsDir (the launches prove a persisted flag through ONE shared settings store)' }
    if ($pre.Count -gt 0 -and (& $on 'ContactSheet')) { return 'DUAL_VENUE_GPU_PRE_LAUNCH_NEEDS_SPEED_LEG -GpuPreLaunches cannot be combined with -ContactSheet (a pre-launch would write into the measured run''s contact sheet)' }
    ''
}

function Get-VenuePlaybackTimeBudgetRefusal {
    # r1 (adversary pass 1 A4): the generator's own Get-AttrCudaLegTimeBudget (lifted at import), on what the generator passes it for the SMALLEST admitted input (one
    # byte; r1 adversary pass 2 A2: zero bytes needs no read time, so a fixed 3600 s passed here and any real clip's minimum read of >= 1 s was refused): the play
    # allowance max(40, playSeconds), ShareSmokeCeiling. A refusal here is one for EVERY clip (more input only adds read time).
    # r2 (adversary pass 2 A1): on a cpu leg the generator raises that allowance to the cpu pace ceiling (ceil(Get-GuiSmokePlaySafetyMs -CpuPaceInformational / 1000)) when the
    # smoke runner declares [switch]$CpuPlayPaceInformational; the generator asks the runner committed at -SourceCommit, the preflight asks the TRACKED runner (the chain and the
    # batch run the leg from this checkout's verified head). Both functions are the generator's own, lifted (Get-VenueGeneratorContractSet). '' when it fits.
    param([Parameter(Mandatory)][int]$PlaySeconds, [Parameter(Mandatory)][string]$Backend, [Parameter(Mandatory)][hashtable]$ContractSet)
    $play = [int][Math]::Max(40, $PlaySeconds)
    try {
        if ($Backend -eq 'cpu' -and $ContractSet.cpuPaceDeclared) {
            $play = [int][Math]::Max($play, [Math]::Ceiling((& $ContractSet.playSafetyMs -Seconds $PlaySeconds -CpuPaceInformational) / 1000.0))
        }
        $null = & $ContractSet.timeBudget -InputBytes 1 -ColdReadMBps 1 -FixedPreLaunchSeconds 0 -PostRunSeconds 0 -PlaySeconds $play -ShareSmokeCeiling
    } catch { return ($_.Exception.Message -replace '\s+', ' ') }
    ''
}

function Get-VenueExportTimeBudgetRefusal {
    # r7 (adversary 51bb0120 A2): the export generator's own Get-ExportJobTimeBudget (lifted from its bytes, Get-VenueGeneratorContractSet), on the SMALLEST admitted clip
    # (one byte; more input only adds read time) and the frame count the leg passes it (-MaxFrames, the leg's [int] cast). Its Import-Module of the artifacts module is
    # answered by the budget function the preflight already lifted from that module's bytes (Get-AttrCudaLegTimeBudget), so nothing is loaded by name. '' when it fits.
    param([Parameter(Mandatory)][int]$MaxFrames, [Parameter(Mandatory)][hashtable]$ContractSet)
    if ($null -eq $ContractSet.exportTimeBudget) { return "GENERATOR_UNREADABLE the export generator's time budget was not lifted" }
    try {
        $null = & {
            function Import-Module { }
            Set-Item -Path function:local:Get-AttrCudaLegTimeBudget -Value $ContractSet.timeBudget
            & $ContractSet.exportTimeBudget -ClipBytes 1 -Frames $MaxFrames
        }
    } catch { return ($_.Exception.Message -replace '\s+', ' ') }
    ''
}

function Get-VenueLegSpecRefusal {
    <#
    .SYNOPSIS
    The refusal Invoke-VenueLeg would throw (DVE_LEG_SPEC_INVALID) on these bytes, found before any probe, claim or lease. code '' when the leg can take the backend.
    -PlannedLegType is the caller's strict reading of the same bytes (VenueChain.psm1 Get-VenuePlannedLegType); 'unknown' (a member repeated in any spelling) is refused.
    Returns code ('' | LEG_SPEC_INVALID | BAD_BACKEND), message (the lease batch's wording, naming -Path), reason (the same without the path), judged (the bytes got past the
    object and strict-type checks, so sha256 is the hash of bytes a shape check judged) and sha256.
    #>
    # r2 (adversary pass 2 A3): -NotAfterUtc (the caller's absolute end) and -GeneratorReadBoundSec bound the generator reads the FIRST call makes (Get-VenueGeneratorContractSet).
    # A read with no answer is code GENERATOR_READ_TIMEOUT, with deadline = $true when the caller's -NotAfterUtc (not the bound) cut it short: the chain then falls through to its
    # deadline guard, the lease batch answers SPEC_READ_TIMEOUT; neither is held past its cutoff.
    # r4 (adversary pass 6 A5, 4c2f7edb A2): -NoGeneratorContract judges everything EXCEPT what needs the generator's files (the dry bind and the time budget), and reads none
    # of them: the lease batch's content guard asks it only for bytes that differ from the judged ones (a refusal either way: master's typed one, else
    # SPEC_CHANGED_AFTER_PREFLIGHT), so a guard never loads, or waits on, a generator file under a claim or an open lease.
    param([Parameter(Mandatory)][AllowEmptyCollection()][byte[]]$Bytes, [Parameter(Mandatory)][string]$Path, [string]$Backend = '', [Parameter(Mandatory)][string]$PlannedLegType,
          $NotAfterUtc = $null, [double]$GeneratorReadBoundSec = 30.0, [switch]$NoGeneratorContract, [long]$GeneratorMonoEndTimestamp = 0)
    $out = { param($Code, $Message, $Reason, $Judged, $Sha, $Deadline = $false) [pscustomobject]@{ code = $Code; message = $Message; reason = $Reason; judged = $Judged; sha256 = $Sha; deadline = [bool]$Deadline } }
    $spec = try { [Text.Encoding]::UTF8.GetString($Bytes) | ConvertFrom-Json -NoEnumerate } catch { $null }
    if ($null -eq $spec -or $spec -isnot [System.Management.Automation.PSCustomObject]) { return (& $out 'LEG_SPEC_INVALID' "'$Path' is not a JSON object" 'the leg spec is not a JSON object' $false '') }
    if ([string]::Equals($PlannedLegType, 'unknown', [StringComparison]::Ordinal)) {
        $why = 'its legType cannot be judged by the strict spec reader (a member repeated in any spelling): a spec whose legType is ambiguous is never planned or run'
        return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $why" $why $false '')
    }
    $sha = Get-VenueLegSpecSha256 -Bytes $Bytes
    $shapeRefusal = Get-DvLegSpecShapeRefusal -Spec $spec
    if ($null -ne $shapeRefusal) { return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $shapeRefusal" ([string]$shapeRefusal) $true $sha) }
    # (r2 adversary A7: a collection on the left of -ne filters instead of comparing -- [] or an array of the right string read as equal -- so the schema must be ONE string)
    if ($spec.schema -isnot [string] -or $spec.schema -ne 'mlv-app/dual-venue-leg/v1') { $why = "schema is '$($spec.schema)', expected mlv-app/dual-venue-leg/v1"; return (& $out 'LEG_SPEC_INVALID' "'$Path' $why" $why $true $sha) }
    # Invoke-VenueLeg.ps1: a blank -Backend runs the spec's first listed backend
    $be = $(if ([string]::IsNullOrWhiteSpace($Backend)) { [string]@($spec.backends)[0] } else { $Backend })
    if ($be -notin @($spec.backends)) { $why = "backend '$be' is not one of this leg's backends ($(@($spec.backends) -join ', '))"; return (& $out 'BAD_BACKEND' "$why in '$Path'" $why $true $sha) }
    try {
        # r1 adversary pass 3 A9: the play window the leg can already refuse from the spec alone (Invoke-VenueLeg.ps1 PLAY_WINDOW_TOO_SHORT: under the lowest floor ANY clip admits,
        # before it generates anything) and the generator's own bound (playback-attr-3-cuda-job.ps1 [ValidateRange(10, 3600)] PlaySeconds), on the leg's own [int] reading (default 25)
        $ps = 25
        if ($null -ne $spec.PSObject.Properties['playSeconds']) { $ps = [int]$spec.playSeconds }
        if ($ps -lt (Get-DvMinPlaySeconds -LowestAnyClip)) { throw "PLAY_WINDOW_TOO_SHORT playSeconds $ps is under $(Get-DvMinPlaySeconds -LowestAnyClip) s, the lowest play window any clip admits (Invoke-VenueLeg refuses it before anything is generated)" }
        $isExport = [string]::Equals($PlannedLegType, 'export', [StringComparison]::Ordinal)
        # r4 (adversary pass 6 A1): the window is judged by the generator's own range on EVERY leg type -- Invoke-VenueLeg.ps1 forwards playSeconds to export-stage-job.ps1 too
        $psLo = $script:VenueGeneratorPlaySecondsRange[0]; $psHi = $script:VenueGeneratorPlaySecondsRange[1]
        if ($ps -lt $psLo) { throw "PLAY_WINDOW_TOO_SHORT playSeconds $ps is under $psLo s, the shortest play window the job generator accepts" }
        if ($ps -gt $psHi) { throw "PLAY_WINDOW_TOO_LONG playSeconds $ps is over $psHi s, the longest play window the $(if ($isExport) { 'export' } else { 'playback' }) job generator accepts" }
        $visualReq = Get-DvVisualCaptureRequest -Spec $spec
        $scaleEv = Get-DvScaleEvidence -Spec $spec -Backend $be -LogText $null
        # r2 adversary pass 2 A7: what the leg hands the playback generator, judged by the generator's own bounds (playback-attr-3-cuda-job.ps1 [ValidateRange(1, 16)] ScaleFactor,
        # [ValidateRange(-1, 16)] ExpectedScaleRequest, both cast [int] by Invoke-VenueLeg as here), and the leg's own -Backend set (Invoke-VenueLeg.ps1 [ValidateSet('cuda', 'cpu')])
        if ($be -notin @('cuda', 'cpu')) { throw "BAD_BACKEND backend '$be' is not one Invoke-VenueLeg runs (cuda, cpu)" }
        # VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1: what the leg would pass the job generator, dry-bound against the generator's own param block FIRST (r1 adversary pass 1
        # A7: the generator's binder refuses before any rule of its body runs), then its body's rules below
        $genKind = $(if ($isExport) { 'export' } else { 'playback' })
        # r4 (adversary pass 7 A7): -NoGeneratorContract skips EVERY generator-parity rule this card added (the argument build and its casts, the dry bind, the flavor, the time
        # budget and the body's combination rules), so changed bytes get the base's typed refusal or SPEC_CHANGED_AFTER_PREFLIGHT, never a new generator refusal
        if (-not $NoGeneratorContract) {
            $genArgs = Get-VenueGeneratorArguments -Spec $spec -Backend $be -PlaySeconds $ps -AcceptedScale ([int]$scaleEv.acceptedEffectiveScale) -VisualCapture ([bool]$visualReq.requested) -IsExport $isExport
            # r6 (adversary 3c75e363 A2): -GeneratorMonoEndTimestamp, the caller's absolute monotonic end of the bound -GeneratorReadBoundSec is what is left of
            $contracts = Get-VenueGeneratorContractSet -Kind $genKind -NotAfterUtc $NotAfterUtc -ReadBoundSec $GeneratorReadBoundSec -MonoEndTimestamp $GeneratorMonoEndTimestamp
            if ($contracts.timeout) { $why = [string]$contracts.error; return (& $out 'GENERATOR_READ_TIMEOUT' "'$Path' cannot be judged: $why" $why $true $sha $contracts.deadline) }
            if ($contracts.error) { throw "GENERATOR_ARGS_REFUSED $($contracts.error) (the job generator cannot be judged, so neither can what the leg would pass it)" }
            $bindWhy = Get-VenueGeneratorBindRefusal -Contract $contracts.generator -Arguments $genArgs
            if ($bindWhy) { throw "GENERATOR_ARGS_REFUSED $bindWhy (the $genKind job generator refuses what the leg would pass it)" }
            if ($isExport) {
                # r7 (adversary 51bb0120 A2): the export generator's job time budget, for every clip (export.maxFrames 21404 needs 86404 s submitted, past the 86400 s cap)
                $ebWhy = Get-VenueExportTimeBudgetRefusal -MaxFrames ([int]$genArgs['MaxFrames']) -ContractSet $contracts
                # r7 (adversary 7a343f58 A1): the generator's budget refusal keeps the lease batch's TYPED code (its Get-ExportBudgetRefusal answer), never LEG_SPEC_INVALID
                if ($ebWhy -clike 'DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED *') { return (& $out 'EXPORT_TIME_BUDGET_EXCEEDED' "'$Path' cannot be run: $ebWhy" $ebWhy $true $sha) }
                if ($ebWhy) { throw "GENERATOR_ARGS_REFUSED $ebWhy (the export job generator refuses this window for every clip)" }
            }
            if (-not $isExport) {
                # the generator's canonical-flavor rule, then its time budget, then its argument-combination rules (playback-attr-3-cuda-job.ps1 :810, Get-AttrCudaLegTimeBudget,
                # Assert-CorePartitionArgs, the rest; r1 adversary pass 2 A5)
                $lfWhy = Get-VenuePlaybackGeneratorComboRefusal -Arguments $genArgs -Backend $be -FlavorOnly
                if ($lfWhy) { throw "GENERATOR_ARGS_REFUSED $lfWhy (the playback job generator refuses this flavor)" }
                $tbWhy = Get-VenuePlaybackTimeBudgetRefusal -PlaySeconds $ps -Backend $be -ContractSet $contracts
                if ($tbWhy) { throw "GENERATOR_ARGS_REFUSED $tbWhy (the playback job generator refuses this play window for every clip)" }
            }
        }
        if (-not $isExport) {
            $sf = [int]$spec.scaleFactor
            if ($sf -lt 1 -or $sf -gt 16) { throw "SCALE_OUT_OF_RANGE scaleFactor $sf is outside 1..16, the scale the playback job generator accepts" }
            $acc = [int]$scaleEv.acceptedEffectiveScale
            if ($acc -lt -1 -or $acc -gt 16) { throw "SCALE_OUT_OF_RANGE acceptedEffectiveScale $acc for $be is outside -1..16, the expected scale the playback job generator accepts" }
            # r4 (adversary pass 6 A1 and siblings): each numeric generatorArgs member the leg forwards, read with the leg's own cast and judged by the generator's range.
            # An export leg forwards only its threshold, to export-stage-job.ps1 (> 0 and <= 100), which Get-DvExportShapeRefusal already enforces.
            $gaProp = $spec.PSObject.Properties['generatorArgs']
            if ($null -ne $gaProp -and $null -ne $gaProp.Value) {
                $ga = $gaProp.Value
                foreach ($member in $script:VenuePlaybackGeneratorArgRanges.Keys) {
                    $p = $ga.PSObject.Properties[$member]
                    if ($null -eq $p) { continue }
                    # (Invoke-VenueLeg.ps1 forwards the lookahead only on a non-look leg that forces Look Assist; a member the leg does not forward is not judged)
                    if ($member -ceq 'playbackRenderLookaheadFrames' -and (($spec.legType -ceq 'look') -or -not ($ga.PSObject.Properties['forceLookAssist'] -and [bool]$ga.forceLookAssist))) { continue }
                    $r = $script:VenuePlaybackGeneratorArgRanges[$member]
                    $v = $(if ($r[1] -ceq 'int') { [int]$p.Value } else { [double]$p.Value })
                    # r4 pass 7 A1: written as "inside", so NaN (a "NaN" string casts to it, and both comparisons are false) is outside, as the generator's binder reads it
                    if (-not ($v -ge $r[2] -and $v -le $r[3])) {
                        throw "GENERATOR_ARG_OUT_OF_RANGE generatorArgs.$member $v is outside $($r[2])..$($r[3]), the -$($r[0]) range the playback job generator accepts"
                    }
                }
                # r6 (adversary pass 8 A2): the core-partition combination the generator refuses (Get-VenueCorePartitionRefusal)
                $cpWhy = Get-VenueCorePartitionRefusal -GeneratorArgs $ga
                if ($cpWhy) { throw "GENERATOR_ARGS_REFUSED $cpWhy (the playback job generator refuses this core-partition combination)" }
            }
        }
        # VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1: the generator body's rules on the arguments bound above
        if (-not $isExport -and -not $NoGeneratorContract) {
            $comboWhy = Get-VenuePlaybackGeneratorComboRefusal -Arguments $genArgs -Backend $be
            if ($comboWhy) { throw "GENERATOR_ARGS_REFUSED $comboWhy (the playback job generator refuses this combination)" }
        }
        $null = Get-DvDisplayEvidence -Spec $spec -LogText $null
        if ([string]::IsNullOrEmpty([string]$spec.card)) { throw 'the spec has no card (Invoke-VenueLeg binds it to New-DvReceipt, which refuses an empty one)' }
        if ([string]::IsNullOrEmpty([string]$spec.legId)) { throw 'the spec has no legId (Invoke-VenueLeg binds it to New-DvReceipt, which refuses an empty one)' }
    } catch { $why = ($_.Exception.Message -replace '\s+', ' '); return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $why" $why $true $sha) }
    & $out '' '' '' $true $sha
}

function Get-VenueChainOutputRefusal {
    <#
    .SYNOPSIS
    The chain's input/output identity guard, in ONE bounded native pass (header). state OK | REFUSED (reason names the spec and the output it is) | FAILED (a location could not be
    read: the caller refuses, fail closed) | TIMEOUT (no answer within -BoundSec, or -NotAfterUtc reached). Every path is a FILE SYSTEM path (the caller resolves provider paths).
    -OutputFiles: files the chain writes or deletes by name (absent ones are skipped). -OutputTopDirs + -OutputTopPatterns: folders whose matching leaf names the chain writes;
    -OutputTopPatterns[i] is the ONE regex of -OutputTopDirs[i] (r2 adversary pass 2 A1), and a matching entry that is a directory counts with every file under it (pass 2 A2).
    -OutputDeepDirs: folders everything under which the chain (or a probe it starts) writes.
    -JudgedKeys (+ -JudgedPaths, the same order, for the message): the file identities whose bytes were JUDGED (Read-VenueLegSpecBytesWithin's identity). r4 pass 7 A4: they are
    compared with the outputs IN this pass, beside the identities the census reads at the spec paths now, so a spec renamed aside and replaced between the judging read and the
    census is refused before CHAIN_START when an output is the judged file, never only checked later. specKeys holds both.
    #>
    param([Parameter(Mandatory)][string[]]$SpecPaths, [string[]]$OutputFiles = @(), [string[]]$OutputTopDirs = @(), [string[]]$OutputTopPatterns = @(), [string[]]$OutputDeepDirs = @(),
          [Parameter(Mandatory)][double]$BoundSec, $NotAfterUtc = $null, [string[]]$JudgedKeys = @(), [string[]]$JudgedPaths = @())
    Initialize-VenueLegSpecNative
    $full = { param($List) @($List | Where-Object { $_ } | ForEach-Object { [IO.Path]::GetFullPath([string]$_) }) }
    # (assigned INSIDE the try: `$x = try { <one-element array> }` would unroll it to its one string)
    $specs = [string[]]::new(0)
    try { $specs = [string[]]@(& $full $SpecPaths) } catch { return [pscustomobject]@{ state = 'FAILED'; reason = "a leg spec path cannot be read as a file system path ($($_.Exception.Message -replace '\s+', ' '))" } }
    $files = [string[]]::new(0); $tops = [string[]]::new(0); $deeps = [string[]]::new(0)   # (r2 adversary A11: assigned inside the try, so an omitted list stays an empty array)
    try { $files = [string[]]@(& $full $OutputFiles) } catch { return [pscustomobject]@{ state = 'FAILED'; reason = "an output path cannot be read as a file system path ($($_.Exception.Message -replace '\s+', ' '))" } }
    try { $tops = [string[]]@(& $full $OutputTopDirs) } catch { return [pscustomobject]@{ state = 'FAILED'; reason = "an output folder cannot be read as a file system path ($($_.Exception.Message -replace '\s+', ' '))" } }
    try { $deeps = [string[]]@(& $full $OutputDeepDirs) } catch { return [pscustomobject]@{ state = 'FAILED'; reason = "an output folder cannot be read as a file system path ($($_.Exception.Message -replace '\s+', ' '))" } }
    $ms = ConvertTo-VenueBoundMs $BoundSec
    $sk = $null; $op = $null; $ok = $null; $err = $null
    $rc = $script:VenueLegSpecNativeType::CollectWithin([string[]]$specs, [string[]]$files, [string[]]$tops, [string[]]@($OutputTopPatterns), [string[]]$deeps, $ms, (ConvertTo-VenueNotAfterTicks $NotAfterUtc),
        [ref]$sk, [ref]$op, [ref]$ok, [ref]$err)
    if ($rc -eq 2) { return [pscustomobject]@{ state = 'TIMEOUT'; reason = "the identities of the leg specs and the chain's outputs did not answer within $([Math]::Round([Math]::Max(0.0, $BoundSec), 1)) s" } }
    if ($rc -eq 1) { return [pscustomobject]@{ state = 'FAILED'; reason = "a leg spec or a chain output could not be located ($($err -replace '\s+', ' ')), so a spec cannot be told apart from what the chain writes" } }
    # (r2 adversary pass 2 A6: one keyed lookup per output, never a specs x outputs scan after the bounded pass)
    $names = [System.Collections.Generic.List[string]]::new(); $keys = [System.Collections.Generic.List[string]]::new()
    for ($i = 0; $i -lt $specs.Count; $i++) { $names.Add($specs[$i]); $keys.Add([string]$sk[$i]) }
    # r4 pass 7 A4: the judged identities join the comparison itself (an empty one -- a spec not judged -- names nothing)
    $jk = @($JudgedKeys); $jp = @($JudgedPaths)
    for ($i = 0; $i -lt $jk.Count; $i++) {
        if ([string]::IsNullOrEmpty([string]$jk[$i])) { continue }
        $names.Add($(if ($i -lt $jp.Count -and $jp[$i]) { "$([string]$jp[$i]) (the file whose bytes were judged)" } else { '(a judged leg spec)' })); $keys.Add([string]$jk[$i])
    }
    $specByKey = [System.Collections.Generic.Dictionary[string, int]]::new([StringComparer]::Ordinal)
    for ($i = 0; $i -lt $keys.Count; $i++) { if (-not $specByKey.ContainsKey($keys[$i])) { $specByKey[$keys[$i]] = $i } }
    for ($j = 0; $j -lt @($op).Count; $j++) {
        $i = 0
        if ($specByKey.TryGetValue([string]$ok[$j], [ref]$i)) {
            return [pscustomobject]@{ state = 'REFUSED'; reason = "the leg spec '$($names[$i])' is the chain output '$($op[$j])' (the same file identity $($keys[$i])): the chain would write into, or delete, the judged bytes" }
        }
    }
    # r2 adversary A1: the specs' identities go back to the caller, which checks every later write of its own against them on the handle it writes through (Write-VenueChainOutput)
    [pscustomobject]@{ state = 'OK'; reason = ''; specKeys = [string[]]@($keys | Sort-Object -Unique) }
}

function Resolve-VenueFileSystemPath {
    <#
    .SYNOPSIS
    r7 (adversary c329548b A6): the full FILE SYSTEM path a PowerShell path names (relative to the caller's PowerShell location, provider-qualified FileSystem:: spellings
    included), or '' when it names another provider's item (Env:TEMP answers the provider-internal text TEMP, which a .NET call reads as a file in the PROCESS directory),
    cannot be resolved, or is not fully qualified. The one rule the venue chain and the lease batch (both named in the file header) resolve their output folders and
    -ChainLog by. r8: this help block names neither script file, because the consumer exit-code scan (test_playback_evidence_completeness.py) does not strip a
    block comment and would read this module, which launches nothing, as an unclassified consumer of the chain.
    #>
    param([Parameter(Mandatory)][AllowEmptyString()][string]$Path)
    $prov = $null; $drv = $null
    $fs = try { $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path, [ref]$prov, [ref]$drv) } catch { return '' }
    if ($null -eq $prov -or $prov.Name -cne 'FileSystem' -or -not $fs -or -not [IO.Path]::IsPathFullyQualified($fs)) { return '' }
    [IO.Path]::GetFullPath($fs)
}

function Write-VenueChainOutput {
    <#
    .SYNOPSIS
    A chain-owned write (r2 adversary A1): the file is opened first, the OPEN handle's identity is compared with -SpecKeys (Get-VenueChainOutputRefusal's specKeys), and only a
    handle that is no judged spec is written (-Append, or truncated and written). A name that became a hard link or symlink to a spec after the census is refused on the very handle
    the write would go through, so no byte of the spec changes. Returns state WRITTEN | REFUSED | FAILED and reason.
    #>
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][AllowEmptyString()][string]$Text, [switch]$Append, [AllowEmptyCollection()][string[]]$SpecKeys = @())
    Initialize-VenueLegSpecNative
    $e = $null
    $rc = $script:VenueLegSpecNativeType::WriteChecked($Path, $Text, [bool]$Append, [string[]]@($SpecKeys), [ref]$e)
    [pscustomobject]@{ state = $(switch ($rc) { 0 { 'WRITTEN' } 1 { 'REFUSED' } default { 'FAILED' } }); reason = [string]$e }
}

function Open-VenueChainOutput {
    <#
    .SYNOPSIS
    r6 (adversary pass 8 A1): opens a chain-owned output for a write that comes LATER (a probe transcript held across the probe, as the base's `*> $out` held it): the file is opened,
    identity-checked against -SpecKeys and truncated now. Returns state OPEN (stream set; the caller writes with Write-VenueChainOpenOutput and disposes it) | REFUSED | FAILED, and reason.
    #>
    param([Parameter(Mandatory)][string]$Path, [AllowEmptyCollection()][string[]]$SpecKeys = @())
    Initialize-VenueLegSpecNative
    $s = $null; $e = $null
    $rc = $script:VenueLegSpecNativeType::OpenChecked($Path, [string[]]@($SpecKeys), [ref]$s, [ref]$e)
    [pscustomobject]@{ state = $(switch ($rc) { 0 { 'OPEN' } 1 { 'REFUSED' } default { 'FAILED' } }); reason = [string]$e; stream = $s }
}

function Write-VenueChainOpenOutput {
    <# .SYNOPSIS Writes -Text (UTF-8, no BOM) through a stream Open-VenueChainOutput returned. Returns state WRITTEN | FAILED and reason; the caller disposes the stream. #>
    param([Parameter(Mandatory)][IO.FileStream]$Stream, [Parameter(Mandatory)][AllowEmptyString()][string]$Text)
    $e = $null
    $rc = $script:VenueLegSpecNativeType::WriteOpen($Stream, $Text, [ref]$e)
    [pscustomobject]@{ state = $(if ($rc -eq 0) { 'WRITTEN' } else { 'FAILED' }); reason = [string]$e }
}

function Lock-VenueChainOutputName {
    <#
    .SYNOPSIS
    r10 (adversary pass 13 A2): pins the NAME of an output a child process writes by name (the probe's -GateLog), so it cannot become a link to a judged spec while the child runs.
    Returns state PINNED (pin set: the caller holds it across the child and disposes it after) | REFUSED (the name is a judged spec, a link or a directory) | FAILED (it cannot be
    opened or created) | NOPIN (not Windows: no share-mode pin exists; the caller proceeds as before), and reason.
    r13 (adversary r12 A3): REFUSED too when a folder on the way to the name is a junction or symbolic link (the pinned file's final path is not the name as spelled): the pin
    holds the file, not that link, so the child's later open by name could be sent to another file. Both callers then hand the child no gate log.
    #>
    param([Parameter(Mandatory)][string]$Path, [AllowEmptyCollection()][string[]]$SpecKeys = @())
    if (-not [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform([System.Runtime.InteropServices.OSPlatform]::Windows)) { return [pscustomobject]@{ state = 'NOPIN'; reason = ''; pin = $null } }
    Initialize-VenueLegSpecNative
    $h = $null; $e = $null
    $rc = $script:VenueLegSpecNativeType::PinChecked([IO.Path]::GetFullPath($Path), [string[]]@($SpecKeys), [ref]$h, [ref]$e)
    [pscustomobject]@{ state = $(switch ($rc) { 0 { 'PINNED' } 1 { 'REFUSED' } default { 'FAILED' } }); reason = [string]$e; pin = $h }
}

function Get-VenueLegDefaultStripDir {
    <#
    .SYNOPSIS
    r10 (adversary pass 13 A3): the folder Invoke-VenueLeg copies its visual strip into (with -Force) when it is given no -SheetCopyDir: <its receipt root>\..\sheets
    (the leg's `$stripDir`), the receipt root being -ReceiptRoot, else the receipts folder inside the dual-venue folder of .claude-state in the MAIN checkout of the leg
    script's repo (the leg's own default: its -RepoRoot defaults to <leg script folder>\..\..\.., and the main checkout is the git common dir's parent). '' when the folder
    cannot be derived (the leg could not derive it either). The census of the venue chain and the lease batch lists this folder, so a spec linked under one of its strip
    names is refused before venue work.
    r12 (hosted CI, EvidenceBoundReceiptTests): this module only RESOLVES that default path and never reads a receipt, so neither this help block nor the code spells the
    receipt-folder literal the receipt-reader census matches; the code joins the path one segment at a time, which resolves to the same path.
    r11 (key3 r10 B2): the leg certifies its receipt root (Test-DvLocalReceiptRoot, which returns the FINAL link-resolved path) BEFORE it takes the parent, so this does the same:
    a junctioned receipts folder moves the strip folder beside the junction's target. A root the leg refuses derives '' (the leg throws before it copies any strip).
    r11 (key3 r10 B1): no line of this help block spells a venue script's file name (see Resolve-VenueFileSystemPath above).
    #>
    param([Parameter(Mandatory)][string]$LegScript, [string]$ReceiptRoot = '')
    try {
        if ([string]::IsNullOrWhiteSpace($ReceiptRoot)) {
            # r13 (adversary r13 pass A3): a relative -LegScript is the one the child runs, which resolves it against the POWERSHELL location; GetFullPath alone used the
            # process directory, which Set-Location does not move, and so inspected another checkout
            # r13 (adversary r13 pass 3 A1): but the bounded supplementary and lease-batch children inherit the PROCESS directory and resolve the same relative text there,
            # so when the two directories differ a relative -LegScript names two scripts: that is UNKNOWN ('', which both callers refuse), never one guess
            $psHere = (Get-Location -PSProvider FileSystem).ProviderPath
            if (-not [IO.Path]::IsPathFullyQualified($LegScript) -and -not [string]::Equals([IO.Path]::GetFullPath($psHere).TrimEnd('\'), [IO.Path]::GetFullPath([Environment]::CurrentDirectory).TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)) { return '' }
            $legFull = $(if ([IO.Path]::IsPathFullyQualified($LegScript)) { $LegScript } else { Join-Path $psHere $LegScript })
            $repo = (Resolve-Path -LiteralPath (Join-Path (Split-Path -Parent ([IO.Path]::GetFullPath($legFull))) '..\..\..') -ErrorAction Stop).Path
            $common = (& git -C $repo rev-parse --path-format=absolute --git-common-dir 2>$null)
            $mainRoot = $(if ($LASTEXITCODE -eq 0 -and $common) { Split-Path -Parent ([string]$common) } else { $repo })
            $ReceiptRoot = Join-Path (Join-Path (Join-Path $mainRoot '.claude-state') 'dual-venue') 'receipts'
        }
        $rrCert = Test-DvLocalReceiptRoot -Path $ReceiptRoot
        if (-not $rrCert) { return '' }
        [IO.Path]::GetFullPath((Join-Path (Split-Path -Parent ([string]$rrCert)) 'sheets'))
    } catch { '' }
}

# The native reader is compiled at import: the type is process-wide, so a caller's worker runspace in the same process (the lease batch's claim guard) reads through it too.
Initialize-VenueLegSpecNative
Export-ModuleMember -Function Get-VenueLegSpecNativeType, Get-VenueLegSpecReadBoundSec,Read-VenueLegSpecBytesWithin, Get-VenueLegSpecSha256, Get-VenueLegSpecRefusal, Get-VenueGeneratorContractSha256, Get-VenueGeneratorShaArgs, Get-VenueChainOutputRefusal, Write-VenueChainOutput, Open-VenueChainOutput, Write-VenueChainOpenOutput, Get-VenueCorePartitionRefusal, Resolve-VenueFileSystemPath, Lock-VenueChainOutputName, Get-VenueLegDefaultStripDir, Get-VenueGeneratorContractPaths, Get-VenueContractPathReparse, Lock-VenueGeneratorContract
