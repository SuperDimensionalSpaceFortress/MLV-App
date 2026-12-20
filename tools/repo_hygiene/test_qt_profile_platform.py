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
    public static bool CallerWait(bool finished) {
        if (!finished) {
            CallerTimedOut.Set();
            // Hold the caller after its wait timed out until the worker has closed its handle.
            if (Mode != "preempt-before-cancel") WorkerClosed.Wait(5000);
        }
        return finished;
    }
}
public static class BoundedIoDriver {
    public static string Run(string mode, int iterations, int budgetMs) {
        int timedOutCount = 0, nonNull = 0, errors = 0, unclosed = 0, disposed = 0, wrongResult = 0;
        BoundedIoProbe.Violations = 0; BoundedIoProbe.Cancels = 0; BoundedIoProbe.LiveCancels = 0; BoundedIoProbe.WorkCalls = 0;
        for (int i = 0; i < iterations; i++) {
            BoundedIoProbe.Mode = mode;
            BoundedIoProbe.CallerTimedOut = new System.Threading.ManualResetEventSlim(false);
            BoundedIoProbe.WorkerClosed = new System.Threading.ManualResetEventSlim(false);
            BoundedIoProbe.ReleaseWork = new System.Threading.ManualResetEventSlim(false);
            long deadline = System.Diagnostics.Stopwatch.GetTimestamp() + (long)budgetMs * System.Diagnostics.Stopwatch.Frequency / 1000L;
            BoundedIoProbe.DeadlineTicks = deadline;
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
                        default:
                            return res;
                    }
                });
            } catch (IOException) { errors++; }
            if (to) timedOutCount++;
            if (ret != null) { nonNull++; if (!object.ReferenceEquals(ret, res)) wrongResult++; }
            if (!BoundedIoProbe.WorkerClosed.Wait(5000)) unclosed++;
            if (res.Disposed) disposed++;
            if (ret != null && res.Disposed) wrongResult++;
        }
        return "{\"mode\":\"" + mode + "\",\"budgetMs\":" + budgetMs + ",\"iterations\":" + iterations
            + ",\"violations\":" + BoundedIoProbe.Violations + ",\"cancels\":" + BoundedIoProbe.Cancels
            + ",\"liveCancels\":" + BoundedIoProbe.LiveCancels + ",\"workCalls\":" + BoundedIoProbe.WorkCalls
            + ",\"timedOut\":" + timedOutCount + ",\"nonNull\":" + nonNull + ",\"wrongResult\":" + wrongResult
            + ",\"errors\":" + errors + ",\"unclosed\":" + unclosed + ",\"disposed\":" + disposed + "}";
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
    # The caller's timed wait: done.Wait(waitMs) on e4e9ad13, th.Join(waitMs) after the G3 fix.
    (r"\b((?:done\.Wait|th\.Join)\(waitMs\))", r"BoundedIoProbe.CallerWait(\1)"),
)

# (mode, budget ms): every interleaving at a 5 ms budget, 200 iterations each (the forced RED cases),
# plus a budget sweep across the deadline rounding (waitMs = ceil(remaining), floor 1 ms).
_FORCED_MODES = ("throw-at-timeout", "expired-at-start", "late-commit", "preempt-before-cancel")
_SWEEP_BUDGETS_MS = (1, 2, 3, 5, 8, 13, 21)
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


def _bounded_io_source(build_text: str) -> str:
    start = build_text.index('Add-Type -TypeDefinition @"\n', build_text.index("function Enter-BuildPackageLock"))
    start = build_text.index("\n", start) + 1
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
            "    [BoundedIoDriver]::Run([string]$case[0], [int]$case[1], [int]$case[2])\n"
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
        self.assertEqual((pre["liveCancels"], pre["cancels"], pre["disposed"]),
                         (pre["workCalls"], pre["workCalls"], pre["workCalls"]), pre)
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
        self.assertIn('("mlvbuild-" + $tag + "-" + $PID)', build)
        self.assertIn('("mlvprobe-" + $tag + "-" + $PID)', build)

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

    @unittest.skipUnless(os.name == "nt", "drive-root lock key")
    def test_lock_key_of_a_package_under_a_drive_root_is_absolute(self):
        """adversary 0c125ea4 A1: C:\\<new tag> keys its lock under C:\\, never under the current directory."""
        build = (ROOT / "tools/build-release.ps1").read_text()
        start = build.index('Add-Type -TypeDefinition @"\n', build.index("function Enter-BuildPackageLock"))
        start = build.index("\n", start) + 1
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
            begin = build.index("$dest = (Resolve-Path -LiteralPath $dest).Path")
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
            (target / "qoffscreen.dll").write_bytes(b"wrong")
            self.assertNotEqual(launch(), 0)
            self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"wrong")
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
