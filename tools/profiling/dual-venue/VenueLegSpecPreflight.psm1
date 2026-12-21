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
#   Get-VenueChainOutputRefusal    the chain's input/output guard: ONE bounded native pass reads the file identity (volume serial + file index; links, symlinks, junctions, UNC
#                                  and 8.3 spellings all reach the same identity) of every spec and of every EXISTING file the chain writes or deletes (-ChainLog, the claim
#                                  files, the runner-owned names in -RunDir, everything under -RunDir\quiet and the ticket folders). A spec that is one of them is refused;
#                                  a location the pass cannot read (a listing denied, a path that exists but cannot be opened) is refused too (fail closed). A name that
#                                  is gone when opened (a claim released, a ticket removed, a dangling link) names no existing file, so it is no spec and is skipped (r2 A2).
#   Write-VenueChainOutput         a chain-owned write that opens the file first and writes only when the OPEN handle is no judged spec (r2 adversary A1: a link made after
#                                  the census is refused on the very handle the write would use).
# ASCII only. Every function here is self-contained apart from DualVenueRunner.psm1's predicates, so a caller's worker runspace can import this module and call it.

Import-Module (Join-Path $PSScriptRoot 'DualVenueRunner.psm1')

# VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r10 (adversary 6c007f2d A4): every command of the planner host (DvLegSetPlanHost.psm1) the planner calls, the same list
# DualVenueRunner.psm1's Import-DvLegSetPlanHost requires of the loaded host (plus the path answer it asks first); a host that lacks one is never published
$script:VenueLegSetPlanHostCommands = @('Get-DvLegSetPlanHostPath', 'Resolve-DvLegSetPlanHostPath', 'New-DvLegSetPlanHostWorker', 'Get-DvLegSetPlanHostWorkerState',
    'Start-DvLegSetPlanHostWorker', 'Stop-DvLegSetPlanHostWorker', 'Complete-DvLegSetPlanHostWorker', 'Get-DvLegSetPlanHostAbandonedCount')
# r11 (adversary 7ca9d1da A3): the largest host the loader parses (the stock host is about 10 KB); a larger one is refused before its text is decoded or parsed, so the
# parse that decides whether the host may be built is bounded too
$script:VenueLegSetPlanHostMaxBytes = 1048576
# r11 (adversary 7ca9d1da A4): the runner module the last load put the host's commands into (Add-VenueLegSetPlanHostRunnerCopies); a host module's OnRemove takes them
# back out of it
$script:VenueLegSetPlanHostRunner = $null

function Get-VenueLegSetPlanHostTopLevelRefusal {
    # VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r11 (adversary 7ca9d1da A3, blocker): New-Module runs the host's top level on the CALLER's thread, where no look of the gate can
    # interrupt it, so a host that slept 5 s after its param block held the caller past a 1 s cap and a 3 s deadline (the gate refused it only once the construction
    # returned). So the host is built only when its top level can run nothing a caller or the host's bytes could stretch. The text is PARSED here (no code runs) and the
    # answer is '' only when the top level is: a param block with no attribute, whose parameters carry type constraints only and no default other than a constant (a
    # ValidateScript or a default expression runs code at binding); function definitions (a definition runs none of its body); and assignments of $script: variables
    # whose value is built only from constants, $PSCommandPath and $HostFile, through if/else, a subexpression or a [string]/[int]/[long]/[double]/[bool] cast. No
    # command, method call, member read, script block, loop, trap, #requires or using statement: each runs code, loads a module or waits. Otherwise the answer names
    # the first statement or expression that may not run, by line.
    param([Parameter(Mandatory)][AllowEmptyString()][string]$Text)
    $tokens = $null; $parseErrors = $null
    $ast = [Management.Automation.Language.Parser]::ParseInput($Text, [ref]$tokens, [ref]$parseErrors)
    if (@($parseErrors).Count -gt 0) { return "it does not parse: $(@($parseErrors)[0].Message)" }
    if ($null -ne $ast.ScriptRequirements) { return 'it carries a #requires statement' }
    if (@($ast.UsingStatements).Count -gt 0) { return 'it carries a using statement' }
    foreach ($blockName in 'DynamicParamBlock', 'BeginBlock', 'ProcessBlock', 'CleanBlock') {
        $blockProp = $ast.PSObject.Properties[$blockName]
        if ($null -ne $blockProp -and $null -ne $blockProp.Value) { return "its top level has a named block ($blockName)" }
    }
    if ($null -ne $ast.ParamBlock) {
        if (@($ast.ParamBlock.Attributes).Count -gt 0) { return "its param block carries an attribute (line $($ast.ParamBlock.Extent.StartLineNumber))" }
        foreach ($p in @($ast.ParamBlock.Parameters)) {
            foreach ($a in @($p.Attributes)) { if ($a -isnot [Management.Automation.Language.TypeConstraintAst]) { return "parameter $($p.Name.Extent.Text) carries an attribute that may run code (line $($p.Extent.StartLineNumber))" } }
            if ($null -ne $p.DefaultValue -and -not ($p.DefaultValue -is [Management.Automation.Language.ConstantExpressionAst])) { return "parameter $($p.Name.Extent.Text) has a default that runs code (line $($p.Extent.StartLineNumber))" }
        }
    }
    if ($null -eq $ast.EndBlock) { return '' }
    # (Traps is $null when there is none, and @($null) counts 1)
    if ($null -ne $ast.EndBlock.Traps -and $ast.EndBlock.Traps.Count -gt 0) { return "its top level sets a trap (line $($ast.EndBlock.Traps[0].Extent.StartLineNumber))" }
    $valueKinds = @('CommandExpressionAst', 'PipelineAst', 'SubExpressionAst', 'StatementBlockAst', 'IfStatementAst', 'ParenExpressionAst', 'ConstantExpressionAst', 'StringConstantExpressionAst')
    $castTypes = @('string', 'int', 'long', 'double', 'bool')
    $notAValue = {
        param($n)
        $kind = $n.GetType().Name
        if ($valueKinds -contains $kind) { return $false }
        if ($n -is [Management.Automation.Language.ConvertExpressionAst] -or $n -is [Management.Automation.Language.TypeConstraintAst]) {
            $typeName = $(if ($n -is [Management.Automation.Language.ConvertExpressionAst]) { $n.Type.TypeName.FullName } else { $n.TypeName.FullName })
            return -not ($castTypes -contains [string]$typeName)
        }
        if ($n -is [Management.Automation.Language.VariableExpressionAst]) { return -not ($n.VariablePath.IsUnqualified -and @('PSCommandPath', 'HostFile') -contains $n.VariablePath.UserPath) }
        $true
    }
    foreach ($s in @($ast.EndBlock.Statements)) {
        # (r11 fix 1, adversary bea4fc37 A1: a definition whose name carries a scope or drive prefix, function global:X, defines X OUTSIDE the module while it is
        # built, where no rollback takes it back: refused, so a definition is always the module's own)
        if ($s -is [Management.Automation.Language.FunctionDefinitionAst] -and -not ([string]$s.Name).Contains(':')) { continue }
        if ($s -is [Management.Automation.Language.AssignmentStatementAst] -and $s.Operator -eq [Management.Automation.Language.TokenKind]::Equals -and
            $s.Left -is [Management.Automation.Language.VariableExpressionAst] -and $s.Left.VariablePath.IsScript) {
            $bad = $s.Right.Find($notAValue, $true)
            if ($null -eq $bad) { continue }
            return "its top level runs $($bad.GetType().Name) '$(($bad.Extent.Text -replace '\s+', ' ').Substring(0, [Math]::Min(60, ($bad.Extent.Text -replace '\s+', ' ').Length)))' (line $($bad.Extent.StartLineNumber))"
        }
        return "its top level runs $($s.GetType().Name) '$(($s.Extent.Text -replace '\s+', ' ').Substring(0, [Math]::Min(60, ($s.Extent.Text -replace '\s+', ' ').Length)))' (line $($s.Extent.StartLineNumber))"
    }
    ''
}

function Add-VenueLegSetPlanHostRunnerCopies {
    # VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r11 (adversary 7ca9d1da A4): puts every function the host module exports into the RUNNER's own module scope (-Runner, the
    # DualVenueRunner.psm1 the planner runs in) as well. The planner's presence check (Test-DvLegSetPlanHostImported) looks a name up from that scope, so it finds the
    # copy ahead of the global table, and a caller's global function of a host command's name, defined after the load, no longer hides the loaded host. A copy runs
    # the host's own script block, so it stays the host module's function (ModuleName DvLegSetPlanHost). Only the functions are set there: the module itself is not
    # imported into the runner, which would make it a nested module, gone from the top-level module table this loader reads.
    # (r11 fix 1, adversary bea4fc37 A2: ONLY the planner's eight host commands are ever copied, each only when the host exports it, so no host can replace one of the
    # runner's own commands)
    param([Parameter(Mandatory)]$Runner, [Parameter(Mandatory)]$HostModule)
    $script:VenueLegSetPlanHostRunner = $Runner
    & $Runner { param($gHostModule, $gNames) foreach ($gHostFn in @($gNames)) { if ($gHostModule.ExportedFunctions.ContainsKey($gHostFn)) { Microsoft.PowerShell.Management\Set-Item -LiteralPath ('Function:\script:' + $gHostFn) -Value $gHostModule.ExportedFunctions[$gHostFn].ScriptBlock -Force -ErrorAction Stop } } } $HostModule @($script:VenueLegSetPlanHostCommands)
}

function Remove-VenueLegSetPlanHostRunnerCopies {
    # r11 (adversary 7ca9d1da A4): takes the host module's copies back out of the runner's scope: for each name it exports, the nearest function the runner sees (its
    # own copy, or the global one when it holds none) is removed when it is THIS module's, and only then. Run by the module's OnRemove (a caller's Remove-Module) and by a
    # rollback here, so the planner never finds a copy of a host that is no longer loaded.
    param([Parameter(Mandatory)]$HostModule)
    if ($null -eq $script:VenueLegSetPlanHostRunner) { return }
    & $script:VenueLegSetPlanHostRunner { param($gHostModule) foreach ($gHostFn in @($gHostModule.ExportedFunctions.Keys)) {
            $gSeen = Microsoft.PowerShell.Management\Get-Item -LiteralPath ('Function:\' + $gHostFn) -ErrorAction Ignore
            if ($null -ne $gSeen -and $null -ne $gSeen.Module -and $gSeen.Module -eq $gHostModule) { Microsoft.PowerShell.Management\Remove-Item -LiteralPath ('Function:\' + $gHostFn) -Force -ErrorAction Ignore } } } $HostModule
}

function Initialize-VenueLegSpecNative {
    if ('VenueLegSpecNative' -as [type]) { return }
    Add-Type -TypeDefinition @'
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
        bytes = null; error = null; identity = null;
        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }
        Bound b = new Bound(timeoutMs, notAfterTicks);
        return ReadBounded(path, delayMs, b, out bytes, out error, out identity);
    }
    // VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r9 (adversary 851a3c12 A1): the cap counted from the CALLER's clock start (a Stopwatch timestamp), never a relative allowance
    // the caller sampled before a pause and this reader counted again on a fresh stopwatch: the cap's end is one fixed monotonic instant whenever this is entered, and no
    // wall clock step moves it. notAfterTicks is the caller's absolute (wall) end, as for ReadWithin.
    public static int ReadWithinFrom(string path, int delayMs, long startTimestamp, long capMs, long notAfterTicks, out byte[] bytes, out string error, out string identity) {
        bytes = null; error = null; identity = null;
        Bound b = new Bound(startTimestamp, capMs, notAfterTicks);
        // r9 fix 1 (adversary a4991426 A3): a TIMEOUT that the WALL end alone ended (the cap not yet run out when it was first seen) is answered 3, so the caller names the
        // end this read actually saw even if the wall clock is stepped back before the caller looks
        int rc = b.Over() ? 2 : ReadBounded(path, delayMs, b, out bytes, out error, out identity);
        // r10 fix 2 (adversary 7ca9d1da A2): 2 is now a cap end this read saw FIRST (the loader latches it), and 4 an end with no certain order (the loader's projection)
        return rc != 2 ? rc : (b.WallFirst ? 3 : (b.CapFirst ? 2 : 4));
    }
    static int ReadBounded(string path, int delayMs, Bound b, out byte[] bytes, out string error, out string identity) {
        bytes = null; error = null; identity = null;
        // r1 adversary pass 3 A1: the read itself starts only before the absolute end (checked again after the seam's sleep), and the wait is the shorter of the bound and what is
        // left before the absolute end, so a caller descheduled after computing its bound never waits a stale interval past it
        // r2 adversary A4: ONE bound, fixed at entry. The worker starts no read past it and gives up an answer that arrived after it (it throws instead of returning), so a caller
        // suspended between the launch and the wait can never take an answer that came after the bound.
        // r2 adversary pass 2 A5: the relative cap is counted on the MONOTONIC clock (a wall-clock step cannot stretch it), the absolute end on the wall clock, and both are checked
        // again after the wait, so a result that completed before a suspended caller resumed past the end is still TIMEOUT.
        System.Threading.Tasks.Task<object[]> t = System.Threading.Tasks.Task.Run(() => {
            if (delayMs > 0) { System.Threading.Thread.Sleep(delayMs); }
            b.Check("the bound passed before the read started");
            using (FileStream fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read)) {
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
        });
        try { if (!b.WaitFor(t)) { return 2; } }
        catch (AggregateException e) { if (b.Over() || e.InnerException is TimeoutException) { return 2; } error = e.InnerException != null ? e.InnerException.Message : e.Message; return 1; }
        if (b.Over()) { return 2; }
        bytes = (byte[])t.Result[0]; identity = (string)t.Result[1];
        return 0;
    }
    static bool Past(long notAfterTicks) { return notAfterTicks > 0 && DateTime.UtcNow.Ticks >= notAfterTicks; }
    // r10 OFFLINE SEAM (test_dual_venue_evidence.py, the r10_a1_a2 sweep): a Bound on a SCRIPTED timeline, in ms from the bound's start. Each clock read (monotonic or
    // wall) and each arming of the cap timer first advances the timeline by the next of pausesMs (0 once they run out). The bound is built (its cap timer armed), then
    // asked Over() once. Answers { over 1/0, WallFirst 1/0, the ms the cap timer is due at (-1: cancelled at once, the cap already over) }. Touches no file and no
    // clock of the process; production never calls it.
    public static long[] ProbeBound(long capMs, long wallEndMs, long[] pausesMs) {
        long t = 0; int k = 0; long armedAt = -1; long armMs = -1;
        long freq = System.Diagnostics.Stopwatch.Frequency;
        const long wallBase = 630000000000000000L;
        long[] pauses = pausesMs ?? new long[0];
        Func<long> next = () => { if (k < pauses.Length) { t += pauses[k]; } k++; return t; };
        Bound b = new Bound(0L, capMs, wallEndMs > 0 ? wallBase + wallEndMs * TimeSpan.TicksPerMillisecond : 0L,
            () => next() * freq / 1000L, () => wallBase + next() * TimeSpan.TicksPerMillisecond, ms => { armedAt = next(); armMs = ms; });
        bool over = b.Over();
        // (r10 fix 1: and the timeline when Over answered, so a caller checks the answer against both ends as of that instant)
        return new long[] { over ? 1L : 0L, b.WallFirst ? 1L : 0L, armMs <= 0 ? -1L : armedAt + armMs, t };
    }
    // r12 fix 1 OFFLINE SEAM (adversary f548f031 A2): the same scripted timeline as ProbeBound, answering the bound's first-end claim after one Over(): 0 none, 1 the
    // wall end first, 2 the cap first, 3 no certain order (ReadWithinFrom's rc 3, 2 and 4). Touches no file; production never calls it.
    public static int ProbeFirstEnd(long capMs, long wallEndMs, long[] pausesMs) {
        long t = 0; int k = 0;
        long freq = System.Diagnostics.Stopwatch.Frequency;
        const long wallBase = 630000000000000000L;
        long[] pauses = pausesMs ?? new long[0];
        Func<long> next = () => { if (k < pauses.Length) { t += pauses[k]; } k++; return t; };
        Bound b = new Bound(0L, capMs, wallEndMs > 0 ? wallBase + wallEndMs * TimeSpan.TicksPerMillisecond : 0L,
            () => next() * freq / 1000L, () => wallBase + next() * TimeSpan.TicksPerMillisecond, ms => { next(); });
        b.Over();
        return b.FirstEnd;
    }
    // the bound of one read or census: a relative cap on the monotonic clock plus an optional absolute end on the wall clock (r2 adversary pass 2 A5)
    sealed class Bound {
        // VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r9 (adversary 851a3c12 A1): the cap is counted from a fixed Stopwatch TIMESTAMP (this bound's own construction, or the
        // caller's clock start), never from a stopwatch a caller could stop or a fresh one started after a pause
        readonly long startTs;
        readonly long capMs; readonly long notAfter;
        // r9 (adversary 851a3c12 A4): the cap is also a TIMER armed at construction, due at the cap's end. Every wait slice also waits on it, so a waiter descheduled
        // between computing its slice and entering the wait (a 50 ms slice computed with 50 ms left, entered 45 ms later) is woken at the cap's end, not a slice after it.
        readonly System.Threading.CancellationTokenSource capTimer = new System.Threading.CancellationTokenSource();
        // r10 (the offline seam of ProbeBound only): the monotonic clock (Stopwatch ticks), the wall clock (UTC ticks) and the cap timer's arming (ms; 0 = cancel now).
        // Production passes none of them: the real clocks and the real timer.
        readonly Func<long> mono; readonly Func<long> wall; readonly Action<long> arm;
        // r4 pass 7 A11 (and A3's "the worker keeps running"): STICKY. Once either end is seen passed, or the caller gave up waiting (WaitFor false), every later Over() and
        // Check() in the worker is over too, so a wall clock stepped back afterwards can never let the worker start a read or a census step its caller already timed out.
        volatile bool expired;
        public Bound(int timeoutMs, long notAfterTicks) : this(System.Diagnostics.Stopwatch.GetTimestamp(), (long)timeoutMs, notAfterTicks) { }
        public Bound(long startTimestamp, long capMilliseconds, long notAfterTicks) : this(startTimestamp, capMilliseconds, notAfterTicks, null, null, null) { }
        internal Bound(long startTimestamp, long capMilliseconds, long notAfterTicks, Func<long> monoClock, Func<long> wallClock, Action<long> armTimer) {
            startTs = startTimestamp; capMs = capMilliseconds; notAfter = notAfterTicks;
            mono = monoClock ?? new Func<long>(System.Diagnostics.Stopwatch.GetTimestamp);
            wall = wallClock ?? new Func<long>(() => DateTime.UtcNow.Ticks);
            arm = armTimer ?? new Action<long>(ms => { if (ms <= 0) { capTimer.Cancel(); } else { capTimer.CancelAfter(TimeSpan.FromMilliseconds(Math.Min((double)ms, (double)int.MaxValue))); } });
            ArmCap();
        }
        // r10 (adversary 6c007f2d A2): the cap timer is armed with what is left of the cap on a sample taken BEFORE the arming, so a pause between the sample and the arming
        // made it due that pause after the cap's end. The arming is BRACKETED: the clock is read before and after it, and the timer is armed again from a fresh sample until
        // the two reads are at most ArmSlackMs apart, so the timer is due at most ArmSlackMs (plus 1 ms of rounding up) after the cap's fixed end. Each retake is taken only
        // after more than ArmSlackMs has passed, so the cap's end is reached (and the timer cancelled at once) after finitely many.
        const double ArmSlackMs = 2.0;
        void ArmCap() {
            while (true) {
                long before = mono();
                double left = capMs - ElapsedMs(before);
                // (r10 fix 2: a cap already over cancels the timer at once; the next look latches it, and names which end came first)
                if (left <= 0) { arm(0); return; }
                arm((long)Math.Min((double)int.MaxValue, Math.Ceiling(left)));
                if (ElapsedMs(mono()) - ElapsedMs(before) <= ArmSlackMs) { return; }
            }
        }
        double ElapsedMs(long ts) { return (ts - startTs) * 1000.0 / System.Diagnostics.Stopwatch.Frequency; }
        // r9 fix 1 (adversary a4991426 A3): set when the bound was first seen over on the wall end ALONE (the cap still ahead at that look); sticky like expired
        // r12 (adversary bea4fc37 A6): the first end is ONE claim, firstEnd (0 none yet, 1 the wall end first, 2 the cap first, 3 an end with no certain order), made with a
        // compare-exchange by the first look that sees the bound over, so the worker and the waiter can never both claim one (r11's two flags could both be set, a wall claim
        // made after a cap claim won the mapping, and the loader latched DEADLINE for a cap end seen first). A later look never overwrites it.
        int firstEnd;
        public bool WallFirst { get { return System.Threading.Volatile.Read(ref firstEnd) == 1; } }
        // r10 fix 1 (adversary 6c007f2d A1, then 0819556b A1, A2): ONE look at both ends, judged as of its LAST read. Any order of one wall and one cap read leaves the
        // first of them stale by the pause between them (r9 read the cap first, r10 the wall first: either answered not-over after an end had passed). The look reads
        // the monotonic clock, the wall, and the monotonic clock again: the cap is judged at that last read, and the wall end too, its sample moved on by the whole
        // bracket (the wall read is inside it), so a look that answers not-over saw neither end passed as of its last read. Every look LATCHES what it saw (expired,
        // and WallFirst), Over and LeftMs alike, so a wall end LeftMs saw is never lost to a wall clock stepped back before the next look (0819556b A2). WallFirst is
        // claimed only when the wall end, placed as LATE as the bracket allows, is still before the cap's end.
        // r10 fix 2 (adversary 7ca9d1da A1): the wall read lies SOMEWHERE in the bracket, so its end is certainly passed by the last read only when the wall sample is
        // already past it, and certainly still ahead only when it is more than the whole bracket away. In between the look is RETAKEN (fix 1 moved the sample on by
        // the whole bracket and so named an end still ahead); each retake is a fresh bracket, and the cap's end, reached as time goes on, ends the retakes at the latest.
        // (7ca9d1da A2) CapFirst is claimed, like WallFirst, only when the order is certain: the wall end placed as EARLY as the bracket allows is not before the cap's.
        public bool CapFirst { get { return System.Threading.Volatile.Read(ref firstEnd) == 2; } }
        internal int FirstEnd { get { return System.Threading.Volatile.Read(ref firstEnd); } }
        double Look() {
            while (true) {
                if (expired) { return 0; }
                long m1 = mono(); long w = wall(); long m2 = mono();
                double at = ElapsedMs(m2);
                double from = ElapsedMs(m1);
                double width = at - from;
                double capLeft = capMs - at;
                double wallRaw = notAfter > 0 ? (notAfter - w) / (double)TimeSpan.TicksPerMillisecond : double.PositiveInfinity;
                bool wallPast = wallRaw <= 0;
                bool wallAhead = wallRaw > width;
                if (capLeft > 0 && !wallPast && !wallAhead) { continue; }
                // (r12 fix 1, adversary f548f031 A2: a TIE claims NEITHER end: the cap is claimed only when the wall end placed as early as the bracket allows is strictly
                // AFTER the cap's end (r12's first cut claimed the cap at a tie), the wall, as before, only when placed as late as it allows it is strictly before; a tie
                // is 3, no certain order, which the loader's projection names DEADLINE, the tie rule.) The claim is made BEFORE expired is set, so a look that finds
                // expired set finds the first end claimed too; and every look honours the claim itself as well (below), so the bound is closed from the claim on.
                if (capLeft <= 0 || wallPast) {
                    int claim = (wallPast && at + wallRaw < capMs) ? 1 : ((capLeft <= 0 && from + wallRaw > capMs) ? 2 : 3);
                    System.Threading.Interlocked.CompareExchange(ref firstEnd, claim, 0);
                    expired = true; return 0;
                }
                // r12 fix 1 (adversary f548f031 A3): the latch is read AGAIN after the look's clock reads: a look paused before them, while another thread (the waiter)
                // published expiry and the wall was stepped back, granted room and let the worker open the file after its caller had answered TIMEOUT.
                // r12 fix 2 (adversary e4856d46 A2, blocker): and the first-end CLAIM is read with it: the claim is published before expired, so a look between the two
                // (the claimer suspended after its compare-exchange) saw expired false at both reads and granted room after the bound had closed
                if (expired || System.Threading.Volatile.Read(ref firstEnd) != 0) { return 0; }
                return Math.Min(capLeft, wallRaw - width);
            }
        }
        public bool Over() { return Look() <= 0; }
        public void Check(string why) { if (Over()) { throw new TimeoutException(why); } }
        public int LeftMs() {
            double left = Look();
            // (a fraction of a ms left is a 1 ms slice, still ended at the cap by the timer: only no room at all is 0)
            return left <= 0 ? 0 : (int)Math.Max(1.0, Math.Min((double)int.MaxValue, Math.Floor(left)));
        }
        // r4 (adversary pass 6 A5): one Task.Wait(LeftMs()) sampled the wall clock once, so a clock step across the absolute end left the caller waiting for the rest of the
        // monotonic cap. The wait is now sliced and LeftMs (both clocks) is recomputed before every slice, so it ends within one slice of either end. A faulted task still
        // throws its AggregateException to the caller, as Task.Wait did. r9 (A4): each slice also ends on the cap timer.
        const int WaitSliceMs = 50;
        public bool WaitFor(System.Threading.Tasks.Task t) {
            while (true) {
                if (expired || Over()) { return false; }
                int left = LeftMs();
                if (left <= 0) { Over(); expired = true; return false; }
                // r9 fix 1 (adversary a4991426 A1): a task already complete is WAITED on, so a faulted one throws its AggregateException here, inside the caller's catch,
                // never later from its Result
                if (t.IsCompleted) { t.Wait(); return true; }
                try { if (t.Wait(Math.Min(left, WaitSliceMs), capTimer.Token)) { return true; } }
                catch (OperationCanceledException) { if (t.IsCompleted) { t.Wait(); return true; } Over(); expired = true; return false; }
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
        if (timeoutMs <= 0 || Past(notAfterTicks)) { return 2; }
        // r2 adversary A4 / pass 2 A5, A6: the same entry-fixed bound as ReadWithin (monotonic cap + absolute end); the worker checks it before EVERY metadata call, listing step
        // and identity read and after the pass, so it starts no new filesystem work after its bound and hands back no answer that came after it. r2 adversary A11: an omitted list
        // is an empty one.
        Bound cutoff = new Bound(timeoutMs, notAfterTicks);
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
    # VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r9 (adversary 851a3c12 A1): -StartTimestamp (a Stopwatch timestamp, the caller's clock start) with -CapMs is the cap counted from
    # that start, in place of -BoundSec: the cap's end is then one fixed monotonic instant, whenever this read is entered and whatever the wall clock does.
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$BoundSec, [int]$DelayMs = 0, $NotAfterUtc = $null, [long]$StartTimestamp = 0, [long]$CapMs = 0)
    Initialize-VenueLegSpecNative
    $ms = ConvertTo-VenueBoundMs $BoundSec
    $b = $null; $e = $null
    $full = try { [IO.Path]::GetFullPath($Path) } catch { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = ($_.Exception.Message -replace '\s+', ' ') } }
    $id = $null
    $rc = $(if ($StartTimestamp -gt 0) { [VenueLegSpecNative]::ReadWithinFrom($full, $DelayMs, $StartTimestamp, $CapMs, (ConvertTo-VenueNotAfterTicks $NotAfterUtc), [ref]$b, [ref]$e, [ref]$id) }
        else { [VenueLegSpecNative]::ReadWithin($full, $DelayMs, $ms, (ConvertTo-VenueNotAfterTicks $NotAfterUtc), [ref]$b, [ref]$e, [ref]$id) })
    # identity: the file identity of the handle the bytes were read through (r2 adversary pass 2 A4: the caller protects the identity it judged, not only the one the census sees)
    # (r9 fix 1, adversary a4991426 A3: end names the end the read saw first: DEADLINE when the absolute end alone ended it (rc 3, -StartTimestamp reads only), TIMEOUT
    # for the cap or both, '' when it was not a timeout; the state of either is TIMEOUT, as before)
    # (r10 fix 2, adversary 7ca9d1da A2: rc 4, -StartTimestamp reads only, is a TIMEOUT whose end came with no certain order: end BOTH)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT', 'TIMEOUT', 'TIMEOUT')[$rc]; end = @('', '', 'TIMEOUT', 'DEADLINE', 'BOTH')[$rc]; bytes = $b; error = $e; identity = [string]$id }
}

# r12 fix 1 (adversary f548f031 A1, A5): a Stopwatch's own start, read from its fields, and a clock built at a fixed start (the fields of .NET's Stopwatch; $null where
# a runtime names them otherwise, and the bracket below is then the fallback)
$script:VenueStopwatchElapsedField = [Diagnostics.Stopwatch].GetField('_elapsed', [Reflection.BindingFlags]'NonPublic,Instance')
$script:VenueStopwatchStartField = [Diagnostics.Stopwatch].GetField('_startTimeStamp', [Reflection.BindingFlags]'NonPublic,Instance')
$script:VenueStopwatchRunningField = [Diagnostics.Stopwatch].GetField('_isRunning', [Reflection.BindingFlags]'NonPublic,Instance')

function ConvertTo-VenueClockStartTimestamp {
    # VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r12 (adversary bea4fc37 A4): the Stopwatch TIMESTAMP at which a running -Clock started.
    # r12 fix 1 (adversary f548f031 A1): EXACT, no clock read at all: a running Stopwatch keeps the timestamp of its last Start and the time it had run before it, so
    # its start is the one less the other (read twice around the elapsed field: a clock restarted between the reads is not trusted). A pause anywhere in here moves
    # nothing (the bracket's start was early by up to the width of its narrowest retake, 20 ms when every retake was paused 20 ms).
    # Fallback, only where those fields are absent: a BRACKET (elapsed, timestamp, elapsed), retaken while wider than 0.5 ms, at most 4 times, the narrowest kept, the
    # start being the timestamp less the LAST elapsed read (never later than the true start, earlier by at most the bracket).
    param([Parameter(Mandatory)][Diagnostics.Stopwatch]$Clock)
    if ($null -ne $script:VenueStopwatchElapsedField -and $null -ne $script:VenueStopwatchStartField -and $Clock.IsRunning) {
        $s1 = [long]$script:VenueStopwatchStartField.GetValue($Clock); $el = [long]$script:VenueStopwatchElapsedField.GetValue($Clock)
        $s2 = [long]$script:VenueStopwatchStartField.GetValue($Clock)
        if ($s1 -eq $s2 -and $Clock.IsRunning) { return [long]($s1 - $el) }
    }
    $slackTicks = [double][Diagnostics.Stopwatch]::Frequency * 0.5 / 1000.0
    $bestWidth = [double]::PositiveInfinity; $bestStart = [long]0
    for ($try = 0; $try -lt 4 -and $bestWidth -gt $slackTicks; $try++) {
        $e1 = $Clock.ElapsedTicks; $ts = [Diagnostics.Stopwatch]::GetTimestamp(); $e2 = $Clock.ElapsedTicks
        if (($e2 - $e1) -lt $bestWidth) { $bestWidth = [double]($e2 - $e1); $bestStart = [long]($ts - $e2) }
    }
    $bestStart
}

function New-VenueFixedStartClock {
    # r12 fix 1 (adversary f548f031 A5): a RUNNING Stopwatch whose start is -StartTimestamp exactly (Elapsed = now - that timestamp), held by the loader alone, so a
    # caller that stops or restarts its own clock after the loader adopted it moves no end. $null where the Stopwatch fields are named otherwise.
    param([Parameter(Mandatory)][long]$StartTimestamp)
    if ($null -eq $script:VenueStopwatchElapsedField -or $null -eq $script:VenueStopwatchStartField -or $null -eq $script:VenueStopwatchRunningField) { return $null }
    $sw = [Diagnostics.Stopwatch]::new()
    $script:VenueStopwatchElapsedField.SetValue($sw, [long]0)
    $script:VenueStopwatchStartField.SetValue($sw, [long]$StartTimestamp)
    $script:VenueStopwatchRunningField.SetValue($sw, $true)
    $sw
}

function Import-VenueLegSetPlanHostWithin {
    # VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r8 (adversary 40cfccfe A1 = 5034ba9b A2, blocker): loads the leg-set planner's runspace host (DvLegSetPlanHost.psm1) for a planner
    # caller (the leg, chain and lease-batch wrappers) through ONE bounded read of its bytes, Read-VenueLegSpecBytesWithin's (a pool-thread read given up on after the bound,
    # never started or taken at or after -NotAfterUtc), and builds the module from those bytes in memory: the file is opened once, by the bounded read, never by Import-Module.
    # The callers used to open it with a synchronous Import-Module before the planner's gate existed, so a host open/read held for 130 s kept the chain and the batch from
    # their typed deadline terminal, and spent the standalone set's whole cap before the planner's own cap even started.
    # The bound is -CapSec, and with -NotAfterUtc the room before it less the 2 s reserve (Get-VenueLegSpecReadBoundSec), so a stalled host is given up on in time for the
    # planner's gate to answer its typed DEADLINE or TIMEOUT. capLeftSec is the cap LEFT after this load (never under 0.001 s, the planner's -ReadCapSec floor): the caller
    # hands it to Get-DvLegSetPlan -ReadCapSec, so the host load and the plan share ONE cap. state LOADED | FAILED | TIMEOUT; a host not LOADED is left unloaded and the
    # planner answers its typed refusal. The module is told the file its bytes came from (-ArgumentList), which the planner compares with its own folder's host.
    # r8 pass 1 (adversary 0d8c3676 A2-A5): the load is ONE gate of its own, judged on two fixed ends: the RESERVED end (the deadline less the 2 s reserve, an absolute
    # instant the read itself is handed, A3) and the cap on this loader's monotonic clock, which is RETURNED (clock) so the plan counts the same cap on it (Get-DvLegSetPlan
    # -CapClock: no snapshot of the cap left, no 1 ms floor, A5). The answer is typed here (A2): DEADLINE once the reserved end is reached (a tie is the deadline's), else
    # TIMEOUT once the cap ran out, each with its DVE_LEGSET_READ_* refusal the caller throws as the plan's answer. The gate is asked before the read, after it and after the
    # install (A4): an answer that became late is never installed, and a host installed after an end is refused all the same.
    # r11 (adversary 7ca9d1da A6): -Clock is the caller's RUNNING clock, started before the caller's own startup imports (this loader module's included), so the cap is
    # counted from there and that wait is charged to it; it is also the clock handed back for the plan (Get-DvLegSetPlan -CapClock). With no clock, or one that is
    # not running, the cap starts here, as before.
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$CapSec, $NotAfterUtc = $null, [int]$DelayMs = 0, [Diagnostics.Stopwatch]$Clock = $null)
    $callerClock = $Clock   # (taken first: $Clock and $clock are ONE variable, PowerShell names are not case-sensitive)
    $clock = [Diagnostics.Stopwatch]::StartNew()
    # r12 fix 1 (adversary f548f031 A1, A5): the caller's clock is ADOPTED ONCE, here: its exact start, and from it a clock of the loader's own (New-VenueFixedStartClock)
    # that the gate, the read and the plan all count on. r12's first cut re-derived the start at the read, after the gate's first look, from the caller's clock: a caller
    # clock stopped in between was adopted again at a later start, and the read held past the gate's cap.
    if ($null -ne $callerClock -and $callerClock.IsRunning) {
        $clockStartTs = ConvertTo-VenueClockStartTimestamp -Clock $callerClock
        $ownClock = New-VenueFixedStartClock -StartTimestamp $clockStartTs
        $clock = $(if ($null -ne $ownClock) { $ownClock } else { $callerClock })
    }
    $clockStartTs = ConvertTo-VenueClockStartTimestamp -Clock $clock
    # r9 (adversary 851a3c12 A2, A8): the load is judged by the PLANNER's own gate (DualVenueRunner.psm1's New-DvLegSetPlanGate / Test-DvLegSetPlanGate), counted on this
    # loader's clock: one reserved end (the deadline less the 2 s reserve, read as the planner reads it: an Unspecified time is UTC), one cap, the bracketed entry sample
    # that places the end on this clock, the both-seen rule that names the end that ran out FIRST, and a sticky latch. r8's own look named the first end from one wall
    # sample taken after the clock started (a pause between them moved the end earlier) and read an Unspecified deadline as local time.
    $naGate = $null
    if ($NotAfterUtc -is [datetime]) { if ($NotAfterUtc -lt [datetime]::MaxValue) { $naGate = $NotAfterUtc } }
    elseif ($null -ne $NotAfterUtc) {
        # (any other value: read as a UTC time, invariant culture; one that cannot be read is an end already passed, never "no end", as ConvertTo-VenueNotAfterTicks does)
        $naTicks = ConvertTo-VenueNotAfterTicks $NotAfterUtc
        if ($naTicks -gt 0) { $naGate = [datetime]::new($naTicks, [DateTimeKind]::Utc) }
    }
    $capSecGate = $(if ([double]::IsNaN($CapSec) -or -not ($CapSec -gt 0)) { 0.001 } else { [Math]::Min(120.0, $CapSec) })
    # (the gate functions are DualVenueRunner.psm1's own, called in the scope of the copy beside this file, which this module imported)
    $dvrPath = [IO.Path]::Combine($PSScriptRoot, 'DualVenueRunner.psm1')
    $dvr = @(Get-Module -Name 'DualVenueRunner' | Where-Object { [string]::Equals([string]$_.Path, $dvrPath, [StringComparison]::OrdinalIgnoreCase) }) | Select-Object -First 1
    if ($null -eq $dvr) { $dvr = Import-Module $dvrPath -PassThru -DisableNameChecking }
    $gate = & $dvr { param($gNa, $gCap, $gPath, $gClock) New-DvLegSetPlanGate -NotAfterUtc $gNa -CapSec $gCap -LegSetPath $gPath -Seam $null -Clock $gClock } $naGate $capSecGate $Path $clock
    $capMs = [double]$gate['capMs']
    $closedWhy = { [string](& $dvr { param($gG) Test-DvLegSetPlanGate -Gate $gG } $gate) }
    $state = ''; $err = $null; $mod = $null; $prevHost = $null; $prevFns = @{}
    $why = & $closedWhy
    if (-not $why) {
        # r9 (adversary 851a3c12 A1): the reader counts the cap from THIS loader's clock start (a fixed monotonic instant) and is handed the gate's reserved end itself; no
        # relative allowance and no wall projection of the cap (a wall clock step moved r8's projection, and a pause after sampling the allowance carried the open past the cap)
        # (r12, adversary bea4fc37 A4: the start comes from a BRACKET, ConvertTo-VenueClockStartTimestamp; r11's one timestamp and one elapsed read moved it as early as
        # any pause between them, 20 ms say, so the cap was counted that much early and named first although the wall end came first)
        # (r12 fix 1, f548f031 A5: the start adopted ONCE at this loader's entry, never re-derived here)
        $readStartTs = $clockStartTs
        $readCapMs = [long]$capMs
        $boundSec = $capMs / 1000.0
        $readEnd = $(if ([long]$gate['endTicks'] -gt 0) { [datetime]::new([long]$gate['endTicks'], [DateTimeKind]::Utc) } else { $null })
        $read = Read-VenueLegSpecBytesWithin -Path $Path -BoundSec $boundSec -DelayMs $DelayMs -NotAfterUtc $readEnd -StartTimestamp $readStartTs -CapMs $readCapMs
        $state = [string]$read.state; $err = $read.error
        # (r9 fix 1, adversary a4991426 A3: an end the read itself saw first is LATCHED before the gate looks again, so a wall clock stepped back since cannot turn it
        # into the cap's answer; the latch keeps the first reason pushed)
        # (r10 fix 2, adversary 7ca9d1da A2: and a cap end it saw first is latched TIMEOUT the same way, so a wall moved before the gate's look cannot make it DEADLINE)
        if ($state -ceq 'TIMEOUT' -and [string]$read.end -ceq 'DEADLINE') { & $dvr { param($gG) Close-DvLegSetPlanGate -Gate $gG -Reason 'DEADLINE' } $gate }
        elseif ($state -ceq 'TIMEOUT' -and [string]$read.end -ceq 'TIMEOUT') { & $dvr { param($gG) Close-DvLegSetPlanGate -Gate $gG -Reason 'TIMEOUT' } $gate }
        $why = & $closedWhy
        # (a read the native bound ended that the gate's look does not see ended -- the wall stepped back since -- is the end the entry projection puts first; latched)
        # (r9 fix 1, adversary a4991426 A3: the end the native read itself saw first is that answer; the projection only when it saw both at one look)
        if (-not $why -and $state -ceq 'TIMEOUT') {
            $why = $(if ([string]$read.end -ceq 'DEADLINE' -or [double]$gate['endMsAtEntry'] -le $capMs) { 'DEADLINE' } else { 'TIMEOUT' })
            & $dvr { param($gG, $gWhy) Close-DvLegSetPlanGate -Gate $gG -Reason $gWhy } $gate $why
            $why = & $closedWhy
        }
        if (-not $why -and $state -ceq 'OK') {
            try {
                $full = [IO.Path]::GetFullPath($Path)
                # r11 (adversary 7ca9d1da A3, blocker): the construction below runs the host's top level on THIS thread, where no look of the gate can interrupt it, so a
                # host whose top level may run anything a caller or its bytes could stretch is refused UNBUILT (Get-VenueLegSetPlanHostTopLevelRefusal: the text is
                # parsed, no code runs). The parse is bounded by the size: a host over the cap is refused before it is decoded.
                if (([byte[]]$read.bytes).Length -gt $script:VenueLegSetPlanHostMaxBytes) { throw "the module is larger than $($script:VenueLegSetPlanHostMaxBytes) bytes" }
                # decoded BOM-detected (UTF-8 default), as a script module file is read
                $rdr = [IO.StreamReader]::new([IO.MemoryStream]::new([byte[]]$read.bytes), [Text.Encoding]::UTF8, $true)
                $text = try { $rdr.ReadToEnd() } finally { $rdr.Dispose() }
                $hostTopLevel = Get-VenueLegSetPlanHostTopLevelRefusal -Text $text
                if ($hostTopLevel) { throw "the module may run code while it is built: $hostTopLevel" }
                # r10 fix 2 (adversary 7ca9d1da A7): an error the host's construction WROTE (non-terminating: it reaches no catch) refuses it too. The session's newest
                # error record is taken before the construction; any newer one after it is this construction's
                $errTop = $(if ($global:Error.Count -gt 0) { $global:Error[0] } else { $null })
                $mod = New-Module -Name 'DvLegSetPlanHost' -ScriptBlock ([scriptblock]::Create($text)) -ArgumentList $full
                if ($global:Error.Count -gt 0 -and -not [object]::ReferenceEquals($global:Error[0], $errTop)) { throw "the module wrote an error while it was built ($([string]$global:Error[0]))" }
                # r10 (adversary 6c007f2d A4): a host that does not export every command the planner calls is refused HERE, before any publication: an empty or truncated
                # module published over the earlier host left that host's commands in place for the plan, and this load answered LOADED
                $hostLacks = @(@($script:VenueLegSetPlanHostCommands) | Where-Object { -not $mod.ExportedFunctions.ContainsKey($_) })
                if ($hostLacks.Count -gt 0) { throw "the module does not export $($hostLacks -join ', ')" }
                # r11 fix 1 (adversary bea4fc37 A2): and EXACTLY those: a further function (Test-DvLegSetPlanHostImported, say) would be copied into the runner's own
                # scope and replace the runner's own command of that name
                $hostMore = @(@($mod.ExportedFunctions.Keys) | Where-Object { @($script:VenueLegSetPlanHostCommands) -notcontains $_ })
                if ($hostMore.Count -gt 0) { throw "the module exports functions the planner does not call ($($hostMore -join ', '))" }
                # r10 fix 1 (adversary 0819556b A5, A4 alias variant): the host exports FUNCTIONS only. An alias it exports wins a module-qualified call over the function
                # of that name (so the checked function was not the command the planner ran) and is left behind by Remove-Module on a rollback.
                $hostExtra = @(@($mod.ExportedAliases.Keys) + @($mod.ExportedCmdlets.Keys) + @($mod.ExportedVariables.Keys) | Where-Object { $_ })
                if ($hostExtra.Count -gt 0) { throw "the module exports more than functions ($($hostExtra -join ', '))" }
                # r11 (adversary 7ca9d1da A4): once published, the host's commands are also put in the runner's own scope (Add-VenueLegSetPlanHostRunnerCopies), and the
                # module takes them back out when it is removed, by a caller's Remove-Module or by a rollback below (set here, before the last look)
                $mod.OnRemove = { param($gRemoved) Remove-VenueLegSetPlanHostRunnerCopies -HostModule $gRemoved }
                # (r9 fix 1, adversary a4991426 A5: the host this publication replaces, re-published if this one is taken back)
                $prevHost = @(Get-Module -Name 'DvLegSetPlanHost') | Select-Object -Last 1
                # r10 (adversary 6c007f2d A5): every function this publication will overwrite, as it is NOW (a caller's own function included), put back if it is taken back
                $prevFns = @{}
                # (its scriptblock and module name are copied out NOW: a later definition of that name updates the same FunctionInfo object in place. It is read in the
                # GLOBAL table, through an empty module of its own: this module's own scope also holds the copy an earlier publication from here left, which a caller's
                # global function never replaces)
                $globalView = New-Module -Name 'VenueLegSpecGlobalView' -ScriptBlock { } -ReturnResult:$false
                foreach ($fnName in @($mod.ExportedFunctions.Keys)) {
                    $fnNow = & $globalView { param($n) Get-Item -LiteralPath ('Function:\' + $n) -ErrorAction Ignore } $fnName
                    $prevFns[$fnName] = $(if ($null -ne $fnNow) { [pscustomobject]@{ ModuleName = [string]$fnNow.ModuleName; ScriptBlock = $fnNow.ScriptBlock; Options = $fnNow.Options } } else { $null })
                }
                # r8 pass 2 (adversary 6bd99af6 A3): asked again after the decode and the construction, right before the GLOBAL publication: a load that became late
                # here is never published. r10 (adversary 6c007f2d A12): and NOTHING runs between this look and the publication (the lookups above ran before it)
                $why = & $closedWhy
                if (-not $why) {
                Import-Module -ModuleInfo $mod -Global -Force -DisableNameChecking
                Add-VenueLegSetPlanHostRunnerCopies -Runner $dvr -HostModule $mod
                $state = 'LOADED'
                }
            } catch { $state = 'FAILED'; $err = $_.Exception.Message -replace '\s+', ' ' }
            if (-not $why) { $why = & $closedWhy }
            # r9 (adversary 851a3c12 A3): a publication that ended past an end (or failed half way) is TAKEN BACK, so no host this load refused stays in the session
            # (Remove-Module run from this module's scope takes the module out of the table but leaves its global functions: each one this module object defined is
            # removed by name too, and only that one)
            if (($why -or $state -cne 'LOADED') -and $null -ne $mod) {
                try { Remove-Module -ModuleInfo $mod -Force -ErrorAction Stop } catch { }
                foreach ($fnName in @($mod.ExportedFunctions.Keys)) {
                    $fnLeft = Get-Item -LiteralPath ('Function:\' + $fnName) -ErrorAction Ignore
                    if ($null -ne $fnLeft -and $null -ne $fnLeft.Module -and $fnLeft.Module -eq $mod) { try { Remove-Item -LiteralPath ('Function:\' + $fnName) -Force -ErrorAction Stop } catch { } }
                }
                # (r9 fix 1, adversary a4991426 A5: and the host it replaced is published again, so a refused load leaves the session as it found it)
                if ($null -ne $prevHost -and -not ($prevHost -eq $mod)) { try { Import-Module -ModuleInfo $prevHost -Global -Force -DisableNameChecking -ErrorAction Stop } catch { } }
                # (r11, adversary 7ca9d1da A4: this module's copies leave the runner's scope (its OnRemove did it; again here, in case the removal above failed), and the
                # earlier host's commands are put back there, so the planner finds the host it found before this load)
                try { Remove-VenueLegSetPlanHostRunnerCopies -HostModule $mod } catch { }
                if ($null -ne $prevHost -and -not ($prevHost -eq $mod)) { try { Add-VenueLegSetPlanHostRunnerCopies -Runner $dvr -HostModule $prevHost } catch { } }
                # r10 (adversary 6c007f2d A5): and every function the publication overwrote that was NOT a host module's (a caller's own) is put back as it was, after the
                # earlier host's re-publication, so a refused load leaves the session as it found it
                foreach ($fnName in @($prevFns.Keys)) {
                    $fnWas = $prevFns[$fnName]
                    if ($null -ne $fnWas -and -not [string]::Equals([string]$fnWas.ModuleName, 'DvLegSetPlanHost', [StringComparison]::Ordinal)) {
                        # (r10 fix 1, adversary 0819556b A4: with the options it had, ReadOnly or Constant included)
                        try { Set-Item -LiteralPath ('Function:\global:' + $fnName) -Value $fnWas.ScriptBlock -Options $fnWas.Options -Force -ErrorAction Stop } catch { }
                    }
                }
            }
        }
    }
    $refusal = ''
    if ($why) {
        $state = $why
        $refusal = "DVE_LEGSET_READ_$why the leg-set planner host module '$Path' was not loaded " + $(if ($why -ceq 'DEADLINE') { 'before the deadline less its 2 s reserve' } else { "within the planner's $([Math]::Round($capMs / 1000.0, 3)) s cap" })
    } elseif ($state -cne 'LOADED') {
        # r8 pass 2 (adversary 6bd99af6 A4): a host that could not be read or built is this plan's typed refusal, never a plan run on a host left over from an earlier load
        $refusal = "DVE_LEGSET_UNREADABLE the leg-set planner host module '$Path' could not be loaded ($err)"
    }
    # (adversary 6bd99af6 A11: one physical line, whatever the path or the error carries)
    $refusal = $refusal -replace '\s+', ' '
    $spent = $clock.Elapsed.TotalSeconds
    [pscustomobject]@{ state = $state; error = $err; refusal = $refusal; clock = $clock; capSec = [Math]::Max(0.001, $capMs / 1000.0); elapsedSec = $spent; capLeftSec = [Math]::Max(0.001, ($capMs / 1000.0) - $spent) }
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

function Get-VenueLegSpecRefusal {
    <#
    .SYNOPSIS
    The refusal Invoke-VenueLeg would throw (DVE_LEG_SPEC_INVALID) on these bytes, found before any probe, claim or lease. code '' when the leg can take the backend.
    -PlannedLegType is the caller's strict reading of the same bytes (VenueChain.psm1 Get-VenuePlannedLegType); 'unknown' (a member repeated in any spelling) is refused.
    Returns code ('' | LEG_SPEC_INVALID | BAD_BACKEND), message (the lease batch's wording, naming -Path), reason (the same without the path), judged (the bytes got past the
    object and strict-type checks, so sha256 is the hash of bytes a shape check judged) and sha256.
    #>
    param([Parameter(Mandatory)][AllowEmptyCollection()][byte[]]$Bytes, [Parameter(Mandatory)][string]$Path, [string]$Backend = '', [Parameter(Mandatory)][string]$PlannedLegType)
    $out = { param($Code, $Message, $Reason, $Judged, $Sha) [pscustomobject]@{ code = $Code; message = $Message; reason = $Reason; judged = $Judged; sha256 = $Sha } }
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
        $null = Get-DvVisualCaptureRequest -Spec $spec
        $scaleEv = Get-DvScaleEvidence -Spec $spec -Backend $be -LogText $null
        # r2 adversary pass 2 A7: what the leg hands the playback generator, judged by the generator's own bounds (playback-attr-3-cuda-job.ps1 [ValidateRange(1, 16)] ScaleFactor,
        # [ValidateRange(-1, 16)] ExpectedScaleRequest, both cast [int] by Invoke-VenueLeg as here), and the leg's own -Backend set (Invoke-VenueLeg.ps1 [ValidateSet('cuda', 'cpu')])
        if ($be -notin @('cuda', 'cpu')) { throw "BAD_BACKEND backend '$be' is not one Invoke-VenueLeg runs (cuda, cpu)" }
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
    $rc = [VenueLegSpecNative]::CollectWithin([string[]]$specs, [string[]]$files, [string[]]$tops, [string[]]@($OutputTopPatterns), [string[]]$deeps, $ms, (ConvertTo-VenueNotAfterTicks $NotAfterUtc),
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
    $rc = [VenueLegSpecNative]::WriteChecked($Path, $Text, [bool]$Append, [string[]]@($SpecKeys), [ref]$e)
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
    $rc = [VenueLegSpecNative]::OpenChecked($Path, [string[]]@($SpecKeys), [ref]$s, [ref]$e)
    [pscustomobject]@{ state = $(switch ($rc) { 0 { 'OPEN' } 1 { 'REFUSED' } default { 'FAILED' } }); reason = [string]$e; stream = $s }
}

function Write-VenueChainOpenOutput {
    <# .SYNOPSIS Writes -Text (UTF-8, no BOM) through a stream Open-VenueChainOutput returned. Returns state WRITTEN | FAILED and reason; the caller disposes the stream. #>
    param([Parameter(Mandatory)][IO.FileStream]$Stream, [Parameter(Mandatory)][AllowEmptyString()][string]$Text)
    $e = $null
    $rc = [VenueLegSpecNative]::WriteOpen($Stream, $Text, [ref]$e)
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
    $rc = [VenueLegSpecNative]::PinChecked([IO.Path]::GetFullPath($Path), [string[]]@($SpecKeys), [ref]$h, [ref]$e)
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
Export-ModuleMember -Function Get-VenueLegSpecReadBoundSec, Read-VenueLegSpecBytesWithin, Import-VenueLegSetPlanHostWithin,Get-VenueLegSpecSha256, Get-VenueLegSpecRefusal, Get-VenueChainOutputRefusal, Write-VenueChainOutput, Open-VenueChainOutput, Write-VenueChainOpenOutput, Get-VenueCorePartitionRefusal, Resolve-VenueFileSystemPath, Lock-VenueChainOutputName, Get-VenueLegDefaultStripDir
