"""Exercise the Windows kit selection with disposable plugin stand-ins."""
import json
import os
import re
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

# Grok G1/G3 (PR 1098): build-release.ps1's RunBoundedIo is compiled with its three kernel32 handle
# calls interposed by a probe and the caller's timeout wait wrapped by a gate. The probe records every
# CloseHandle of the worker's duplicated thread handle and refuses (counts a violation for) any
# CancelSynchronousIo on a handle that is already closed. The gates force each interleaving that matters
# deterministically (event waits, never sleeps): the worker finishes AFTER the caller's wait timed out
# and BEFORE the caller's cancel, by throwing, by finding expired() true at start, or by a late result
# that races the timeout; and the worker is released while the caller is about to cancel.
_PROBE_CS = r"""
public sealed class ProbeRes : IDisposable {
    public volatile bool Disposed;
    public void Dispose() { Disposed = true; }
}
public static class BoundedIoProbe {
    static readonly object g = new object();
    static readonly HashSet<long> closed = new HashSet<long>();
    static long dupHandle;
    public static string Mode = "";
    public static long DeadlineTicks;
    public static System.Threading.ManualResetEventSlim CallerTimedOut, WorkerClosed, ReleaseWork;
    public static int Violations, Cancels, LiveCancels, WorkCalls;
    // PR 1098 r2 (adversary 6f597941 A1): a simulated blocking call that starts only after the caller's k-th cancel
    // ("open-after-cancel-<k>") ends when a LATER cancel arrives (IoCancelled) or stays stuck for 2 s (IoStuck);
    // "uncancellable" ignores every cancel until the driver releases it after the caller returned.
    public static int IoStarted, IoCancelled, IoStuck, IterBase;
    public static volatile bool WorkerStarted;
    public static bool SpinUntil(Func<bool> cond, int ms) {
        long end = System.Diagnostics.Stopwatch.GetTimestamp() + (long)ms * System.Diagnostics.Stopwatch.Frequency / 1000L;
        while (!cond()) {
            if (System.Diagnostics.Stopwatch.GetTimestamp() >= end) return false;
            System.Threading.Thread.Yield();
        }
        return true;
    }
    public static bool HoldsNoCaller() {
        return Mode == "preempt-before-cancel" || Mode == "uncancellable" || Mode == "open-after-grace"
            || Mode.StartsWith("open-after-cancel-") || Mode.StartsWith("pause-before-join-");
    }
    // Cancels issued before the caller returned (the caller's own bounded loop), summed over iterations.
    public static int CallerCancels;
    [DllImport("kernel32.dll", EntryPoint="CloseHandle", SetLastError=true)]
    static extern bool RealClose(IntPtr h);
    [DllImport("kernel32.dll", EntryPoint="CancelSynchronousIo", SetLastError=true)]
    static extern bool RealCancel(IntPtr h);
    [DllImport("kernel32.dll", EntryPoint="DuplicateHandle", SetLastError=true)]
    static extern bool RealDup(IntPtr sp, IntPtr sh, IntPtr tp, out IntPtr th, uint acc, bool inh, uint opt);
    static void SpinPast(long ticks) {
        while (System.Diagnostics.Stopwatch.GetTimestamp() < ticks) System.Threading.Thread.SpinWait(64);
    }
    public static bool Dup(IntPtr sp, IntPtr sh, IntPtr tp, out IntPtr th, uint acc, bool inh, uint opt) {
        if (Mode == "expired-at-start") { CallerTimedOut.Wait(5000); SpinPast(DeadlineTicks); }
        bool ok = RealDup(sp, sh, tp, out th, acc, inh, opt);
        lock (g) { closed.Remove(th.ToInt64()); dupHandle = th.ToInt64(); }
        return ok;
    }
    public static bool Close(IntPtr h) {
        bool isDup;
        lock (g) { closed.Add(h.ToInt64()); isDup = h.ToInt64() == dupHandle; }
        bool r = RealClose(h);
        if (isDup) WorkerClosed.Set();
        return r;
    }
    public static bool Cancel(IntPtr h) {
        System.Threading.Interlocked.Increment(ref Cancels);
        // The caller was preempted between choosing the handle and using it: let the worker finish now.
        if (Mode == "preempt-before-cancel") { ReleaseWork.Set(); WorkerClosed.Wait(15); }
        lock (g) {
            if (closed.Contains(h.ToInt64())) { Violations++; return false; }
            LiveCancels++;
        }
        return RealCancel(h);
    }
    // PR 1098 r4 (adversary 0f93efd6 A6): "resume-at-<offsetUs>-lead-<leadUs>". The worker commits <leadUs> before the
    // deadline (lead < 0: at once); the caller's floored Join timer fired before that commit, and the caller resumes
    // only at DeadlineTicks + offsetUs, after the worker committed and closed its handle. ResumeTicks is when it resumed.
    public static long ResumeTicks;
    public static long ResumeOffsetUs() {
        int at = Mode.IndexOf("-lead-");
        return long.Parse(Mode.Substring("resume-at-".Length, at - "resume-at-".Length));
    }
    public static long LeadUs() { return long.Parse(Mode.Substring(Mode.IndexOf("-lead-") + "-lead-".Length)); }
    // PR 1098 r4 (adversary b32ea695 A1): the build joins in slices (JoinSliceMs seam present: SlicedJoin), so a Join that
    // returns false BEFORE the deadline is a slice end, not the caller's timeout. ResumeForced: resume-at forces only the
    // first Join of an iteration. "pause-before-join-<ms>": the caller is descheduled right before its first Join and
    // resumes <ms> past the deadline (BeforeJoin), while the worker sits in a call no cancel ends.
    public static bool SlicedJoin, ResumeForced, PauseDone;
    public static int BeforeJoin(int waitMs) {
        if (Mode.StartsWith("pause-before-join-") && !PauseDone) {
            PauseDone = true;
            long pauseMs = long.Parse(Mode.Substring("pause-before-join-".Length));
            SpinPast(DeadlineTicks + pauseMs * System.Diagnostics.Stopwatch.Frequency / 1000L);
        }
        return waitMs;
    }
    public static bool CallerWait(bool finished) {
        if (Mode.StartsWith("resume-at-") && !ResumeForced) {
            ResumeForced = true;
            WorkerClosed.Wait(5000);
            SpinPast(DeadlineTicks + ResumeOffsetUs() * System.Diagnostics.Stopwatch.Frequency / 1000000L);
            ResumeTicks = System.Diagnostics.Stopwatch.GetTimestamp();
            return false;
        }
        if (!finished && SlicedJoin && System.Diagnostics.Stopwatch.GetTimestamp() < DeadlineTicks) return false;
        if (!finished) {
            CallerTimedOut.Set();
            // Hold the caller after its wait timed out until the worker has closed its handle.
            if (!HoldsNoCaller()) WorkerClosed.Wait(5000);
        }
        return finished;
    }
}
public static class BoundedIoDriver {
    public static string Run(string mode, int iterations, int budgetMs) { return Run(mode, iterations, budgetMs, -1, -1, -1); }
    public static string Run(string mode, int iterations, int budgetMs, int retryMs, int graceMs) { return Run(mode, iterations, budgetMs, retryMs, graceMs, -1); }
    // retryMs/graceMs > 0 set the caller's re-cancel seam (PR 1098 r2); a build without the seam reports seam=0.
    // sliceMs > 0 sets the caller's Join slice (PR 1098 r4); a build without it reports sliceSeam=0.
    public static string Run(string mode, int iterations, int budgetMs, int retryMs, int graceMs, int sliceMs) {
        var flags = System.Reflection.BindingFlags.NonPublic | System.Reflection.BindingFlags.Public | System.Reflection.BindingFlags.Static;
        var retryField = typeof(MLVBuildReleaseFinalPath).GetField("CancelRetryMs", flags);
        var graceField = typeof(MLVBuildReleaseFinalPath).GetField("CancelGraceMs", flags);
        var sliceField = typeof(MLVBuildReleaseFinalPath).GetField("JoinSliceMs", flags);
        BoundedIoProbe.SlicedJoin = sliceField != null;
        object savedRetry = retryField == null ? null : retryField.GetValue(null);
        object savedGrace = graceField == null ? null : graceField.GetValue(null);
        object savedSlice = sliceField == null ? null : sliceField.GetValue(null);
        if (retryField != null && retryMs > 0) retryField.SetValue(null, retryMs);
        if (graceField != null && graceMs > 0) graceField.SetValue(null, graceMs);
        if (sliceField != null && sliceMs > 0) sliceField.SetValue(null, sliceMs);
        try {
            string row = RunCases(mode, iterations, budgetMs, retryField != null && graceField != null);
            return row.Substring(0, row.Length - 1) + ",\"sliceSeam\":" + (sliceField != null ? 1 : 0) + "}";
        }
        finally {
            if (retryField != null) retryField.SetValue(null, savedRetry);
            if (graceField != null) graceField.SetValue(null, savedGrace);
            if (sliceField != null) sliceField.SetValue(null, savedSlice);
        }
    }
    static string RunCases(string mode, int iterations, int budgetMs, bool seam) {
        int timedOutCount = 0, nonNull = 0, errors = 0, unclosed = 0, disposed = 0, wrongResult = 0, resumedEarly = 0, lateResult = 0;
        double maxOverMs = double.MinValue, minOverMs = double.MaxValue;
        BoundedIoProbe.Violations = 0; BoundedIoProbe.Cancels = 0; BoundedIoProbe.LiveCancels = 0; BoundedIoProbe.WorkCalls = 0;
        BoundedIoProbe.IoStarted = 0; BoundedIoProbe.IoCancelled = 0; BoundedIoProbe.IoStuck = 0; BoundedIoProbe.CallerCancels = 0;
        for (int i = 0; i < iterations; i++) {
            BoundedIoProbe.IterBase = System.Threading.Volatile.Read(ref BoundedIoProbe.Cancels);
            BoundedIoProbe.Mode = mode;
            BoundedIoProbe.CallerTimedOut = new System.Threading.ManualResetEventSlim(false);
            BoundedIoProbe.WorkerClosed = new System.Threading.ManualResetEventSlim(false);
            BoundedIoProbe.ReleaseWork = new System.Threading.ManualResetEventSlim(false);
            long deadline = System.Diagnostics.Stopwatch.GetTimestamp() + (long)budgetMs * System.Diagnostics.Stopwatch.Frequency / 1000L;
            BoundedIoProbe.DeadlineTicks = deadline;
            BoundedIoProbe.ResumeTicks = 0;
            BoundedIoProbe.ResumeForced = false;
            BoundedIoProbe.PauseDone = false;
            BoundedIoProbe.WorkerStarted = false;
            var res = new ProbeRes();
            bool to = false;
            ProbeRes ret = null;
            try {
                ret = MLVBuildReleaseFinalPath.RunBoundedIo<ProbeRes>(deadline, out to, expired => {
                    System.Threading.Interlocked.Increment(ref BoundedIoProbe.WorkCalls);
                    switch (mode) {
                        case "throw-at-timeout":
                            BoundedIoProbe.CallerTimedOut.Wait(5000);
                            throw new IOException("probe work failure after the caller timed out");
                        case "throw-before-timeout":
                            throw new IOException("probe work failure before the deadline");
                        case "late-commit":
                            BoundedIoProbe.CallerTimedOut.Wait(5000);
                            while (System.Diagnostics.Stopwatch.GetTimestamp() < deadline) System.Threading.Thread.SpinWait(64);
                            return res;
                        case "preempt-before-cancel":
                            BoundedIoProbe.ReleaseWork.Wait(5000);
                            return res;
                        case "uncancellable":
                            BoundedIoProbe.CallerTimedOut.Wait(5000);
                            BoundedIoProbe.ReleaseWork.Wait(10000);
                            return res;
                        case "open-after-grace": {
                            // adversary 040adb0f A2: the worker resumes only AFTER the caller spent its grace and
                            // returned, then starts its blocking call; a later cancel must still reach it.
                            BoundedIoProbe.CallerTimedOut.Wait(5000);
                            BoundedIoProbe.ReleaseWork.Wait(10000);
                            System.Threading.Interlocked.Increment(ref BoundedIoProbe.IoStarted);
                            int at = System.Threading.Volatile.Read(ref BoundedIoProbe.Cancels);
                            if (BoundedIoProbe.SpinUntil(() => System.Threading.Volatile.Read(ref BoundedIoProbe.Cancels) > at, 2000)) {
                                System.Threading.Interlocked.Increment(ref BoundedIoProbe.IoCancelled);
                                throw new OperationCanceledException("probe blocking call cancelled after the grace");
                            }
                            System.Threading.Interlocked.Increment(ref BoundedIoProbe.IoStuck);
                            return res;
                        }
                        default:
                            if (mode.StartsWith("pause-before-join-")) {
                                // A call no cancel ends; the driver releases it after the caller returned.
                                BoundedIoProbe.ReleaseWork.Wait(10000);
                                return res;
                            }
                            if (mode.StartsWith("resume-at-")) {
                                long lead = BoundedIoProbe.LeadUs();
                                if (lead >= 0) {
                                    long until = deadline - lead * System.Diagnostics.Stopwatch.Frequency / 1000000L;
                                    while (System.Diagnostics.Stopwatch.GetTimestamp() < until) System.Threading.Thread.SpinWait(64);
                                }
                                return res;
                            }
                            if (mode.StartsWith("open-after-cancel-")) {
                                int k = int.Parse(mode.Substring("open-after-cancel-".Length));
                                BoundedIoProbe.CallerTimedOut.Wait(5000);
                                // expired() was false when the work began; the blocking call itself starts only after
                                // the caller's k-th cancel (the worker was preempted across that cancel).
                                BoundedIoProbe.SpinUntil(() => System.Threading.Volatile.Read(ref BoundedIoProbe.Cancels) - BoundedIoProbe.IterBase >= k, 2000);
                                System.Threading.Interlocked.Increment(ref BoundedIoProbe.IoStarted);
                                int at = System.Threading.Volatile.Read(ref BoundedIoProbe.Cancels);
                                if (BoundedIoProbe.SpinUntil(() => System.Threading.Volatile.Read(ref BoundedIoProbe.Cancels) > at, 2000)) {
                                    System.Threading.Interlocked.Increment(ref BoundedIoProbe.IoCancelled);
                                    throw new OperationCanceledException("probe blocking call cancelled");
                                }
                                System.Threading.Interlocked.Increment(ref BoundedIoProbe.IoStuck);
                            }
                            return res;
                    }
                });
            } catch (IOException) { errors++; }
            double overMs = (System.Diagnostics.Stopwatch.GetTimestamp() - deadline) * 1000.0 / System.Diagnostics.Stopwatch.Frequency;
            if (to) { maxOverMs = Math.Max(maxOverMs, overMs); minOverMs = Math.Min(minOverMs, overMs); }
            BoundedIoProbe.CallerCancels += System.Threading.Volatile.Read(ref BoundedIoProbe.Cancels) - BoundedIoProbe.IterBase;
            if (mode == "uncancellable" || mode == "open-after-grace" || mode.StartsWith("pause-before-join-")) BoundedIoProbe.ReleaseWork.Set();
            if (to) timedOutCount++;
            if (ret != null) { nonNull++; if (!object.ReferenceEquals(ret, res)) wrongResult++; }
            if (BoundedIoProbe.WorkerStarted && !BoundedIoProbe.WorkerClosed.Wait(5000)) unclosed++;
            if (res.Disposed) disposed++;
            if (ret != null && res.Disposed) wrongResult++;
            // A caller that resumed at or past the deadline must report a typed timeout, never a result.
            if (BoundedIoProbe.ResumeTicks != 0) {
                if (BoundedIoProbe.ResumeTicks < deadline) resumedEarly++;
                else if (ret != null || !to) lateResult++;
            }
        }
        return "{\"mode\":\"" + mode + "\",\"budgetMs\":" + budgetMs + ",\"iterations\":" + iterations
            + ",\"violations\":" + BoundedIoProbe.Violations + ",\"cancels\":" + BoundedIoProbe.Cancels
            + ",\"liveCancels\":" + BoundedIoProbe.LiveCancels + ",\"workCalls\":" + BoundedIoProbe.WorkCalls
            + ",\"timedOut\":" + timedOutCount + ",\"nonNull\":" + nonNull + ",\"wrongResult\":" + wrongResult
            + ",\"errors\":" + errors + ",\"unclosed\":" + unclosed + ",\"disposed\":" + disposed
            + ",\"ioStarted\":" + BoundedIoProbe.IoStarted + ",\"ioCancelled\":" + BoundedIoProbe.IoCancelled
            + ",\"ioStuck\":" + BoundedIoProbe.IoStuck + ",\"seam\":" + (seam ? 1 : 0) + ",\"callerCancels\":" + BoundedIoProbe.CallerCancels
            + ",\"resumedEarly\":" + resumedEarly + ",\"lateResult\":" + lateResult
            + ",\"maxOverMs\":" + (timedOutCount > 0 ? maxOverMs : 0).ToString("F3", System.Globalization.CultureInfo.InvariantCulture)
            + ",\"minOverMs\":" + (timedOutCount > 0 ? minOverMs : 0).ToString("F3", System.Globalization.CultureInfo.InvariantCulture) + "}";
    }
}
"""

_PROBE_REWRITES = (
    (r'\[DllImport\("kernel32\.dll", SetLastError=true\)\]\s*public static extern bool CloseHandle\(IntPtr hObject\);',
     "public static bool CloseHandle(IntPtr hObject) { return BoundedIoProbe.Close(hObject); }"),
    (r'\[DllImport\("kernel32\.dll", SetLastError=true\)\]\s*public static extern bool CancelSynchronousIo\(IntPtr hThread\);',
     "public static bool CancelSynchronousIo(IntPtr hThread) { return BoundedIoProbe.Cancel(hThread); }"),
    (r'\[DllImport\("kernel32\.dll", SetLastError=true\)\]\s*public static extern bool DuplicateHandle\(IntPtr hSourceProcessHandle, '
     r'IntPtr hSourceHandle, IntPtr hTargetProcessHandle, out IntPtr lpTargetHandle, uint dwDesiredAccess, bool bInheritHandle, uint dwOptions\);',
     "public static bool DuplicateHandle(IntPtr a, IntPtr b, IntPtr c, out IntPtr d, uint e, bool f, uint o) "
     "{ return BoundedIoProbe.Dup(a, b, c, out d, e, f, o); }"),
    (r"private static T RunBoundedIo<T>", "public static T RunBoundedIo<T>"),
    (r"\bth\.Start\(\);", "BoundedIoProbe.WorkerStarted = true; th.Start();"),
    # The caller's timed wait: done.Wait(waitMs) on e4e9ad13, th.Join(waitMs) after the G3 fix (one Join per slice since
    # PR 1098 r4). BeforeJoin is the descheduling seam between the sampled wait and the Join (adversary b32ea695 A1).
    (r"\b(done\.Wait|th\.Join)\(waitMs\)", r"BoundedIoProbe.CallerWait(\1(BoundedIoProbe.BeforeJoin(waitMs)))"),
)

# (mode, budget ms): every interleaving at a 5 ms budget, 200 iterations each (the forced RED cases),
# plus a budget sweep across the deadline rounding (waitMs = ceil(remaining), floor 1 ms).
_FORCED_MODES = ("throw-at-timeout", "expired-at-start", "late-commit", "preempt-before-cancel")
_SWEEP_BUDGETS_MS = (0, 1, 2, 3, 5, 8, 13, 21)
_SWEEP_ITERATIONS = 10


def write_fake_native_git(folder: Path, sha: str) -> None:
    """A NATIVE git (git.cmd) for status probes: rev-parse/describe print `sha`; status prints
    %STATUS_OUT% (when set) and exits %STATUS_RC%. Native, so an error-promotion preference applies."""
    (folder / "git.cmd").write_text(
        "@echo off\r\n"
        "echo %*| find \"rev-parse\" >nul\r\n"
        f"if not errorlevel 1 (echo {sha}& exit /b 0)\r\n"
        "echo %*| find \"describe\" >nul\r\n"
        "if not errorlevel 1 if defined DESCRIBE_RC exit /b %DESCRIBE_RC%\r\n"
        "echo %*| find \"describe\" >nul\r\n"
        f"if not errorlevel 1 (echo {sha}& exit /b 0)\r\n"
        "if defined STATUS_OUT echo %STATUS_OUT%\r\n"
        "exit /b %STATUS_RC%\r\n", encoding="ascii")


def _lock_helper_source_start(build_text: str) -> int:
    """Offset of the first C# line of Enter-BuildPackageLock's helper: `$lockTypeSource = @"` since PR 1098 r2 (adversary
    040adb0f A3, the per-revision type name), `Add-Type -TypeDefinition @"` before it (kept so RED runs on older trees)."""
    fn = build_text.index("function Enter-BuildPackageLock")
    for anchor in ('$lockTypeSource = @"\n', 'Add-Type -TypeDefinition @"\n'):
        at = build_text.find(anchor, fn)
        if at >= 0:
            return build_text.index("\n", at) + 1
    raise AssertionError("probe harness drift: no lock helper here-string in Enter-BuildPackageLock")


def _bounded_io_source(build_text: str) -> str:
    start = _lock_helper_source_start(build_text)
    end = build_text.index('\n"@', start)
    src = build_text[start:end]
    for pattern, repl in _PROBE_REWRITES:
        src, n = re.subn(pattern, repl, src)
        if n != 1:
            raise AssertionError(f"probe harness drift: {pattern!r} matched {n} times (expected 1)")
    return src + "\n" + _PROBE_CS


def run_bounded_io_probe(build_text: str, cases, timeout: int = 240) -> list:
    """Compile the probed RunBoundedIo and run each (mode, iterations, budgetMs) case; one JSON row each."""
    with tempfile.TemporaryDirectory() as tmp:
        cs = Path(tmp) / "bounded_io_probe.cs"
        cs.write_text(_bounded_io_source(build_text), encoding="utf-8")
        script = Path(tmp) / "bounded_io_probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            "Add-Type -TypeDefinition ([IO.File]::ReadAllText($env:PROBE_CS))\n"
            "foreach ($case in ($env:PROBE_CASES | ConvertFrom-Json)) {\n"
            "    if ($case.Count -ge 6) { [BoundedIoDriver]::Run([string]$case[0], [int]$case[1], [int]$case[2], [int]$case[3], [int]$case[4], [int]$case[5]) }\n"
            "    elseif ($case.Count -ge 5) { [BoundedIoDriver]::Run([string]$case[0], [int]$case[1], [int]$case[2], [int]$case[3], [int]$case[4]) }\n"
            "    else { [BoundedIoDriver]::Run([string]$case[0], [int]$case[1], [int]$case[2]) }\n"
            "}\n", encoding="utf-8")
        proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(script)],
                              capture_output=True, text=True, timeout=timeout,
                              env=dict(os.environ, PROBE_CS=str(cs), PROBE_CASES=json.dumps([list(c) for c in cases])))
        if proc.returncode != 0:
            raise AssertionError(f"probe run failed ({proc.returncode}): {proc.stderr}\n{proc.stdout}")
        return [json.loads(line) for line in proc.stdout.splitlines() if line.startswith("{")]


@unittest.skipUnless(shutil.which("pwsh"), "requires PowerShell 7")
class ProfilePlatform(unittest.TestCase):
    @unittest.skipUnless(os.name == "nt", "kernel32 thread handles")
    def test_bounded_io_never_cancels_a_closed_worker_handle(self):
        """Grok G1: CancelSynchronousIo never runs on a handle the worker already closed, in every forced order."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        n = 200
        rows = {r["mode"]: r for r in run_bounded_io_probe(
            build, [(m, n, 5) for m in _FORCED_MODES]
            + [("commit", n, 2000), ("throw-before-timeout", n, 2000)])}
        for mode in _FORCED_MODES:
            with self.subTest(mode=mode):
                r = rows[mode]
                self.assertEqual(r["violations"], 0, f"cancel after close: {r}")
                self.assertEqual(r["unclosed"], 0, r)
                self.assertEqual(r["timedOut"], n, r)
                self.assertEqual(r["nonNull"], 0, r)
                self.assertEqual(r["errors"], 0, r)
        self.assertEqual(rows["throw-at-timeout"]["cancels"], 0, rows["throw-at-timeout"])
        self.assertEqual(rows["expired-at-start"]["workCalls"], 0, rows["expired-at-start"])
        self.assertEqual(rows["expired-at-start"]["cancels"], 0, rows["expired-at-start"])
        self.assertEqual(rows["late-commit"]["cancels"], 0, rows["late-commit"])
        late = rows["late-commit"]
        self.assertGreaterEqual(late["workCalls"], n // 2, late)
        self.assertEqual(late["disposed"], late["workCalls"], f"a late result is disposed, never leaked: {late}")
        # Non-vacuity: a caller that times out while the worker still holds an open handle DOES cancel it
        # (every iteration whose worker reached work; a worker the host starts past the deadline skips it).
        pre = rows["preempt-before-cancel"]
        self.assertGreaterEqual(pre["workCalls"], n // 2, pre)
        # PR 1098 r2: the caller re-cancels until the worker has closed its handle, so a slow worker can see more than one
        # cancel; every one of them is on a LIVE handle (violations stay 0) and each reached work gets at least one.
        self.assertEqual(pre["liveCancels"], pre["cancels"], pre)
        self.assertGreaterEqual(pre["cancels"], pre["workCalls"], pre)
        self.assertEqual(pre["disposed"], pre["workCalls"], pre)
        commit = rows["commit"]
        self.assertEqual((commit["nonNull"], commit["wrongResult"], commit["timedOut"], commit["cancels"],
                          commit["disposed"], commit["unclosed"]), (n, 0, 0, 0, 0, 0), commit)
        thrown = rows["throw-before-timeout"]
        self.assertEqual((thrown["errors"], thrown["timedOut"], thrown["cancels"], thrown["unclosed"]),
                         (n, 0, 0, 0), thrown)

    @unittest.skipUnless(os.name == "nt", "kernel32 thread handles")
    def test_bounded_io_budget_sweep_keeps_handle_lifetime(self):
        """TIMING-BOUND sweep: every interleaving across the deadline rounding (1..21 ms budgets)."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        modes = _FORCED_MODES + ("commit", "throw-before-timeout")
        rows = run_bounded_io_probe(build, [(m, _SWEEP_ITERATIONS, b) for m in modes for b in _SWEEP_BUDGETS_MS])
        self.assertEqual(len(rows), len(modes) * len(_SWEEP_BUDGETS_MS))
        for r in rows:
            with self.subTest(mode=r["mode"], budget=r["budgetMs"]):
                self.assertEqual(r["violations"], 0, r)
                self.assertEqual(r["unclosed"], 0, r)
                self.assertEqual(r["wrongResult"], 0, r)
                self.assertEqual(r["timedOut"] + r["nonNull"] + r["errors"], r["iterations"], r)

    @unittest.skipUnless(os.name == "nt", "kernel32 thread handles")
    def test_bounded_io_recancels_a_blocking_call_that_starts_after_the_first_cancel(self):
        """adversary 6f597941 A1: a blocking call that starts after the caller's k-th cancel is still cancelled (RED on 2867d664)."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        n = 6
        rows = run_bounded_io_probe(build, [(f"open-after-cancel-{k}", n, 5) for k in (1, 2, 3)])
        for r in rows:
            with self.subTest(mode=r["mode"]):
                self.assertEqual(r["seam"], 1, r)
                self.assertGreaterEqual(r["workCalls"], 1, r)
                self.assertEqual(r["ioStuck"], 0, f"a blocking call that started after a cancel was never cancelled: {r}")
                self.assertEqual(r["ioCancelled"], r["workCalls"], r)
                self.assertEqual((r["violations"], r["unclosed"], r["timedOut"], r["nonNull"]), (0, 0, n, 0), r)
                self.assertEqual(r["liveCancels"], r["cancels"], r)

    @unittest.skipUnless(os.name == "nt", "kernel32 thread handles")
    def test_bounded_io_recancel_sweep_and_grace_bound(self):
        """TIMING-BOUND sweep (PR 1098 r2): deadline budget x re-cancel period x the cancel after which the blocking call
        starts, and the grace bound against a call that ignores every cancel (the caller returns within grace + one retry,
        after at most grace / retry + 2 cancels per iteration: a count pin across grace 20/40/80/160 ms)."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        late = [(f"open-after-cancel-{k}", 3, b, retry, 2000)
                for k in (1, 2, 3) for b in (1, 5, 21) for retry in (1, 5, 20)]
        # A 50 ms budget, so the host always starts the worker (and it reaches the uncancellable call) before the deadline.
        grace = [("uncancellable", 4, 50, retry, g) for retry, g in ((1, 20), (5, 20), (5, 40), (5, 80), (5, 160), (20, 160))]
        rows = run_bounded_io_probe(build, late + grace, timeout=480)
        self.assertEqual(len(rows), len(late) + len(grace))
        for (mode, it, budget, retry, g), r in zip(late + grace, rows):
            with self.subTest(mode=mode, budget=budget, retry=retry, grace=g):
                self.assertEqual((r["mode"], r["seam"], r["violations"], r["unclosed"], r["nonNull"]), (mode, 1, 0, 0, 0), r)
                self.assertEqual(r["timedOut"], it, r)
                if mode == "uncancellable":
                    self.assertEqual(r["workCalls"], it, r)
                    self.assertGreaterEqual(r["minOverMs"], g - 2.0, f"returned before the grace ended: {r}")
                    self.assertLessEqual(r["maxOverMs"], g + retry + 150.0, f"returned later than grace + one retry: {r}")
                    # The caller's own loop is the bounded part; the background canceller (adversary 040adb0f A2)
                    # continues after it returned until the worker closes its handle.
                    self.assertLessEqual(r["callerCancels"], it * (g // retry + 2), f"more caller cancels than grace / retry + 2: {r}")
                    self.assertEqual(r["liveCancels"], r["cancels"], r)
                else:
                    self.assertEqual(r["ioStuck"], 0, r)
                    self.assertEqual(r["ioCancelled"], r["workCalls"], r)

    @unittest.skipUnless(os.name == "nt", "kernel32 thread handles")
    def test_bounded_io_cancels_a_call_that_starts_after_the_grace(self):
        """adversary 040adb0f A2 (RED on 040adb0f): the worker resumes after the caller spent its grace and returned, then
        starts its blocking call; the background canceller still cancels it, on a live handle, for every grace/retry."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        cases = [("open-after-grace", 4, 50, retry, g) for retry, g in ((1, 10), (5, 20), (20, 40))]
        rows = run_bounded_io_probe(build, cases)
        for (mode, it, budget, retry, g), r in zip(cases, rows):
            with self.subTest(retry=retry, grace=g):
                self.assertEqual((r["seam"], r["workCalls"], r["timedOut"], r["nonNull"]), (1, it, it, 0), r)
                self.assertEqual(r["ioStuck"], 0, f"a call that started after the grace was never cancelled: {r}")
                self.assertEqual(r["ioCancelled"], it, r)
                self.assertEqual((r["violations"], r["unclosed"]), (0, 0), r)
                self.assertEqual(r["liveCancels"], r["cancels"], r)

    @unittest.skipUnless(os.name == "nt", "kernel32 thread handles")
    def test_bounded_io_a_commit_the_caller_reads_past_the_deadline_is_a_typed_timeout(self):
        """TIMING-BOUND sweep (adversary 0f93efd6 A6, RED on ce20c071): the caller's floored Join timer fires, the worker
        commits before the deadline, and the caller resumes at deadline + offset. Swept over budget x resume offset (both
        sides of the deadline) x the worker's commit lead (at once, or 300 us before the deadline). A caller that resumed at
        or past the deadline reports timedOut and no result, and the committed result is disposed; one that resumed before
        it may still return the result (non-vacuity: some do)."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        it = 8
        offsets_us = (-20000, -2000, -200, 0, 200, 2000, 20000)
        cases = [(f"resume-at-{off}-lead-{lead}", it, budget)
                 for budget in (5, 21, 50) for off in offsets_us for lead in (-1, 300)]
        rows = run_bounded_io_probe(build, cases, timeout=480)
        self.assertEqual(len(rows), len(cases))
        early_results = 0
        late_work = 0
        for (mode, n, budget), r in zip(cases, rows):
            off = int(mode[len("resume-at-"):mode.index("-lead-")])
            with self.subTest(mode=mode, budget=budget):
                self.assertEqual((r["mode"], r["violations"], r["unclosed"], r["wrongResult"], r["errors"]),
                                 (mode, 0, 0, 0, 0), r)
                self.assertEqual(r["timedOut"] + r["nonNull"], n, r)
                self.assertEqual(r["lateResult"], 0, f"a result read at or past the deadline was not a typed timeout: {r}")
                self.assertLessEqual(r["nonNull"], r["resumedEarly"], r)
                if off >= 0:
                    self.assertEqual((r["nonNull"], r["timedOut"]), (0, n), r)
                    self.assertEqual(r["disposed"], r["workCalls"], f"a late committed result was leaked: {r}")
                    late_work += r["workCalls"]
                else:
                    early_results += r["nonNull"]
        self.assertGreater(early_results, 0, "no caller that resumed before the deadline got its result (vacuous sweep)")
        self.assertGreater(late_work, 0, "no worker reached its work on a late-resume point (vacuous sweep)")

    @unittest.skipUnless(os.name == "nt", "kernel32 thread handles")
    def test_bounded_io_a_caller_paused_before_its_join_returns_within_one_slice(self):
        """TIMING-BOUND sweep (adversary b32ea695 A1, RED on b32ea695): the caller samples its wait, is descheduled right
        before the Join and resumes <pause> ms past the deadline while the worker sits in a call no cancel ends. Swept over
        budget {100, 600} ms x pause {0, 30, 150} ms x Join slice {5, 25} ms (retry 5, grace 20). The caller returns within
        pause + slice + grace + retry (+ scheduling tolerance), never a fresh wait of the sampled remainder, and that bound
        does not grow with the budget (the 100 vs 600 ms pin)."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        retry, grace, tol = 5, 20, 120.0
        cases = [(f"pause-before-join-{p}", 3, budget, retry, grace, sl)
                 for budget in (100, 600) for p in (0, 30, 150) for sl in (5, 25)]
        rows = run_bounded_io_probe(build, cases, timeout=480)
        self.assertEqual(len(rows), len(cases))
        worst = {}
        for (mode, it, budget, _r, _g, sl), r in zip(cases, rows):
            p = int(mode[len("pause-before-join-"):])
            with self.subTest(budget=budget, pause=p, slice=sl):
                self.assertEqual((r["mode"], r["violations"], r["unclosed"], r["nonNull"], r["timedOut"]), (mode, 0, 0, 0, it), r)
                self.assertLessEqual(r["maxOverMs"], p + sl + grace + retry + tol,
                                     f"a caller paused before its Join waited a fresh sampled remainder: {r}")
                self.assertGreaterEqual(r["minOverMs"], max(p, grace) - 2.0, f"returned before the pause/grace ended: {r}")
                self.assertEqual(r["sliceSeam"], 1, r)
                worst[(p, sl, budget)] = r["maxOverMs"]
        for p in (0, 30, 150):
            for sl in (5, 25):
                with self.subTest(scaling=(p, sl)):
                    self.assertLessEqual(worst[(p, sl, 600)] - worst[(p, sl, 100)], tol,
                                         f"the overshoot grows with the budget: {worst}")

    @unittest.skipUnless(os.name == "nt", "Windows lock helper")
    def test_a_live_session_with_an_older_lock_helper_loaded_runs_this_revisions_helper(self):
        """adversary 040adb0f A3 (RED on 040adb0f): a session that already loaded another revision's MLVBuildReleaseFinalPath
        (same public names) must still compile and call THIS revision's helper, never the cached one."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        lock_src = build[build.index("function Enter-BuildPackageLock"):build.index("$dest = Join-Path $OutRoot $tag")]
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "stale_helper.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                "Add-Type -TypeDefinition @'\n"
                "using System; using System.IO;\n"
                "public static class MLVBuildReleaseFinalPath {\n"
                "    public static string[] PrepareLockTarget(string rawFull, long deadlineTicks, out bool timedOut) { throw new InvalidOperationException(\"STALE_HELPER_RAN\"); }\n"
                "    public static FileStream TryOpenLockFile(string path, long deadlineTicks, out bool timedOut) { throw new InvalidOperationException(\"STALE_HELPER_RAN\"); }\n"
                "}\n"
                "'@\n"
                + lock_src + "\n"
                "$l = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                "if (-not $l.held) { throw 'lock not held' }\n"
                "Exit-BuildPackageLock -LockState $l\n"
                "'HELD_WITH_CURRENT_HELPER'\n", encoding="utf-8")
            proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(script)], capture_output=True, text=True,
                                  timeout=60, env=dict(os.environ, LOCK_DEST=str(Path(tmp) / "out" / "pkg")))
            self.assertNotIn("STALE_HELPER_RAN", proc.stdout + proc.stderr)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("HELD_WITH_CURRENT_HELPER", proc.stdout)

    @unittest.skipUnless(os.name == "nt", "Windows named objects and lock helper")
    def test_a_mutex_failure_after_the_file_lock_releases_the_lock_stream(self):
        """adversary b32ea695 A7 (RED on b32ea695): the exclusive lock file is open and the named mutex constructor then
        throws (a same-named event exists: WaitHandleCannotBeOpenedException). The failure escapes, and the SAME session
        can open the lock file exclusively right after it, so no stream was left for finalization."""
        build = (ROOT / "tools/build-release.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        lock_src = build[build.index("function Enter-BuildPackageLock"):build.index("$dest = Join-Path $OutRoot $tag")]
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "mutex_fault.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                + lock_src + "\n"
                "$l = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                "if (-not $l.held) { throw 'lock not held' }\n"
                "$full = [string]$l.target\n"
                "Exit-BuildPackageLock -LockState $l\n"
                "$hash = [BitConverter]::ToString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($full.ToLowerInvariant()))).Replace('-', '').Substring(0, 16)\n"
                "$lockFile = Join-Path (Split-Path -Parent $full) ('.MLVAppBuildRelease-' + $hash + '.lock')\n"
                "if (-not (Test-Path -LiteralPath $lockFile)) { throw \"probe drift: no lock file $lockFile\" }\n"
                "$evt = [System.Threading.EventWaitHandle]::new($false, [System.Threading.EventResetMode]::ManualReset, \"Global\\MLVAppBuildRelease-$hash\")\n"
                "$threw = $false\n"
                "$open = $false\n"
                # No GC between the fault and the reopen: a leaked stream would otherwise be closed by its finalizer
                # at a random time, so only an explicit dispose on the fault path lets the reopen succeed.
                "$noGc = [GC]::TryStartNoGCRegion(100MB)\n"
                "try { $l2 = Enter-BuildPackageLock -DestPath $env:LOCK_DEST; if ($l2) { Exit-BuildPackageLock -LockState $l2 } }\n"
                "catch { $threw = $true; \"THREW $($_.Exception.GetType().Name)\" }\n"
                "try { $s = [IO.File]::Open($lockFile, 'Open', 'ReadWrite', 'None'); $s.Dispose(); $open = $true } catch { \"OPEN_FAILED $($_.Exception.Message)\" }\n"
                "$gcHeld = $noGc -and ([System.Runtime.GCSettings]::LatencyMode -eq [System.Runtime.GCLatencyMode]::NoGCRegion)\n"
                "if ($gcHeld) { [GC]::EndNoGCRegion() }\n"
                "$evt.Dispose()\n"
                "\"RESULT threw=$threw open=$open nogc=$gcHeld\"\n", encoding="utf-8")
            proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(script)], capture_output=True, text=True,
                                  timeout=60, env=dict(os.environ, LOCK_DEST=str(Path(tmp) / "out" / "pkg")))
            out = proc.stdout + proc.stderr
            self.assertEqual(proc.returncode, 0, out)
            self.assertIn("RESULT threw=True", proc.stdout, f"non-vacuity: the mutex fault was not injected: {out}")
            self.assertIn("RESULT threw=True open=True", proc.stdout, f"the exclusive lock stream leaked past the mutex fault: {out}")
            self.assertIn("nogc=True", proc.stdout, f"non-vacuity: a GC ran between the fault and the reopen: {out}")

    @unittest.skipUnless(os.name == "nt", "Windows lock helper")
    def test_two_invocations_in_one_process_get_separate_scratch_dirs(self):
        """adversary b32ea695 A2 (RED on b32ea695): two runspaces of one pwsh share $PID and the tag, so the scratch build and
        launch-probe dirs must also carry a per-invocation part; the script's own assignment lines, run twice in one session,
        name different directories."""
        build = (ROOT / "tools/build-release.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        lines = build.split("\n")
        wanted = [ln for ln in lines if ln.startswith(("$runNonce = ", "$bd  = ", "$probeDir = "))]
        self.assertTrue(any(ln.startswith("$bd  = ") for ln in wanted) and any(ln.startswith("$probeDir = ") for ln in wanted), wanted)
        body = "\n".join(wanted)
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "scratch_names.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n$tag = '0123456789ab'\n"
                "foreach ($run in 1, 2) {\n" + body + "\n\"NAMES $bd|$probeDir\"\n}\n", encoding="utf-8")
            proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(script)], capture_output=True, text=True, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            names = [ln[len("NAMES "):].split("|") for ln in proc.stdout.splitlines() if ln.startswith("NAMES ")]
            self.assertEqual(len(names), 2, proc.stdout)
            self.assertNotEqual(names[0][0], names[1][0], f"two invocations share the scratch build dir: {names}")
            self.assertNotEqual(names[0][1], names[1][1], f"two invocations share the launch-probe dir: {names}")

    @unittest.skipUnless(os.name == "nt", "Windows junctions and lock helper")
    def test_an_out_root_junction_repointed_after_the_lock_never_moves_the_package(self):
        """adversary 0f93efd6 A1 (RED on 0f93efd6): -OutRoot is a junction to A when the lock is taken; it is repointed to
        B right after acquisition (B is another builder's locked package parent). This script's own code from the lock
        acquisition through the package-directory resolution must keep publishing into A, the directory the lock is keyed
        by, and never create or resolve the package under B."""
        build = (ROOT / "tools/build-release.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        lock_src = build[build.index("function Enter-BuildPackageLock"):build.index("$dest = Join-Path $OutRoot $tag")]
        acquire = build[build.index("$pkgLock = Enter-BuildPackageLock -DestPath $dest"):
                        build.index("$null = Register-EngineEvent -SourceIdentifier PowerShell.Exiting")]
        resolve = build[build.index("$null = Register-EngineEvent -SourceIdentifier PowerShell.Exiting"):
                        build.index("# This tag may already have a successful release.")]
        ok_line = build.index('Write-Host "    embedded-SHA==HEAD:')
        epilogue = build[build.index("\n", ok_line) + 1:build.rindex("if (-not $shaOk -or -not $stampDirtyOk) { exit 6 }")]
        with tempfile.TemporaryDirectory() as tmp:
            real_a, real_b, alias = Path(tmp) / "A", Path(tmp) / "B", Path(tmp) / "out-current"
            real_a.mkdir()
            real_b.mkdir()
            subprocess.run(["cmd", "/c", "mklink", "/J", str(alias), str(real_a)], capture_output=True, check=True)
            harness = Path(tmp) / "harness.ps1"
            harness.write_text(
                "$ErrorActionPreference = 'Stop'\n" + lock_src + "\n"
                "$dest = Join-Path $env:OUT_ROOT 'pkg'\n" + acquire + "\n"
                "cmd /c rmdir \"$env:OUT_ROOT\" | Out-Null\n"
                "cmd /c mklink /J \"$env:OUT_ROOT\" \"$env:B_ROOT\" | Out-Null\n"
                + resolve + "\n"
                "'DEST=' + $dest\n" + epilogue + "\n", encoding="utf-8")
            proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], capture_output=True,
                                  text=True, timeout=120,
                                  env=dict(os.environ, OUT_ROOT=str(alias), B_ROOT=str(real_b)))
            out = proc.stdout + proc.stderr
            self.assertEqual(proc.returncode, 0, out)
            self.assertEqual(os.path.realpath(alias), os.path.realpath(real_b), "the junction was not repointed")
            dest = next(l[len("DEST="):].strip() for l in proc.stdout.splitlines() if l.startswith("DEST="))
            self.assertEqual(os.path.normcase(os.path.realpath(dest)), os.path.normcase(os.path.realpath(real_a / "pkg")), out)
            self.assertTrue((real_a / "pkg").is_dir(), out)
            self.assertFalse((real_b / "pkg").exists(), out)

    @unittest.skipUnless(os.name == "nt", "Windows lock helper (kernel32 bounded I/O worker)")
    def test_an_in_process_early_exit_releases_the_package_lock_and_the_same_session_reacquires_it(self):
        """Grok ask 7875742249 G1 (PR 1098 r3; RED on 535e2d4c, whose script-scope trap never runs on `exit`): THIS script's
        own lock prologue (acquire through the start of the guarded region) and epilogue (the release after the manifest)
        wrap a body that ends with a typed `exit 6/7/9/10` or a throw and calls NO Clear-BuildPackageLock, so only the
        structural release is exercised. One pwsh session runs `& harness` once per case: each case must leave the lock
        released, and each next case reacquires the same package lock in that same session."""
        build = (ROOT / "tools/build-release.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        lock_src = build[build.index("function Enter-BuildPackageLock"):build.index("$dest = Join-Path $OutRoot $tag")]
        prologue = build[build.index("$pkgLock = Enter-BuildPackageLock -DestPath $dest"):
                         build.index("New-Item -ItemType Directory -Force -Path $dest | Out-Null")]
        ok_line = build.index('Write-Host "    embedded-SHA==HEAD:')
        epilogue = build[build.index("\n", ok_line) + 1:build.rindex("if (-not $shaOk -or -not $stampDirtyOk) { exit 6 }")]
        self.assertIn("Exit-BuildPackageLock -LockState $pkgLock", epilogue)
        with tempfile.TemporaryDirectory() as tmp:
            harness = Path(tmp) / "harness.ps1"
            harness.write_text(
                "$ErrorActionPreference = 'Stop'\n" + lock_src + "\n"
                "$dest = $env:LOCK_DEST\n" + prologue + "\n"
                "$global:probeLock = $pkgLock\n"
                "if ($env:BODY -eq 'throw') { throw 'early failure' }\n"
                "exit ([int]$env:EXIT_CODE)\n" + epilogue + "\n", encoding="utf-8")
            driver = Path(tmp) / "driver.ps1"
            driver.write_text(
                "foreach ($case in @('exit:6', 'exit:7', 'exit:9', 'exit:10', 'throw:0', 'exit:8')) {\n"
                "    $kind, $code = $case.Split(':')\n"
                "    $env:BODY = $kind; $env:EXIT_CODE = $code; $global:probeLock = $null; $global:LASTEXITCODE = 0\n"
                "    try { & $env:HARNESS } catch { }\n"
                "    $rc = $LASTEXITCODE\n"
                "    $l = $global:probeLock\n"
                "    $released = ($null -ne $l) -and (-not $l.held) -and ($null -eq $l.mutex)\n"
                "    \"CASE $case rc=$rc acquired=$($null -ne $l) released=$released\"\n"
                "    if (-not $released) { break }\n"
                "}\n"
                "'DRIVER_DONE'\n", encoding="utf-8")
            proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(driver)], capture_output=True,
                                  text=True, timeout=180,
                                  env=dict(os.environ, HARNESS=str(harness), LOCK_DEST=str(Path(tmp) / "out" / "pkg")))
            out = proc.stdout + proc.stderr
            self.assertIn("DRIVER_DONE", out)
            for case, rc in (("exit:6", 6), ("exit:7", 7), ("exit:9", 9), ("exit:10", 10), ("exit:8", 8)):
                self.assertIn(f"CASE {case} rc={rc} acquired=True released=True", out, out)
            self.assertIn("CASE throw:0 rc=0 acquired=True released=True", out, out)

    def test_bounded_io_creates_no_undisposed_event(self):
        """Grok G3: RunBoundedIo allocates no wait handle it cannot dispose race-free (none at all)."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        body = build[build.index("private static T RunBoundedIo<T>"):build.index("public static string[] PrepareLockTarget")]
        self.assertNotIn("handleReady", body)
        self.assertNotIn("ManualResetEvent", body)
        self.assertNotIn("AutoResetEvent", body)
        self.assertIn("th.Join(waitMs)", body)
        self.assertIn("lock (handleGate)", body)

    def test_adversary_r1_lock_and_stamp_pins(self):
        """adversary pass on 4b245087 (A1 A2 A4 A5 A7 A8): structural pins, RED on 4b245087."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        body = build[build.index("private static T RunBoundedIo<T>"):build.index("public static string[] PrepareLockTarget")]
        caller = body[body.index("th.Start();"):]
        # A1: the timed-out caller never blocks on the worker's gate.
        self.assertIn("Monitor.TryEnter(handleGate)", caller)
        self.assertNotIn("lock (handleGate)", caller)
        # A2: the Join wait is re-derived from the absolute deadline after the thread starts.
        self.assertLess(caller.index("remTicks = deadlineTicks - System.Diagnostics.Stopwatch.GetTimestamp();"),
                        caller.index("th.Join(waitMs)"))
        self.assertNotIn("[int][Math]::Max(0, ([long]($deadlineTicks", build)
        # A4: the package directory is created only after the lock is held.
        self.assertLess(build.index("$pkgLock = Enter-BuildPackageLock -DestPath $dest"),
                        build.index("New-Item -ItemType Directory -Force -Path $dest"))
        # A5: a late mutex acquisition is released before it is refused.
        late = build[build.index("$mutex.WaitOne("):build.index("catch [System.Threading.AbandonedMutexException]")]
        self.assertIn("ReleaseMutex()", late)
        # A7: the app and oracle stamps' dirty bit must equal the release's dirty verdict.
        self.assertIn("$stampDirtyOk = ($stampDirty -eq [int]$dirty)", build)
        self.assertIn("if (-not $shaOk -or -not $stampDirtyOk) { exit 6 }", build)
        self.assertIn("[int]$oracleStamp.Groups[2].Value -ne [int]$dirty", build)
        # A8: per-process scratch dirs.
        # PR 1098 r4 (adversary b32ea695 A2): per invocation, not only per process (two runspaces share $PID).
        self.assertIn('("mlvbuild-" + $tag + "-" + $PID + "-" + $runNonce)', build)
        self.assertIn('("mlvprobe-" + $tag + "-" + $PID + "-" + $runNonce)', build)

    @unittest.skipUnless(os.name == "nt", "native git.cmd stand-in")
    def test_failed_git_status_is_dirty_unknown_never_clean(self):
        """Grok G4 sibling: build-release.ps1 refuses (exit 5) a tree whose git status failed, like a dirty tree."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        block = build[build.index("$head  = (& git -C $SourceRoot rev-parse HEAD"):build.index("$tag = $head.Substring")]
        # adversary A6 (r1): the reset of an inherited native-error preference sits just above the git calls.
        reset = "$PSNativeCommandUseErrorActionPreference = $false\n"
        if reset in build:
            block = reset + block
        with tempfile.TemporaryDirectory() as tmp:
            write_fake_native_git(Path(tmp), "a" * 40)
            script = Path(tmp) / "status_probe.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                "$PSNativeCommandUseErrorActionPreference = $true\n"
                "$env:PATH = $env:FAKE_GIT_DIR + ';' + $env:PATH\n"
                "$SourceRoot = 'C:\\nowhere'\n"
                "$AllowDirty = [bool][int]$env:ALLOW_DIRTY\n"
                + block + "\n'dirty=' + $dirty\n'describe=' + $describe\nexit 0\n", encoding="utf-8")
            # adversary 0c125ea4 A5: a describe that ALSO fails never preempts the typed exit 5.
            for rc, out, allow, want_rc, want_dirty, describe_rc in (
                    ("128", "", "0", 5, None, ""), ("128", "", "1", 0, "True", ""), ("128", "", "0", 5, None, "128"),
                    ("0", "", "0", 0, "False", ""), ("0", " M x.txt", "0", 5, None, ""), ("0", " M x.txt", "1", 0, "True", "")):
                with self.subTest(status_rc=rc, out=out, allow_dirty=allow, describe_rc=describe_rc):
                    env = dict(os.environ, STATUS_RC=rc, STATUS_OUT=out, ALLOW_DIRTY=allow, FAKE_GIT_DIR=tmp)
                    env.pop("DESCRIBE_RC", None)
                    if describe_rc:
                        env["DESCRIBE_RC"] = describe_rc
                    proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(script)],
                                          capture_output=True, text=True, timeout=60, env=env)
                    self.assertEqual(proc.returncode, want_rc, proc.stdout + proc.stderr)
                    if want_dirty is not None:
                        self.assertIn(f"dirty={want_dirty}", proc.stdout)
                        self.assertIn("describe=" + "a" * 40 + ("-dirty" if want_dirty == "True" else ""), proc.stdout)

    @unittest.skipUnless(os.name == "nt", "native git.cmd stand-in")
    def test_stamp_generators_read_a_failed_git_status_as_dirty_unknown(self):
        """adversary dc0923dc A2 (tests/pipeline/pipeline_tests.pro, the oracle stamp) and A3 (tools/gen-buildinfo.ps1, the app
        stamp), RED on dc0923dc: a git status that FAILS stamps dirty=1, never a clean stamp. The oracle is
        dirty = (status exit != 0) or (status printed anything), checked over every status exit/output pair below."""
        cases = [(rc, out) for rc in ("0", "1", "128") for out in ("", " M x.txt")]
        with tempfile.TemporaryDirectory() as tmp:
            write_fake_native_git(Path(tmp), "a" * 40)
            base_env = dict(os.environ, PATH=tmp + os.pathsep + os.environ.get("PATH", ""))
            for rc, out in cases:
                want = 1 if (rc != "0" or out) else 0
                with self.subTest(generator="gen-buildinfo.ps1", status_rc=rc, out=out):
                    header = Path(tmp) / f"buildinfo-{rc}-{len(out)}.h"
                    proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(ROOT / "tools/gen-buildinfo.ps1"),
                                           "-SrcRoot", "C:\\nowhere", "-OutHeader", str(header)], capture_output=True, text=True,
                                          timeout=60, env=dict(base_env, STATUS_RC=rc, STATUS_OUT=out))
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    self.assertIn(f"MLVAPP_BUILDSTAMP_v1|sha={'a' * 40}|dirty={want}", header.read_text(encoding="ascii"))
            qmake = shutil.which("qmake") or next((q for q in (r"C:\Qt\6.10.2\mingw_64\bin\qmake.exe",) if Path(q).is_file()), None)
            if qmake is None:
                return
            pro = (ROOT / "tests/pipeline/pipeline_tests.pro").read_text(encoding="utf-8").replace("\r\n", "\n")
            block = pro[pro.index("win32 {\n    MLV_SHA"):pro.index('DEFINES += "MLVAPP_BUILD_SHA=')]
            probe = Path(tmp) / "probe.pro"
            probe.write_text("TEMPLATE = aux\nREPO_ROOT = C:/nowhere\n" + block +
                             "message(PROBE sha=$$MLV_SHA dirty=$$MLV_DIRTY)\n", encoding="utf-8")
            for rc, out in cases:
                want = 1 if (rc != "0" or out) else 0
                with self.subTest(generator="pipeline_tests.pro", status_rc=rc, out=out):
                    proc = subprocess.run([qmake, str(probe), "-o", str(Path(tmp) / "probe.mk")], capture_output=True,
                                          text=True, timeout=120, cwd=tmp, env=dict(base_env, STATUS_RC=rc, STATUS_OUT=out))
                    self.assertIn(f"PROBE sha={'a' * 40} dirty={want}", proc.stdout + proc.stderr)

    @unittest.skipUnless(os.name == "nt", "Windows post-link command")
    def test_test_runtime_post_link_keeps_paths_with_spaces_whole(self):
        """adversary 0f93efd6 A2 (RED on 0f93efd6): the oracle (and console) test build's post-link deploy passes the deploy
        script and -QtBinDir as ONE argument each, so -QtBin 'C:\\Qt Kits\\...' or a source tree under a path with a space
        never splits. Real qmake expands each .pro's own post-link line with a spaced kit and a spaced script path."""
        import shlex
        qmake = shutil.which("qmake") or next((q for q in (r"C:\Qt\6.10.2\mingw_64\bin\qmake.exe",) if Path(q).is_file()), None)
        if qmake is None:
            self.skipTest("qmake not available")
        kit = "C:/Qt Kits/6.10.2/mingw_64/bin"
        script = "C:/src tree/tools/testing/deploy-windows-test-runtime.ps1"
        for rel in ("tests/pipeline/pipeline_tests.pro", "tests/console/console_tests.pro"):
            with self.subTest(pro=rel), tempfile.TemporaryDirectory() as tmp:
                pro = (ROOT / rel).read_text(encoding="utf-8").replace("\r\n", "\n")
                line = next(l for l in pro.split("\n") if l.lstrip().startswith("QMAKE_POST_LINK += powershell.exe"))
                line = line.replace("$$[QT_INSTALL_BINS]", "$$FAKE_BINS")
                probe = Path(tmp) / "probe.pro"
                probe.write_text("TEMPLATE = aux\n"
                                 f"FAKE_BINS = $$clean_path(\"{kit}\")\n"
                                 f"WINDOWS_TEST_RUNTIME_DEPLOY = $$clean_path(\"{script}\")\n"
                                 + line.strip() + "\nmessage(POSTLINK=$$QMAKE_POST_LINK)\n", encoding="utf-8")
                proc = subprocess.run([qmake, str(probe), "-o", str(Path(tmp) / "probe.mk")], capture_output=True, text=True,
                                      timeout=120, cwd=tmp)
                out = proc.stdout + proc.stderr
                self.assertIn("POSTLINK=", out, out)
                cmd = out[out.index("POSTLINK=") + len("POSTLINK="):].split("\n")[0].strip()
                tokens = shlex.split(cmd, posix=True)
                self.assertEqual(tokens[tokens.index("-File") + 1].replace("\\", "/"), script, cmd)
                self.assertEqual(tokens[tokens.index("-QtBinDir") + 1].replace("\\", "/"), kit, cmd)

    @unittest.skipUnless(os.name == "nt", "drive-root lock key")
    def test_lock_key_of_a_package_under_a_drive_root_is_absolute(self):
        """adversary 0c125ea4 A1: C:\\<new tag> keys its lock under C:\\, never under the current directory."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        start = _lock_helper_source_start(build)
        src = build[start:build.index('\n"@', start)]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "k.cs").write_text(src, encoding="utf-8")
            script = Path(tmp) / "key.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                "Add-Type -TypeDefinition ([IO.File]::ReadAllText($env:K_CS))\n"
                "[IO.Directory]::SetCurrentDirectory($env:K_CWD); Set-Location -LiteralPath $env:K_CWD\n"
                "$t = $false\n"
                "$d = [Diagnostics.Stopwatch]::GetTimestamp() + 20 * [Diagnostics.Stopwatch]::Frequency\n"
                "$p = [MLVBuildReleaseFinalPath]::PrepareLockTarget($env:K_DEST, $d, [ref]$t)\n"
                "'LOCK=' + $p[0]\n", encoding="utf-8")
            drive = Path(tmp).anchor  # e.g. C:\
            dest = drive + "mlv-r1-a1-" + Path(tmp).name + "-absent"
            self.assertFalse(Path(dest).exists())
            proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(script)],
                                  capture_output=True, text=True, timeout=60,
                                  env=dict(os.environ, K_CS=str(Path(tmp) / "k.cs"), K_DEST=dest, K_CWD=tmp))
            self.assertEqual(proc.returncode, 0, proc.stderr)
            lock = [l for l in proc.stdout.splitlines() if l.startswith("LOCK=")][0][5:]
            self.assertEqual(os.path.dirname(lock).rstrip("\\").lower() + "\\", drive.lower(), lock)
            self.assertFalse(Path(dest).exists())
    @unittest.skipUnless(os.name == "nt", "Windows publication handles")
    def test_manifest_refuses_late_plugin_removal_or_rewrite(self):
        with tempfile.TemporaryDirectory() as tmp:
            package = Path(tmp) / "test-tag"
            package.mkdir()
            target = package / "platforms"
            target.mkdir()
            script = package / "publish.ps1"
            build = (ROOT / "tools/build-release.ps1").read_text()
            # PR 1098 r3 (adversary 0f93efd6 A1): $dest is the lock's canonical target now; the harness sets it itself.
            begin = build.index("$priorManifest = Join-Path $dest 'build-manifest.json'")
            mutate = build.index("$destExe = Join-Path", begin)
            start = build.index("$ffmpegHold = Open-PinnedFileHold")
            end = build.index('Write-Host "OK -> $destExe"', start)
            script.write_text(r"""
$ErrorActionPreference = 'Stop'
$SourceRoot = $env:REPO
Import-Module (Join-Path $SourceRoot 'tools/release-runtime-admission.psm1') -Force
$dest = $PSScriptRoot
$OutRoot = Split-Path $dest
$tag = 'test-tag'
""" + build[begin:mutate] + r"""
$ffmpegExePath = Join-Path $dest 'ffmpeg.exe'
$deploy = @{ ffmpegExe = @{sha256=(Get-FileHash $ffmpegExePath).Hash; bytes=3}; qtPlatforms=@{} }
foreach ($name in 'windows','offscreen') {
    $file = Join-Path $dest "platforms/q$name.dll"
    $deploy.qtPlatforms[$name] = (Get-FileHash $file).Hash
    if ($env:REMOVE_PLUGIN -eq $name) { [IO.File]::Delete($file) }
    if ($env:REPLACE_PLUGIN -eq $name) { [IO.File]::WriteAllText($file, 'bad') }
}
if ($env:REMOVE_PLUGIN -eq 'ffmpeg') { [IO.File]::Delete($ffmpegExePath) }
$manifest = @{ deploy = $deploy }
""" + build[start:end])
            manifest = package / "build-manifest.json"
            for remove, replace in (("offscreen", ""), ("windows", ""), ("", "windows"),
                                    ("", "offscreen"), ("ffmpeg", ""), ("", "")):
                with self.subTest(remove=remove, replace=replace):
                    for name in ("windows", "offscreen"):
                        (target / f"q{name}.dll").write_bytes(b"kit")
                    (package / "ffmpeg.exe").write_bytes(b"ffx")
                    manifest.write_text('{"selfContained":true}')
                    proc = subprocess.run(["pwsh", "-NoProfile", "-File", str(script)], capture_output=True,
                                          timeout=25, env=dict(os.environ, REPO=str(ROOT),
                                          REMOVE_PLUGIN=remove, REPLACE_PLUGIN=replace))
                    expected = not (remove or replace)
                    self.assertEqual(manifest.is_file(), expected, proc.stderr)
                    self.assertEqual(proc.returncode == 0, expected, proc.stderr)
                    if expected:
                        self.assertIn('qtPlatforms', manifest.read_text(encoding='utf-8-sig'))

    def test_rebuild_with_another_kit_replaces_the_stale_offscreen_plugin(self):
        """adversary 6f597941 A4: kit A's qoffscreen.dll left by an earlier release of the tag is replaced by kit B's on the
        rebuild (RED on 2867d664: the helper refused it and build-release.ps1 exited 7 after the old manifest was retired).
        A second rebuild is a no-op, no staged temp file is left, and a target that cannot be replaced still fails."""
        with tempfile.TemporaryDirectory() as tmp:
            kit_b = Path(tmp) / "kit-b"
            package = Path(tmp) / "pkg"
            source = kit_b / "plugins" / "platforms"
            target = package / "platforms"
            for d in (source, target, kit_b / "bin"):
                d.mkdir(parents=True)
            script = ROOT / "tools" / "Install-QtProfilePlatform.ps1"

            def launch():
                return subprocess.run(["pwsh", "-NoProfile", "-File", str(script), "-QtBin", str(kit_b / "bin"),
                                       "-Package", str(package)], capture_output=True, text=True, timeout=30)

            (source / "qwindows.dll").write_bytes(b"windows-B")
            (source / "qoffscreen.dll").write_bytes(b"offscreen-B")
            (target / "qwindows.dll").write_bytes(b"windows-B")      # windeployqt refreshed it from kit B
            (target / "qoffscreen.dll").write_bytes(b"offscreen-A")  # kit A's, left by the earlier release
            for attempt in (1, 2):
                with self.subTest(rebuild=attempt):
                    proc = launch()
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"offscreen-B")
                    self.assertEqual(sorted(p.name for p in target.iterdir()), ["qoffscreen.dll", "qwindows.dll"])
            (target / "qoffscreen.dll").unlink()
            (target / "qoffscreen.dll").mkdir()
            proc = launch()
            self.assertNotEqual(proc.returncode, 0, "a target that cannot be replaced must still fail")
            self.assertEqual(sorted(p.name for p in target.iterdir()), ["qoffscreen.dll", "qwindows.dll"])

    def test_a_linked_offscreen_plugin_is_replaced_by_a_regular_file(self):
        """adversary b32ea695 A6 (RED on b32ea695): on a rebuild, qoffscreen.dll is a symbolic link to the active kit's exact
        plugin, so its hash matches through the link. The installer must still replace the link with a regular file (the
        publication hold refuses any reparse entry), and the result is the kit's bytes."""
        with tempfile.TemporaryDirectory() as tmp:
            kit = Path(tmp) / "kit"
            package = Path(tmp) / "pkg"
            source = kit / "plugins" / "platforms"
            target = package / "platforms"
            for d in (source, target, kit / "bin"):
                d.mkdir(parents=True)
            (source / "qwindows.dll").write_bytes(b"windows-K")
            (source / "qoffscreen.dll").write_bytes(b"offscreen-K")
            (target / "qwindows.dll").write_bytes(b"windows-K")
            try:
                os.symlink(source / "qoffscreen.dll", target / "qoffscreen.dll")
            except OSError as exc:
                self.skipTest(f"cannot create a file symlink here: {exc}")
            script = ROOT / "tools" / "Install-QtProfilePlatform.ps1"
            proc = subprocess.run(["pwsh", "-NoProfile", "-File", str(script), "-QtBin", str(kit / "bin"),
                                   "-Package", str(package)], capture_output=True, text=True, timeout=30)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertFalse((target / "qoffscreen.dll").is_symlink(), "the linked plugin was left in place")
            self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"offscreen-K")
            self.assertEqual((source / "qoffscreen.dll").read_bytes(), b"offscreen-K", "the kit's own plugin was changed")
            self.assertEqual(sorted(p.name for p in target.iterdir()), ["qoffscreen.dll", "qwindows.dll"])

    def test_only_matched_plugins_can_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            kit = Path(tmp) / "a kit"
            package = Path(tmp) / "app"
            source = kit / "plugins" / "platforms"
            target = package / "platforms"
            for d in (source, target, kit / "bin"):
                d.mkdir(parents=True)
            script = ROOT / "tools" / "Install-QtProfilePlatform.ps1"

            def launch():
                return subprocess.run(["pwsh", "-NoProfile", "-File", str(script),
                                       "-QtBin", str(kit / "bin"), "-Package", str(package)],
                                      capture_output=True, timeout=20).returncode

            for d in (source, target):
                (d / "qwindows.dll").write_bytes(b"windows")
            self.assertNotEqual(launch(), 0)
            (source / "qoffscreen.dll").write_bytes(b"offscreen")
            self.assertEqual(launch(), 0)
            self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"offscreen")
            (target / "qoffscreen.dll").unlink()
            # PowerShell provider cwd and .NET's process cwd can differ.
            subprocess.run(["pwsh", "-NoProfile", "-Command",
                            "Set-Location -LiteralPath $env:CASE_ROOT; "
                            "& $env:DEPLOY -QtBin './a kit/bin' -Package ./app"],
                           env=dict(os.environ, CASE_ROOT=tmp, DEPLOY=str(script)),
                           capture_output=True, check=True, timeout=20)
            self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"offscreen")
            self.assertEqual(launch(), 0)
            (target / "qwindows.dll").write_bytes(b"wrong")
            self.assertNotEqual(launch(), 0)
            (target / "qwindows.dll").write_bytes(b"windows")
            # PR 1098 r2 (adversary 6f597941 A4): a stale offscreen plugin is replaced from the active kit, never refused.
            (target / "qoffscreen.dll").write_bytes(b"wrong")
            self.assertEqual(launch(), 0)
            self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"offscreen")
            build = (ROOT / "tools/build-release.ps1").read_text()
            self.assertLess(build.index("Install-QtProfilePlatform.ps1"),
                            build.index("Start-Process -FilePath $destExe"))
            self.assertIn("ResolveLinkTarget", build)
            self.assertIn("--long --abbrev=40", build)
            if os.name == "nt":
                real_root = Path(tmp) / "real-out"
                real_root.mkdir()
                junc_root = Path(tmp) / "junc-out"
                subprocess.run(["cmd", "/c", "mklink", "/J", str(junc_root), str(real_root)],
                               capture_output=True, check=True)
                self.assertEqual(os.path.realpath(junc_root / "pkg"), os.path.realpath(real_root / "pkg"))
                lock_src = build[build.index("function Enter-BuildPackageLock"):build.index("$dest = Join-Path $OutRoot $tag")]
                probe_ps1 = Path(tmp) / "lock_probe.ps1"
                probe_ps1.write_text(
                    lock_src + "\n"
                    "$l = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                    "if (-not $l.held) { throw 'lock not held' }\n"
                    "if ($env:RELEASING_FLAG -and -not (Test-Path -LiteralPath $env:RELEASING_FLAG)) { throw 'contender acquired before holder released' }\n"
                    "Exit-BuildPackageLock -LockState $l\n",
                    encoding="utf-8",
                )
                subprocess.run(["pwsh", "-NoProfile", "-File", str(probe_ps1)],
                               env=dict(os.environ, LOCK_DEST=str(junc_root / "pkg")),
                               capture_output=True, check=True, timeout=20)
                hold_ps1 = Path(tmp) / "lock_hold.ps1"
                hold_ps1.write_text(
                    lock_src + "\n"
                    "$l = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                    "if (-not $l.held) { throw 'holder failed' }\n"
                    "Set-Content -LiteralPath $env:READY_FLAG -Value 'held'\n"
                    "Start-Sleep -Milliseconds 3500\n"
                    "Set-Content -LiteralPath $env:RELEASING_FLAG -Value 'releasing'\n"
                    "Exit-BuildPackageLock -LockState $l\n",
                    encoding="utf-8",
                )
                ready_flag = Path(tmp) / "held.flag"
                releasing_flag = Path(tmp) / "releasing.flag"
                holder = subprocess.Popen(
                    ["pwsh", "-NoProfile", "-File", str(hold_ps1)],
                    env=dict(os.environ, LOCK_DEST=str(real_root / "pkg"),
                             READY_FLAG=str(ready_flag), RELEASING_FLAG=str(releasing_flag)),
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                )
                try:
                    for _ in range(100):
                        if ready_flag.exists():
                            break
                        time.sleep(0.05)
                    self.assertTrue(ready_flag.exists(), "holder did not acquire lock")
                    subprocess.run(["pwsh", "-NoProfile", "-File", str(probe_ps1)],
                                   env=dict(os.environ, LOCK_DEST=str(junc_root / "pkg"),
                                            RELEASING_FLAG=str(releasing_flag)),
                                   capture_output=True, check=True, timeout=20)
                finally:
                    holder.wait(timeout=20)
                    self.assertEqual(holder.returncode, 0)
            pre_lock = build[:build.index("function Enter-BuildPackageLock")]
            self.assertNotIn("Clear-BuildPackageLock", pre_lock)
            post_lock = build[build.index("function Clear-BuildPackageLock"):build.rindex("Exit-BuildPackageLock -LockState $pkgLock")]
            for m in re.finditer(r"(?m)^[^#\n]*\bexit\s+\d+\b", post_lock):
                preceding = post_lock[max(0, m.start() - 280):m.start()]
                self.assertIn("Clear-BuildPackageLock", preceding, f"missing Clear-BuildPackageLock before {m.group(0)}")
            self.assertIn("if (!Directory.Exists(cur)) {\n                    if (expired()) return null;\n                    if (!File.Exists(cur)) continue;", build.replace("\r\n", "\n"))

    @unittest.skipUnless(os.name == "nt", "Windows lock helper")
    def test_r150_sol_package_lock_bounds_compile_and_slices_mutex_wait(self):
        """sol r149 B-01/DC-02/TB-01 + luna r150 A1: Enter-BuildPackageLock must check $deadlineTicks
        before compiling the helper in a detached runspace whose killable child pwsh is waited in
        <=200ms slices (no synchronous Process.Start or post-deadline WaitForExit(1000) on the caller),
        and must slice mutex.WaitOne instead of passing one stale remaining-ms sample."""
        build = (ROOT / "tools/build-release.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        lock_src = build[build.index("function Enter-BuildPackageLock"):build.index("$dest = Join-Path $OutRoot $tag")]
        self.assertIn("if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks)", lock_src)
        self.assertIn("$compilePs.BeginInvoke()", lock_src)
        self.assertIn("[System.Threading.WaitHandle]::WaitAny($waitHandles, [Math]::Min(200, $remMs))", lock_src)
        self.assertIn("$proc.Kill($true)", lock_src)
        self.assertNotIn("WaitForExit(1000)", lock_src)
        # luna r151 A1: all cold-compile filesystem I/O (dir create, writes, dll read) must live inside AddScript.
        before_rs = "\n".join(ln for ln in lock_src[lock_src.index("if (-not $lockType) {"):lock_src.index("$compilePs.AddScript({")].splitlines() if not ln.lstrip().startswith("#"))
        after_rs = "\n".join(ln for ln in lock_src[lock_src.index("$ar = $compilePs.BeginInvoke()"):lock_src.index("if (-not $lockType) { throw")].splitlines() if not ln.lstrip().startswith("#"))
        for fs_call in ("New-Item", "WriteAllText", "ReadAllBytes", "Remove-Item"):
            self.assertNotIn(fs_call, before_rs, f"caller-thread {fs_call} before BeginInvoke")
            self.assertNotIn(fs_call, after_rs, f"caller-thread {fs_call} after BeginInvoke")
        self.assertIn("$sliceMs = [Math]::Min(200, $remMs)", lock_src)
        self.assertIn("if ($mutex.WaitOne($sliceMs))", lock_src)
        self.assertNotIn("WaitOne([TimeSpan]::FromMilliseconds($remMs))", lock_src)
        expired_src = lock_src.replace("$budgetMs = 600000", "$budgetMs = 0", 1)
        self.assertNotEqual(expired_src, lock_src, "probe drift: $budgetMs = 600000 not found")
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "expired_budget.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                + expired_src + "\n"
                "$l = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                "\"HELD=$($l.held)\"\n",
                encoding="utf-8",
            )
            proc = subprocess.run(
                ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(script)],
                capture_output=True, text=True, timeout=30,
                env=dict(os.environ, LOCK_DEST=str(Path(tmp) / "out" / "pkg")),
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("HELD=False", proc.stdout, proc.stdout + proc.stderr)
            # Short budget during cold compile must time out cleanly within a tight bound.
            short_src = lock_src.replace("$budgetMs = 600000", "$budgetMs = 150", 1)
            short_script = Path(tmp) / "short_budget.ps1"
            short_script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                + short_src + "\n"
                "$sw = [System.Diagnostics.Stopwatch]::StartNew()\n"
                "$l = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                "$sw.Stop()\n"
                "\"HELD=$($l.held) MS=$($sw.ElapsedMilliseconds)\"\n",
                encoding="utf-8",
            )
            t0 = time.monotonic()
            proc2 = subprocess.run(
                ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(short_script)],
                capture_output=True, text=True, timeout=30,
                env=dict(os.environ, LOCK_DEST=str(Path(tmp) / "out2" / "pkg")),
            )
            elapsed = time.monotonic() - t0
            self.assertEqual(proc2.returncode, 0, proc2.stdout + proc2.stderr)
            self.assertIn("HELD=False", proc2.stdout, proc2.stdout + proc2.stderr)
            self.assertLess(elapsed, 15.0, f"short-budget compile waited too long: {elapsed:.2f}s {proc2.stdout}")

    @unittest.skipUnless(os.name == "nt", "Windows lock helper")
    def test_r155_mutex_wait_boundary_sweep_and_compile_error_surface(self):
        """sol r154 TB-01 + opus r154 H1/B2: sweep held named mutex across 199/200/201 ms budgets
        (expecting held=False once expired and held=True when released inside budget), and confirm
        an invalid PwshExe fails immediately with a compile error rather than spinning until timeout."""
        build = (ROOT / "tools/build-release.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        lock_src = build[build.index("function Enter-BuildPackageLock"):build.index("$dest = Join-Path $OutRoot $tag")]
        # Verify HadErrors is not tripped by best-effort Remove-Item and worker catches startup errors.
        self.assertIn("if (-not $compileOut.Count)", lock_src)
        self.assertNotIn("if ($compilePs.HadErrors -or -not $compileOut.Count)", lock_src)
        self.assertIn("$ResultSlot.value = $res", lock_src)
        self.assertIn("$ResultSlot.done = $true", lock_src)
        self.assertIn("$DoneEvent.Set()", lock_src)
        self.assertIn("if ($snapDone)", lock_src)
        self.assertIn("catch {\n                    $res = [pscustomobject]@{ ok = $false; timedOut = $false; exitCode = -1; err = $_.Exception.Message; asmBytes = $null }", lock_src)
        with tempfile.TemporaryDirectory() as tmp:
            # 1. Invalid PwshExe must fail fast, not spin until 600 s deadline.
            bad_exe_src = lock_src.replace("$pwshExe = (Get-Process -Id $PID).Path", "$pwshExe = 'Z:\\nonexistent\\pwsh-missing.exe'", 1)
            bad_script = Path(tmp) / "bad_pwsh.ps1"
            bad_script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                + bad_exe_src + "\n"
                "try { $null = Enter-BuildPackageLock -DestPath $env:LOCK_DEST; 'NO_THROW' } catch { \"THREW: $($_.Exception.Message)\" }\n",
                encoding="utf-8",
            )
            t0 = time.monotonic()
            proc = subprocess.run(
                ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(bad_script)],
                capture_output=True, text=True, timeout=25,
                env=dict(os.environ, LOCK_DEST=str(Path(tmp) / "out_bad" / "pkg")),
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("THREW: the package lock helper", proc.stdout, proc.stdout + proc.stderr)
            self.assertLess(time.monotonic() - t0, 15.0)
            # 1b. sol r156 #1: slow cleanup extending past deadline must NOT discard an error published before deadline.
            slow_src = bad_exe_src.replace("$budgetMs = 600000", "$budgetMs = 350", 1).replace(
                "try { $DoneEvent.Set() } catch {}",
                "try { $DoneEvent.Set() } catch {}\n                    Start-Sleep -Milliseconds 1500",
                1,
            )
            slow_script = Path(tmp) / "slow_cleanup.ps1"
            slow_script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                + slow_src + "\n"
                "$swSlow = [Diagnostics.Stopwatch]::StartNew()\n"
                "try { $rSlow = Enter-BuildPackageLock -DestPath $env:LOCK_DEST; \"NO_THROW HELD=$($rSlow.held) MS=$($swSlow.ElapsedMilliseconds)\" } catch { \"THREW_SLOW MS=$($swSlow.ElapsedMilliseconds): $($_.Exception.Message)\" }\n",
                encoding="utf-8",
            )
            proc_slow = subprocess.run(
                ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(slow_script)],
                capture_output=True, text=True, timeout=25,
                env=dict(os.environ, LOCK_DEST=str(Path(tmp) / "out_slow" / "pkg")),
            )
            self.assertEqual(proc_slow.returncode, 0, proc_slow.stdout + proc_slow.stderr)
            m_slow = re.search(r"THREW_SLOW MS=(\d+): the package lock helper", proc_slow.stdout)
            self.assertIsNotNone(m_slow, proc_slow.stdout + proc_slow.stderr)
            self.assertLess(int(m_slow.group(1)), 1200, proc_slow.stdout)
            # 2. Held-mutex boundary sweep (199/200/201 ms budgets while mutex is held) +
            #    before-expiry contended release case (released at ~400 ms inside 1500 ms budget).
            sweep_script = Path(tmp) / "mutex_sweep.ps1"
            sweep_script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                + lock_src + "\n"
                "$warm = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                "if (-not $warm.held) { throw 'warmup failed' }\n"
                "$full = [string]$warm.target\n"
                "Exit-BuildPackageLock -LockState $warm\n"
                "$hash = [BitConverter]::ToString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($full.ToLowerInvariant()))).Replace('-', '').Substring(0, 16)\n"
                "$mName = \"Global\\MLVAppBuildRelease-$hash\"\n"
                "$shortFn = @'\n"
                + "\n".join(ln for ln in lock_src.splitlines()) + "\n"
                "'@\n"
                "$ready = [System.Threading.ManualResetEventSlim]::new($false)\n"
                "$release = [System.Threading.ManualResetEventSlim]::new($false)\n"
                "$holder = [powershell]::Create()\n"
                "$null = $holder.AddScript({ param($Name, $Rdy, $Rel) $mm = [System.Threading.Mutex]::new($false, $Name); $got = $false; try { try { $got = $mm.WaitOne(5000) } catch [System.Threading.AbandonedMutexException] { $got = $true }; if (-not $got) { throw 'holder could not acquire mutex' }; $Rdy.Set(); [void]$Rel.Wait(15000) } finally { if ($got) { try { $mm.ReleaseMutex() } catch {} }; $mm.Dispose() } }).AddArgument($mName).AddArgument($ready).AddArgument($release)\n"
                "$har = $holder.BeginInvoke()\n"
                "if (-not $ready.Wait(5000)) { throw 'holder did not take mutex' }\n"
                "try {\n"
                "  foreach ($b in 199, 200, 201) {\n"
                "    $fn = $shortFn.Replace('$budgetMs = 600000', ('$budgetMs = ' + $b))\n"
                "    . ([scriptblock]::Create($fn))\n"
                "    $sw = [System.Diagnostics.Stopwatch]::StartNew()\n"
                "    $r = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                "    $sw.Stop()\n"
                "    if ($r.held) { Exit-BuildPackageLock -LockState $r }\n"
                "    \"BUDGET=$b HELD=$($r.held) MS=$($sw.ElapsedMilliseconds)\"\n"
                "  }\n"
                "} finally { $release.Set(); try { [void]$holder.EndInvoke($har) } catch {}; $holder.Dispose(); $ready.Dispose(); $release.Dispose() }\n"
                "# Before-expiry contended release case: dot-source first so caller enters WaitOne while holder holds ~600 ms inside a 2000 ms budget.\n"
                "$fnMid = $shortFn.Replace('$budgetMs = 600000', '$budgetMs = 2000')\n"
                ". ([scriptblock]::Create($fnMid))\n"
                "$ready2 = [System.Threading.ManualResetEventSlim]::new($false)\n"
                "$holder2 = [powershell]::Create()\n"
                "$null = $holder2.AddScript({ param($Name, $Rdy) $mm = [System.Threading.Mutex]::new($false, $Name); $got = $false; try { try { $got = $mm.WaitOne(5000) } catch [System.Threading.AbandonedMutexException] { $got = $true }; if (-not $got) { throw 'holder2 could not acquire mutex' }; $Rdy.Set(); Start-Sleep -Milliseconds 600 } finally { if ($got) { try { $mm.ReleaseMutex() } catch {} }; $mm.Dispose() } }).AddArgument($mName).AddArgument($ready2)\n"
                "$har2 = $holder2.BeginInvoke()\n"
                "if (-not $ready2.Wait(5000)) { throw 'holder2 did not take mutex' }\n"
                "$swMid = [System.Diagnostics.Stopwatch]::StartNew()\n"
                "$mid = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                "$swMid.Stop()\n"
                "\"MID HELD=$($mid.held) MS=$($swMid.ElapsedMilliseconds) MUTEX=$([bool]$mid.mutex) STREAM=$([bool]$mid.stream)\"\n"
                "if ($mid.held) { Exit-BuildPackageLock -LockState $mid }\n"
                "try { [void]$holder2.EndInvoke($har2) } catch {}; $holder2.Dispose(); $ready2.Dispose()\n"
                ". ([scriptblock]::Create($shortFn))\n"
                "$after = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                "\"AFTER HELD=$($after.held) MUTEX=$([bool]$after.mutex) STREAM=$([bool]$after.stream) TARGET=$($after.target)\"\n"
                "if ($after.held) { Exit-BuildPackageLock -LockState $after }\n",
                encoding="utf-8",
            )
            proc2 = subprocess.run(
                ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(sweep_script)],
                capture_output=True, text=True, timeout=60,
                env=dict(os.environ, LOCK_DEST=str(Path(tmp) / "out_sweep" / "pkg")),
            )
            self.assertEqual(proc2.returncode, 0, proc2.stdout + proc2.stderr)
            for b in (199, 200, 201):
                m = re.search(rf"BUDGET={b} HELD=False MS=(\d+)", proc2.stdout)
                self.assertIsNotNone(m, proc2.stdout + proc2.stderr)
                ms = int(m.group(1))
                # Must actually wait into the mutex budget and return promptly without huge overrun.
                self.assertGreaterEqual(ms, b - 40, f"BUDGET={b} returned too early ({ms}ms): {proc2.stdout}")
                self.assertLessEqual(ms, b + 500, f"BUDGET={b} overran budget ({ms}ms): {proc2.stdout}")
            m_mid = re.search(r"MID HELD=True MS=(\d+) MUTEX=True STREAM=True", proc2.stdout)
            self.assertIsNotNone(m_mid, proc2.stdout + proc2.stderr)
            self.assertGreaterEqual(int(m_mid.group(1)), 100, f"MID acquired without waiting on contention: {proc2.stdout}")
            self.assertLessEqual(int(m_mid.group(1)), 2000, proc2.stdout)
            self.assertIn("AFTER HELD=True", proc2.stdout, proc2.stdout + proc2.stderr)

    def test_r158_sol_r157_sub_ms_tail_and_post_cancel_published_error(self):
        """sol r157 #1: sub-ms tail spins until deadline and re-checks pre-deadline publication after Cancel()."""
        text = (ROOT / "tools" / "build-release.ps1").read_text(encoding="utf-8")
        self.assertIn(
            "if ([System.Diagnostics.Stopwatch]::GetTimestamp() -lt $deadlineTicks) {\n"
            "                        [System.Threading.Thread]::SpinWait(64)\n"
            "                        continue\n"
            "                    }",
            text,
        )
        self.assertIn(
            "$cts.Cancel()\n"
            "                    [System.Threading.Monitor]::Enter($compileResult.sync)\n"
            "                    try {\n"
            "                        $snapDone = [bool]$compileResult.done\n"
            "                        $snapTicks = [long]$compileResult.publishedTicks\n"
            "                    } finally {\n"
            "                        [System.Threading.Monitor]::Exit($compileResult.sync)\n"
            "                    }\n"
            "                    if ($snapDone -and $snapTicks -gt 0L -and $snapTicks -lt $deadlineTicks) {",
            text,
        )
        # Behavioral check: force $remMs = 0 with a pre-deadline error published right as $cts.Cancel() executes;
        # Enter-BuildPackageLock must throw the real compile error instead of returning held=False (exit 11).
        start = text.index("function Enter-BuildPackageLock")
        end = text.index("\nfunction Exit-BuildPackageLock", start)
        fn = text[start:end]
        fn = fn.replace("$budgetMs = 600000", "$budgetMs = 60000", 1)
        worker_publish = (
            "$ResultSlot.value = $res\n"
            "                        $ResultSlot.publishedTicks = [System.Diagnostics.Stopwatch]::GetTimestamp()\n"
            "                        $ResultSlot.done = $true"
        )
        self.assertIn(worker_publish, fn)
        fn = fn.replace(
            worker_publish,
            "# caller-only post-cancel probe: suppress worker write so only injected publication runs",
            1,
        )
        caller_rem = "                $remMs = [int][Math]::Floor([Math]::Max(0, ([long]($deadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))"
        self.assertIn(caller_rem, fn)
        fn = fn.replace(
            caller_rem,
            "                $deadlineTicks = [System.Diagnostics.Stopwatch]::GetTimestamp() - 1L; $remMs = 0",
            1,
        )
        needle = "$cts.Cancel()\n                    [System.Threading.Monitor]::Enter($compileResult.sync)"
        self.assertIn(needle, fn)
        fn = fn.replace(
            needle,
            "$cts.Cancel(); [Console]::WriteLine('INJECTED=1'); "
            "$compileResult.value = [pscustomobject]@{ ok = $false; timedOut = $false; exitCode = 7; err = 'boom-sub-ms'; asmBytes = $null }; "
            "$compileResult.publishedTicks = $deadlineTicks - 10L; "
            "$compileResult.done = $true\n                    [System.Threading.Monitor]::Enter($compileResult.sync)",
            1,
        )
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "out" / "pkg"
            ps = Path(tmp) / "subms_probe.ps1"
            ps.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                + fn + "\n"
                + "try { $r = Enter-BuildPackageLock -DestPath $env:LOCK_DEST; \"RETURNED HELD=$($r.held)\" }\n"
                + "catch { \"THREW=$($_.Exception.Message)\" }\n",
                encoding="utf-8",
            )
            proc = subprocess.run(
                ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(ps)],
                capture_output=True, text=True, timeout=30,
                env=dict(os.environ, LOCK_DEST=str(dest)),
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("INJECTED=1", proc.stdout, proc.stdout + proc.stderr)
            self.assertIn("boom-sub-ms", proc.stdout, proc.stdout + proc.stderr)
            self.assertNotIn("RETURNED HELD=False", proc.stdout, proc.stdout + proc.stderr)

    def test_r159_worker_sub_ms_tail_atomic_publish_and_caller_sweep(self):
        """key3 opus r158 B1 + fable r158 hardening: worker/stderr/lock/mutex loops spin sub-ms tails,
        publish/read is Monitor-locked, and caller sweeps both sides of deadlineTicks."""
        text = (ROOT / "tools" / "build-release.ps1").read_text(encoding="utf-8")
        self.assertIn(
            "if ($CancelToken.IsCancellationRequested -or [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $DeadlineTicks) {",
            text,
        )
        self.assertIn("[System.Threading.Monitor]::Enter($ResultSlot.sync)", text)
        self.assertIn("[System.Threading.Monitor]::Exit($ResultSlot.sync)", text)
        self.assertEqual(text.count("[System.Threading.Thread]::SpinWait(64)"), 6)

        start = text.index("function Enter-BuildPackageLock")
        end = text.index("\nfunction Exit-BuildPackageLock", start)
        base_fn = text[start:end]

        # 1) Worker sub-ms behavioral check: simulate remMs=0 while now < DeadlineTicks; worker must NOT kill early
        # and must return the child exit-7 error published inside the final millisecond.
        worker_fn = base_fn.replace("$budgetMs = 600000", "$budgetMs = 15000", 1)
        old_worker_rem = (
            "$remMs = [int][Math]::Floor([Math]::Max(0, ([long]($DeadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))\n"
            "                                            if ($remMs -le 0) {"
        )
        self.assertIn(old_worker_rem, worker_fn)
        worker_fn = worker_fn.replace(
            old_worker_rem,
            "$remMs = 0\n"
            "                                            if ($remMs -le 0) {",
            1,
        )
        worker_fn = worker_fn.replace(
            "Add-Type -TypeDefinition ([IO.File]::ReadAllText(`$CsPath, [Text.UTF8Encoding]::new(`$false))) -OutputAssembly `$DllPath",
            "[Console]::Error.Write('boom-worker-sub-ms'); exit 7",
            1,
        )
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "out" / "pkg"
            ps = Path(tmp) / "worker_subms_probe.ps1"
            ps.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                + worker_fn + "\n"
                + "try { $r = Enter-BuildPackageLock -DestPath $env:LOCK_DEST; \"RETURNED HELD=$($r.held)\" }\n"
                + "catch { \"THREW=$($_.Exception.Message)\" }\n",
                encoding="utf-8",
            )
            proc = subprocess.run(
                ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(ps)],
                capture_output=True, text=True, timeout=30,
                env=dict(os.environ, LOCK_DEST=str(dest)),
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("boom-worker-sub-ms", proc.stdout, proc.stdout + proc.stderr)
            self.assertNotIn("RETURNED HELD=False", proc.stdout, proc.stdout + proc.stderr)

        # 2) Caller post-cancel deadline sweep: D-10000 and D-1 throw; D and D+1 return HELD=False.
        caller_rem = "                $remMs = [int][Math]::Floor([Math]::Max(0, ([long]($deadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))"
        self.assertIn(caller_rem, base_fn)
        needle = "$cts.Cancel()\n                    [System.Threading.Monitor]::Enter($compileResult.sync)"
        self.assertIn(needle, base_fn)
        cases = [(-10000, True), (-1, True), (0, False), (1, False)]
        with tempfile.TemporaryDirectory() as tmp:
            for idx, (delta, should_throw) in enumerate(cases):
                fn = base_fn.replace("$budgetMs = 600000", "$budgetMs = 60000", 1)
                worker_publish = (
                    "$ResultSlot.value = $res\n"
                    "                        $ResultSlot.publishedTicks = [System.Diagnostics.Stopwatch]::GetTimestamp()\n"
                    "                        $ResultSlot.done = $true"
                )
                self.assertIn(worker_publish, fn)
                fn = fn.replace(
                    worker_publish,
                    "# caller-only post-cancel probe: suppress worker write so only injected publication runs",
                    1,
                )
                fn = fn.replace(
                    caller_rem,
                    "                $deadlineTicks = [System.Diagnostics.Stopwatch]::GetTimestamp() - 1L; $remMs = 0",
                    1,
                )
                fn = fn.replace(
                    needle,
                    "$cts.Cancel(); [Console]::WriteLine('INJECTED=1'); "
                    "$compileResult.value = [pscustomobject]@{ ok = $false; timedOut = $false; exitCode = 7; err = 'boom-sweep'; asmBytes = $null }; "
                    f"$compileResult.publishedTicks = $deadlineTicks + ({delta}L); "
                    "$compileResult.done = $true\n                    [System.Threading.Monitor]::Enter($compileResult.sync)",
                    1,
                )
                dest = Path(tmp) / f"out-{idx}" / "pkg"
                ps = Path(tmp) / f"sweep_{idx}.ps1"
                ps.write_text(
                    "$ErrorActionPreference = 'Stop'\n"
                    + fn + "\n"
                    + "try { $r = Enter-BuildPackageLock -DestPath $env:LOCK_DEST; \"RETURNED HELD=$($r.held)\" }\n"
                    + "catch { \"THREW=$($_.Exception.Message)\" }\n",
                    encoding="utf-8",
                )
                proc = subprocess.run(
                    ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(ps)],
                    capture_output=True, text=True, timeout=30,
                    env=dict(os.environ, LOCK_DEST=str(dest)),
                )
                self.assertEqual(proc.returncode, 0, f"delta={delta}: {proc.stdout}{proc.stderr}")
                self.assertIn("INJECTED=1", proc.stdout, f"delta={delta} did not reach injection: {proc.stdout}{proc.stderr}")
                if should_throw:
                    self.assertIn("boom-sweep", proc.stdout, f"delta={delta}: {proc.stdout}{proc.stderr}")
                    self.assertNotIn("RETURNED HELD=False", proc.stdout, f"delta={delta}: {proc.stdout}{proc.stderr}")
                else:
                    self.assertIn("RETURNED HELD=False", proc.stdout, f"delta={delta}: {proc.stdout}{proc.stderr}")
                    self.assertNotIn("boom-sweep", proc.stdout, f"delta={delta}: {proc.stdout}{proc.stderr}")
