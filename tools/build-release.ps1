# P0-2: the ONE authoritative clean-build path. Produces a trustworthy, SELF-CONTAINED artifact:
#  - refuses (or -AllowDirty marks) a dirty tree
#  - FRESH out-of-tree build (no cross-commit object mixing)
#  - fresh qmake (so the embedded SHA is current even without the P0-1 gen-target)
#  - names the exe MLVApp-<sha>[-dirty].exe + writes build-manifest.json (sha, checksum, env)
#  - VERIFIES the produced exe's embedded SHA == HEAD (fail-closed)
#  - DEPLOYS the runtime next to the stamped exe so the artifact dir is self-contained and
#    runnable standalone: windeployqt (Qt DLLs + platforms/ imageformats/ ... plugin subdirs)
#    + the MinGW runtime DLLs (incl. libgomp-1, which --compiler-runtime misses) + the non-Qt
#    payload (FFmpeg av*/sw*, CUDA cudart64_12 + igpu_recon_cuda, pixel_maps/releases data)
#    admitted from a fully deployed donor release tree, plus ffmpeg.exe installed on every build from the
#    sha-pinned in-repo payload (vendored-native-payloads.json ffmpeg-windows-x86_64, via
#    extract_vendored_native_payload --verify-installed). Copying ONLY the exe used to leave the
#    artifact with no DLLs beside it, so launching it died in the loader with 0xC0000135
#    (STATUS_DLL_NOT_FOUND) BEFORE main(), silently breaking any reviewer/gate pointed at it.
#  - PROVES runnability: launches the stamped exe with a sanitized PATH (system dirs only) so
#    the only resolvable DLLs are the deployed ones, and fails closed on a 0xC0000135 loader death.
# Toolchain: Qt 6.10.2 / mingw1310 (see -QtBin/-MingwBin defaults).
# Usage: pwsh -NoProfile -File tools\build-release.ps1 [-AllowDirty] [-OutRoot <dir>] [-RuntimeDonorDir <dir>]
# Exit codes: 5=dirty tree (no -AllowDirty); 6=provenance stamp sha != HEAD; 7=runtime deploy
#   failed (windeployqt or a required MinGW runtime DLL missing); 8=artifact not self-contained
#   (launch probe died with a DLL-load NTSTATUS, e.g. 0xC0000135); 9=ffmpeg.exe was not installed and verified from
#   the pinned payload, or it changed before build-manifest.json was written; 10=the launch probe timed out and its stop was NOT confirmed
#   (PR 862 r10: the kill is root-only, so a probe descendant still running, or any unconfirmed stop, is a hard failure with no recovery).
param(
    [string]$SourceRoot = (Resolve-Path "$PSScriptRoot\..").Path,
    [string]$QtBin      = "C:\Qt\6.10.2\mingw_64\bin",
    [string]$MingwBin   = "C:\Qt\Tools\mingw1310_64\bin",
    [string]$OutRoot    = "$env:USERPROFILE\mlvapp-artifacts",
    [string]$RuntimeDonorDir = "",
    [switch]$AllowDirty
)
$ErrorActionPreference = 'Stop'
$SourceRoot = (Resolve-Path -LiteralPath $SourceRoot).Path
Import-Module (Join-Path $SourceRoot 'tools\release-runtime-admission.psm1') -Force
$env:Path = "$QtBin;$MingwBin;$env:Path"
# adversary A6 (r1): every native exit code in this script is read explicitly, so an inherited
# $PSNativeCommandUseErrorActionPreference=$true must not turn a failed git status into a throw.
$PSNativeCommandUseErrorActionPreference = $false
$head  = (& git -C $SourceRoot rev-parse HEAD | Out-String).Trim()
if ($LASTEXITCODE -ne 0 -or $head -notmatch '^[0-9a-f]{40,64}$') { throw "git rev-parse HEAD failed (exit $LASTEXITCODE): $head" }
$porcelain = @(& git -C $SourceRoot status --porcelain)
# Grok G4 sibling (PR 1098): a git status that fails is dirty-UNKNOWN, never clean; it is refused
# (exit 5) or tagged -dirty under -AllowDirty exactly like a dirty tree.
$statusRc = $LASTEXITCODE
if ($statusRc -ne 0) { $porcelain = @("?? the git status call failed (exit $statusRc): dirty state unknown") }
$dirty = [bool](@($porcelain | Where-Object { $_ }).Count -gt 0)
# adversary 0c125ea4 A5: the dirty refusal runs BEFORE describe, so a failing describe can never
# preempt the typed exit 5 for a dirty or dirty-unknown tree.
if ($dirty -and -not $AllowDirty) {
    Write-Host "ABORT: working tree is dirty (use -AllowDirty to build a -dirty artifact):" -ForegroundColor Red
    $porcelain | ForEach-Object { Write-Host "  $_" }
    exit 5
}
$describe = (& git -C $SourceRoot describe --always --long --abbrev=40 $head | Out-String).Trim()
if ($LASTEXITCODE -ne 0 -or -not $describe) { throw "git describe failed (exit $LASTEXITCODE)" }
$describe += $(if ($dirty) { '-dirty' } else { '' })
$tag = $head.Substring(0,12) + $(if ($dirty) { '-dirty' } else { '' })
# adversary A8 (r1): the scratch build dir is per process, so two concurrent releases of one tag
# (separate -OutRoot) never delete each other's finished app or oracle.
# PR 1098 r4 (adversary b32ea695 A2): per INVOCATION, not per process: two runspaces of one pwsh share $PID,
# so a per-run nonce keeps their scratch build and launch-probe dirs apart.
$runNonce = [guid]::NewGuid().ToString('N')
$bd  = Join-Path ([System.IO.Path]::GetTempPath()) ("mlvbuild-" + $tag + "-" + $PID + "-" + $runNonce)
if (Test-Path -LiteralPath $bd) { Remove-Item -LiteralPath $bd -Recurse -Force }   # fresh, no object reuse
New-Item -ItemType Directory -Force -Path $bd | Out-Null
Write-Host "Clean build: HEAD=$head dirty=$dirty -> $bd"
Push-Location $bd
try {
    # qmake/mingw32-make are launched through the exclusive runner. Some
    # Windows process chains resolve the top-level executable by its absolute
    # path but lose PATH for nested tools (notably windres -> gcc and qmake ->
    # git). Put tiny, build-local forwarding shims in the working directory;
    # Windows searches it before PATH, so every nested invocation remains bound
    # to the exact toolchain selected above instead of silently falling back or
    # failing with an unhelpful "gcc is not recognized" message.
    $gitExe = (Get-Command git.exe -ErrorAction Stop).Source
    $toolShims = [ordered]@{
        'gcc.cmd' = (Join-Path $MingwBin 'gcc.exe')
        'g++.cmd' = (Join-Path $MingwBin 'g++.exe')
        'windres.cmd' = (Join-Path $MingwBin 'windres.exe')
        'git.cmd' = $gitExe
    }
    foreach ($shim in $toolShims.GetEnumerator()) {
        if (-not (Test-Path -LiteralPath $shim.Value -PathType Leaf)) {
            throw "Required build tool not found: $($shim.Value)"
        }
        $shimText = "@echo off`r`n`"$($shim.Value)`" %*`r`n"
        [System.IO.File]::WriteAllText(
            (Join-Path $bd $shim.Key),
            $shimText,
            [System.Text.Encoding]::ASCII)
    }
    # P0-1: stamp the build-time provenance header INTO the build dir before qmake/compile,
    # so the artifact self-identifies its real commit + dirty state (not a qmake-pinned label).
    & pwsh.exe -NoProfile -ExecutionPolicy Bypass -File "$SourceRoot\tools\gen-buildinfo.ps1" `
        -SrcRoot "$SourceRoot" -OutHeader (Join-Path $bd "build_buildinfo.h") 2>&1 | Out-Host
    $qmakeArgsJson = ConvertTo-Json -InputObject @("$SourceRoot\platform\qt\MLVApp.pro") -Compress
    $qmakeArgsBase64 = [Convert]::ToBase64String([System.Text.Encoding]::UTF8.GetBytes($qmakeArgsJson))
    & pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$SourceRoot\tools\coordination\invoke-mlv-exclusive.ps1" `
        -RepoRoot $SourceRoot -Owner "qmake-release:$env:USERNAME" -FilePath "$QtBin\qmake.exe" `
        -WorkingDirectory $bd -ArgumentListBase64 $qmakeArgsBase64
    if ($LASTEXITCODE -ne 0) { throw "qmake failed ($LASTEXITCODE)" }
    $oraclePro = Join-Path $SourceRoot 'tests\pipeline\pipeline_tests.pro'
    $oracleBd = $null
    if (Test-Path -LiteralPath $oraclePro -PathType Leaf) {
        $oracleBd = Join-Path $bd 'oracle'
        New-Item -ItemType Directory -Force -Path $oracleBd | Out-Null
        foreach ($shim in $toolShims.GetEnumerator()) {
            $shimText = "@echo off`r`n`"$($shim.Value)`" %*`r`n"
            [System.IO.File]::WriteAllText((Join-Path $oracleBd $shim.Key), $shimText, [System.Text.Encoding]::ASCII)
        }
        $oracleQmakeArgsJson = ConvertTo-Json -InputObject @($oraclePro, 'CONFIG+=release') -Compress
        $oracleQmakeArgsBase64 = [Convert]::ToBase64String([System.Text.Encoding]::UTF8.GetBytes($oracleQmakeArgsJson))
        & pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$SourceRoot\tools\coordination\invoke-mlv-exclusive.ps1" `
            -RepoRoot $SourceRoot -Owner "qmake-oracle:$env:USERNAME" -FilePath "$QtBin\qmake.exe" `
            -WorkingDirectory $oracleBd -ArgumentListBase64 $oracleQmakeArgsBase64
        if ($LASTEXITCODE -ne 0) { throw "oracle qmake failed ($LASTEXITCODE)" }
    }
    # BUILD-GUARD-1: the compile runs under the host-global build gate (memory floor, one build slot,
    # -j4 or -j2 beside another MinGW build) instead of a fixed job count; a refusal exits 3 (BUILD_MEM_REFUSED).
    . (Join-Path $SourceRoot 'tools\coordination\build-guard.ps1') -Library
    Invoke-BuildGuard -Label "build-release:$tag" -Action {
        param($Jobs)
        $makeArgsJson = ConvertTo-Json -InputObject @('-f', 'Makefile.Release', "-j$Jobs") -Compress
        $makeArgsBase64 = [Convert]::ToBase64String([System.Text.Encoding]::UTF8.GetBytes($makeArgsJson))
        & pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$SourceRoot\tools\coordination\invoke-mlv-exclusive.ps1" `
            -RepoRoot $SourceRoot -Owner "build-release:$env:USERNAME" -FilePath "$MingwBin\mingw32-make.exe" -WorkingDirectory $bd `
            -ArgumentListBase64 $makeArgsBase64
        if ($LASTEXITCODE -ne 0) { throw "make failed ($LASTEXITCODE)" }
        if ($oracleBd) {
            & pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$SourceRoot\tools\coordination\invoke-mlv-exclusive.ps1" `
                -RepoRoot $SourceRoot -Owner "build-oracle:$env:USERNAME" -FilePath "$MingwBin\mingw32-make.exe" -WorkingDirectory $oracleBd `
                -ArgumentListBase64 $makeArgsBase64
            if ($LASTEXITCODE -ne 0) { throw "oracle make failed ($LASTEXITCODE)" }
        }
    }
} finally { Pop-Location }
$builtExe = Join-Path $bd "release\MLVApp.exe"
if (-not (Test-Path $builtExe)) { throw "no exe produced" }
$builtOracleExe = if ($oracleBd) { Join-Path $oracleBd "release\pipeline_tests.exe" } else { $null }
if ($builtOracleExe -and -not (Test-Path $builtOracleExe)) { throw "no oracle exe produced" }

# fail-closed: verify the EXACT uniquely-tagged provenance stamp compiled into the binary == HEAD.
# (Strict: not "some 40-hex string in the exe matches" -- match MLVAPP_BUILDSTAMP_v1|sha=...|dirty=...)
$exeText  = [System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes($builtExe))
$stamp    = [regex]::Match($exeText, 'MLVAPP_BUILDSTAMP_v1\|sha=([0-9a-f]{40})\|dirty=([01])')
$embedded = [regex]::Matches($exeText, '[0-9a-f]{40}') | ForEach-Object { $_.Value } | Select-Object -Unique  # diagnostic only
$stampSha = if ($stamp.Success) { $stamp.Groups[1].Value } else { '' }
$stampDirty = if ($stamp.Success) { [int]$stamp.Groups[2].Value } else { -1 }
$shaOk = ($stamp.Success -and $stampSha -eq $head)
# adversary A7 (r1): the stamp's dirty bit must agree with this script's dirty verdict, so a stamp
# generator that read an unknown git status as clean can never ship dirty=0 inside a -dirty release.
$stampDirtyOk = ($stampDirty -eq [int]$dirty)
if (-not $stamp.Success) { Write-Host "FAIL: no MLVAPP_BUILDSTAMP_v1 provenance field in the exe" -ForegroundColor Red }
elseif (-not $shaOk)     { Write-Host "FAIL: provenance stamp sha=$stampSha != HEAD $head" -ForegroundColor Red }
elseif (-not $stampDirtyOk) { Write-Host "FAIL: provenance stamp dirty=$stampDirty != release dirty=$([int]$dirty)" -ForegroundColor Red }
# adversary 0c125ea4 A4 & 6f597941 A6: fail closed BEFORE package lock, prior-manifest retirement or copy
# whenever the app stamp is missing, wrong SHA, or wrong dirty bit.
if (-not $shaOk -or -not $stampDirtyOk) { exit 6 }
if ($builtOracleExe) {
    $oracleText = [System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes($builtOracleExe))
    $oracleStamp = [regex]::Match($oracleText, 'MLVAPP_BUILDSTAMP_v1\|sha=([0-9a-f]{40})\|dirty=([01])')
    if (-not $oracleStamp.Success -or $oracleStamp.Groups[1].Value -ne $head -or [int]$oracleStamp.Groups[2].Value -ne [int]$dirty) {
        Write-Host "FAIL: oracle provenance stamp mismatch in $builtOracleExe" -ForegroundColor Red
        exit 6
    }
}

function Enter-BuildPackageLock {
    param([Parameter(Mandatory = $true)][string]$DestPath)
    $budgetMs = 600000
    $deadlineTicks = [System.Diagnostics.Stopwatch]::GetTimestamp() + [long][Math]::Round($budgetMs * [System.Diagnostics.Stopwatch]::Frequency / 1000.0)
    $full = [IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($DestPath)).TrimEnd('\', '/')
    $lockTypeSource = @"
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading.Tasks;
public static class MLVBuildReleaseFinalPath {
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern IntPtr CreateFileW(string lpFileName, uint dwDesiredAccess, uint dwShareMode, IntPtr lpSecurityAttributes, uint dwCreationDisposition, uint dwFlagsAndAttributes, IntPtr hTemplateFile);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern uint GetFinalPathNameByHandleW(IntPtr hFile, StringBuilder lpszFilePath, uint cchFilePath, uint dwFlags);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool CloseHandle(IntPtr hObject);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern IntPtr GetCurrentThread();
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool DuplicateHandle(IntPtr hSourceProcessHandle, IntPtr hSourceHandle, IntPtr hTargetProcessHandle, out IntPtr lpTargetHandle, uint dwDesiredAccess, bool bInheritHandle, uint dwOptions);
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern bool CancelSynchronousIo(IntPtr hThread);
    public static string Resolve(string path) { return Resolve(path, null); }
    // adversary 0c125ea4 A3: a bounded caller passes its expired() so no new handle query starts
    // after the deadline (a null return sends PrepareLockTarget down its expiry-checked fallback).
    public static string Resolve(string path, Func<bool> expired) {
        IntPtr h = CreateFileW(path, 0x80, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero);
        if (h == IntPtr.Zero || h == new IntPtr(-1)) return null;
        try {
            if (expired != null && expired()) return null;
            var sb = new StringBuilder(1024);
            uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0);
            if (n > sb.Capacity) {
                if (expired != null && expired()) return null;
                sb = new StringBuilder((int)n);
                n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0);
            }
            if (n == 0 || n >= sb.Capacity) return null;
            string s = sb.ToString();
            if (s.StartsWith("\\\\?\\UNC\\")) return "\\\\" + s.Substring(8);
            if (s.StartsWith("\\\\?\\")) return s.Substring(4);
            return s;
        } finally { CloseHandle(h); }
    }
    // PR 1098 r2: the timed-out caller's re-cancel period and its total grace past the deadline (also the
    // test seam that test_qt_profile_platform's re-cancel sweep drives). The caller returns at most
    // CancelGraceMs + CancelRetryMs after it timed out, after at most CancelGraceMs / CancelRetryMs + 2 cancels.
    internal static int CancelRetryMs = 5;
    internal static int CancelGraceMs = 2000;
    // PR 1098 r4 (adversary b32ea695 A1): the longest single Join of the caller's deadline wait (also a test seam).
    internal static int JoinSliceMs = 25;
    private static T RunBoundedIo<T>(long deadlineTicks, out bool timedOut, Func<Func<bool>, T> work) where T : class {
        timedOut = false;
        long remTicks = deadlineTicks - System.Diagnostics.Stopwatch.GetTimestamp();
        if (remTicks <= 0) { timedOut = true; return null; }
        int waitMs = (int)Math.Max(1L, Math.Min((long)int.MaxValue, (remTicks * 1000L + System.Diagnostics.Stopwatch.Frequency - 1L) / System.Diagnostics.Stopwatch.Frequency));
        int state = 0; // 0=running, 1=worker_committed, 2=caller_timed_out
        T result = null;
        Exception error = null;
        // Grok G1 (PR 1098): the worker's duplicated thread handle is published, cancelled and closed
        // ONLY under handleGate. The worker sets handleClosed and closes the handle inside the gate on
        // EVERY exit (commit, late result, throw, expired at start), and the caller cancels only while
        // !handleClosed inside the same gate, so CancelSynchronousIo never sees a closed (or reused)
        // handle whatever value `state` holds when the worker exits.
        // Grok G3: no event objects. The caller waits with th.Join, so there is nothing to dispose and
        // no event a still-running worker could Set after the caller returned; a caller that finds no
        // published handle cancels nothing, and the worker then sees state != 0 in expired().
        object handleGate = new object();
        IntPtr threadHandle = IntPtr.Zero;
        bool handleClosed = false;
        var th = new System.Threading.Thread(() => {
            IntPtr dup = IntPtr.Zero;
            try {
                IntPtr proc = GetCurrentProcess();
                if (!DuplicateHandle(proc, GetCurrentThread(), proc, out dup, 0, false, 2) || dup == IntPtr.Zero) {
                    throw new InvalidOperationException("DuplicateHandle failed for bounded lock worker thread.");
                }
                lock (handleGate) { threadHandle = dup; }
                Func<bool> expired = () => System.Threading.Volatile.Read(ref state) != 0 || System.Diagnostics.Stopwatch.GetTimestamp() >= deadlineTicks;
                if (!expired()) {
                    T r = work(expired);
                    result = r;
                    if (System.Diagnostics.Stopwatch.GetTimestamp() >= deadlineTicks || System.Threading.Interlocked.CompareExchange(ref state, 1, 0) != 0) {
                        result = null;
                        var disp = r as IDisposable;
                        if (disp != null) { try { disp.Dispose(); } catch {} }
                    }
                }
            } catch (Exception ex) {
                error = ex;
            } finally {
                lock (handleGate) {
                    handleClosed = true;
                    threadHandle = IntPtr.Zero;
                    if (dup != IntPtr.Zero) CloseHandle(dup);
                }
            }
        });
        th.IsBackground = true;
        th.Start();
        // adversary A2 (r1): the wait is re-derived from the absolute deadline right before Join, so a
        // caller descheduled after the first sample never waits a full fresh budget past the deadline.
        // adversary 0c125ea4 A2: the wait is FLOORED (never rounded up past the deadline).
        // PR 1098 r4 (adversary b32ea695 A1): ONE relative Join of the whole remainder restarted a full fresh wait
        // when the caller was descheduled between sampling it and the Join (600 s past a deadline already passed).
        // The caller now joins in slices of at most JoinSliceMs, each re-derived from the absolute deadline, so a
        // caller resumed after a pause returns at most one slice past the pause (then the grace below). The last Join
        // is always one made at or past the deadline (a zero wait), so the timeout is decided by a Join, never by a
        // clock read after it.
        bool finished;
        while (true) {
            remTicks = deadlineTicks - System.Diagnostics.Stopwatch.GetTimestamp();
            bool last = remTicks <= 0;
            waitMs = last ? 0 : (int)Math.Min((long)Math.Max(1, JoinSliceMs), remTicks * 1000L / System.Diagnostics.Stopwatch.Frequency);
            finished = th.Join(waitMs);
            if (finished || last) break;
        }
        if (!finished) {
            if (System.Threading.Interlocked.CompareExchange(ref state, 2, 0) == 0) {
                timedOut = true;
                // adversary A1 (r1): never block on the gate. The worker holds it only to publish its
                // handle or to close it on exit, so a busy gate means skip this cancel and retry.
                // PR 1098 r2 (adversary 6f597941 A1): ONE cancel is not enough. A worker preempted
                // between its expired() check and a blocking call (File.Open, CreateFileW, a directory
                // probe) starts that call AFTER the cancel, and nothing cancelled it again. The caller
                // now re-cancels every CancelRetryMs until the worker has closed its handle (it has left
                // every blocking call) or CancelGraceMs has passed, so a call that starts late is
                // cancelled within one retry; its late result is still disposed by the worker.
                long graceEnd = System.Diagnostics.Stopwatch.GetTimestamp() + (long)CancelGraceMs * System.Diagnostics.Stopwatch.Frequency / 1000L;
                while (true) {
                    bool closed = false;
                    if (System.Threading.Monitor.TryEnter(handleGate)) {
                        try {
                            closed = handleClosed;
                            if (!closed && threadHandle != IntPtr.Zero) {
                                try { CancelSynchronousIo(threadHandle); } catch {}
                            }
                        } finally { System.Threading.Monitor.Exit(handleGate); }
                    }
                    if (closed) break;
                    long leftTicks = graceEnd - System.Diagnostics.Stopwatch.GetTimestamp();
                    if (leftTicks <= 0) {
                        // adversary 040adb0f A2: a worker that resumes AFTER the grace still starts its call, so the
                        // re-cancel outlives the caller: a background canceller keeps the same period until the
                        // worker has closed its handle. It never blocks the caller, holds the gate only through
                        // TryEnter, and cancels only a handle the worker has not closed.
                        var canceller = new System.Threading.Thread(() => {
                            while (!th.Join(Math.Max(1, CancelRetryMs))) {
                                if (!System.Threading.Monitor.TryEnter(handleGate)) continue;
                                try {
                                    if (handleClosed) return;
                                    if (threadHandle != IntPtr.Zero) { try { CancelSynchronousIo(threadHandle); } catch {} }
                                } finally { System.Threading.Monitor.Exit(handleGate); }
                            }
                        });
                        canceller.IsBackground = true;
                        canceller.Start();
                        break;
                    }
                    int retryMs = (int)Math.Max(1L, Math.Min((long)CancelRetryMs, leftTicks * 1000L / System.Diagnostics.Stopwatch.Frequency));
                    if (th.Join(retryMs)) break;
                }
                return null;
            }
            // PR 1098 r4 (adversary 0f93efd6 A6): the timeout CAS failed because the worker committed after the floored
            // Join timer fired. The deadline is still authoritative: a caller that reads that commit at or past the
            // deadline returns a typed timeout and disposes the result, exactly as the completed-Join path below does.
            T committed = System.Threading.Volatile.Read(ref result);
            if (System.Diagnostics.Stopwatch.GetTimestamp() >= deadlineTicks) {
                timedOut = true;
                var lateCommit = committed as IDisposable;
                if (lateCommit != null) { try { lateCommit.Dispose(); } catch {} }
                return null;
            }
            return committed;
        }
        // adversary 0c125ea4 A2: the deadline is authoritative after a completed Join too. A worker that
        // finished (result, null or exception) past the deadline is a timeout: its result is disposed and
        // its exception is dropped, so a late failure reaches the caller's typed timeout route.
        if (System.Diagnostics.Stopwatch.GetTimestamp() >= deadlineTicks) {
            timedOut = true;
            var late = result as IDisposable;
            if (late != null) { try { late.Dispose(); } catch {} }
            return null;
        }
        if (error != null) System.Runtime.ExceptionServices.ExceptionDispatchInfo.Capture(error).Throw();
        return result;
    }
    public static string[] PrepareLockTarget(string rawFull, long deadlineTicks, out bool timedOut) {
        return RunBoundedIo(deadlineTicks, out timedOut, expired => {
            if (expired()) return null;
            var suffix = new List<string>();
            string cur = rawFull;
            while (!string.IsNullOrEmpty(cur)) {
                if (expired()) return null;
                if (Directory.Exists(cur)) break;
                if (expired()) return null;
                if (File.Exists(cur)) break;
                if (expired()) return null;
                string parent = Path.GetDirectoryName(cur);
                if (string.IsNullOrEmpty(parent) || parent == cur) break;
                suffix.Insert(0, Path.GetFileName(cur));
                cur = parent;
            }
            // adversary 6f597941 A2: if a previously existing target disappears or is moved aside between
            // the existence check and resolution, re-walk up to the still-existing ancestor so alias and
            // direct callers hash the exact same canonical path.
            while (!string.IsNullOrEmpty(cur)) {
                if (expired()) return null;
                bool exists = Directory.Exists(cur);
                if (!exists) {
                    if (expired()) return null;
                    exists = File.Exists(cur);
                }
                if (!exists) {
                    string parent = Path.GetDirectoryName(cur);
                    if (string.IsNullOrEmpty(parent) || parent == cur) break;
                    suffix.Insert(0, Path.GetFileName(cur));
                    cur = parent;
                    continue;
                }
                if (expired()) return null;
                string fin = Resolve(cur, expired);
                if (expired()) return null;
                if (!string.IsNullOrEmpty(fin)) {
                    cur = fin.TrimEnd('\\', '/');
                    break;
                }
                // adversary 040adb0f A2 (sibling :361): each fallback probe is its own deadline-checked call.
                if (expired()) return null;
                if (!Directory.Exists(cur)) {
                    if (expired()) return null;
                    if (!File.Exists(cur)) continue;
                }
                if (expired()) return null;
                string root = Path.GetPathRoot(cur);
                string rel = cur.Substring(root.Length);
                string resolved = root;
                foreach (string seg in rel.Split(new[] { '\\', '/' }, StringSplitOptions.RemoveEmptyEntries)) {
                    if (expired()) return null;
                    string cand = Path.Combine(resolved, seg);
                    var info = new DirectoryInfo(cand);
                    var target = info.ResolveLinkTarget(true);
                    resolved = (target != null) ? target.FullName.TrimEnd('\\', '/') : cand;
                }
                cur = resolved;
                break;
            }
            // adversary 0c125ea4 A1: a resolved drive root trimmed to "C:" is drive-RELATIVE; restore its
            // separator so a not-yet-existing package under C:\ keys the same lock as an existing one.
            if (!string.IsNullOrEmpty(cur) && cur.Length == 2 && char.IsLetter(cur[0]) && cur[1] == ':') cur += "\\";
            foreach (string part in suffix) cur = Path.Combine(cur, part);
            string full = Path.GetFullPath(cur).TrimEnd('\\', '/');
            if (full.Length == 2 && char.IsLetter(full[0]) && full[1] == ':') full += "\\";
            byte[] destBytes = Encoding.UTF8.GetBytes(full.ToLowerInvariant());
            string destHash = BitConverter.ToString(SHA256.Create().ComputeHash(destBytes)).Replace("-", "").Substring(0, 16);
            string lockParent = Path.GetDirectoryName(full);
            if (string.IsNullOrEmpty(lockParent)) lockParent = full;
            if (expired()) return null;
            if (!Directory.Exists(lockParent)) {
                if (expired()) return null;
                Directory.CreateDirectory(lockParent);
            }
            string lockPath = Path.Combine(lockParent, ".MLVAppBuildRelease-" + destHash + ".lock");
            // adversary 0f93efd6 A1: the canonical path the lock is keyed by is returned too, so the script publishes into
            // exactly that directory and never re-resolves an alias (a junction repointed after acquisition).
            return new[] { lockPath, destHash, full };
        });
    }
    public static FileStream TryOpenLockFile(string path, long deadlineTicks, out bool timedOut) {
        return RunBoundedIo(deadlineTicks, out timedOut, expired => {
            if (expired()) return null;
            return File.Open(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
        });
    }
}
"@
    # PR 1098 r2 (adversary 040adb0f A3): a live session that already loaded ANOTHER revision's lock helper
    # (same public names) skipped Add-Type and ran the old code. The type name carries the source's own
    # SHA-256 prefix, so each revision compiles and calls exactly its own helper.
    $lockTypeHash = [BitConverter]::ToString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($lockTypeSource))).Replace('-', '').Substring(0, 16)
    $lockTypeName = "MLVBuildReleaseFinalPath_$lockTypeHash"
    $lockType = $lockTypeName -as [type]
    if (-not $lockType) {
        # PR 1098 r150-r154 (sol r149 B-01/DC-02/TB-01, luna r150-r153 A1): ALL cold-compile
        # filesystem I/O (dir create, source/script writes, child pwsh compile, dll ReadAllBytes) runs
        # inside the detached runspace waited by the caller in <=200ms slices; caller performs only
        # in-memory Load and re-checks $deadlineTicks before returning (returning held=$false on expiry).
        # Matching RunBoundedIo, prior checks are best-effort short-circuits (not atomic with OS
        # scheduling or Win32 syscalls), and worker child-kill / $CompileDir cleanup are best-effort.
        if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
            return [pscustomobject]@{ mutex = $null; stream = $null; held = $false }
        }
        $compileDir = Join-Path ([IO.Path]::GetTempPath()) ("mlvlock-" + $lockTypeHash + "-" + [guid]::NewGuid().ToString('N'))
        $renamedSource = $lockTypeSource.Replace('public static class MLVBuildReleaseFinalPath {', "public static class $lockTypeName {")
        $compileScript = "param([string]`$CsPath, [string]`$DllPath)`n`$ErrorActionPreference = 'Stop'`nAdd-Type -TypeDefinition ([IO.File]::ReadAllText(`$CsPath, [Text.UTF8Encoding]::new(`$false))) -OutputAssembly `$DllPath`n"
        $pwshExe = (Get-Process -Id $PID).Path
        if (-not $pwshExe) { $pwshExe = 'pwsh' }
        $cts = [System.Threading.CancellationTokenSource]::new()
        $compileResult = [hashtable]::Synchronized(@{ done = $false; value = $null; publishedTicks = 0L; sync = [object]::new() })
        $doneEvent = [System.Threading.ManualResetEventSlim]::new($false)
        $compilePs = [powershell]::Create()
        $compileCompleted = $false
        $runspaceFinished = $false
        $compileError = $null
        try {
            $null = $compilePs.AddScript({
                param($PwshExe, $CompileDir, $RenamedSource, $CompileScript, $DeadlineTicks, $CancelToken, $ResultSlot, $DoneEvent)
                $ErrorActionPreference = 'Stop'
                $proc = $null
                $createdDir = $false
                $res = [pscustomobject]@{ ok = $false; timedOut = $false; exitCode = -1; err = 'compile worker exited without result'; asmBytes = $null }
                try {
                    if ($CancelToken.IsCancellationRequested -or [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $DeadlineTicks) {
                        $res = [pscustomobject]@{ ok = $false; timedOut = $true; exitCode = -1; err = ''; asmBytes = $null }
                    } else {
                        $null = New-Item -ItemType Directory -Path $CompileDir -Force
                        $createdDir = $true
                        $csPath = Join-Path $CompileDir 'helper.cs'
                        $dllPath = Join-Path $CompileDir 'helper.dll'
                        $psPath = Join-Path $CompileDir 'compile.ps1'
                        if ($CancelToken.IsCancellationRequested -or [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $DeadlineTicks) {
                            $res = [pscustomobject]@{ ok = $false; timedOut = $true; exitCode = -1; err = ''; asmBytes = $null }
                        } else {
                            [IO.File]::WriteAllText($csPath, $RenamedSource, [Text.UTF8Encoding]::new($false))
                            if ($CancelToken.IsCancellationRequested -or [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $DeadlineTicks) {
                                $res = [pscustomobject]@{ ok = $false; timedOut = $true; exitCode = -1; err = ''; asmBytes = $null }
                            } else {
                                [IO.File]::WriteAllText($psPath, $CompileScript, [Text.UTF8Encoding]::new($false))
                                if ($CancelToken.IsCancellationRequested -or [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $DeadlineTicks) {
                                    $res = [pscustomobject]@{ ok = $false; timedOut = $true; exitCode = -1; err = ''; asmBytes = $null }
                                } else {
                                    $psi = [System.Diagnostics.ProcessStartInfo]::new($PwshExe)
                                    $psi.UseShellExecute = $false
                                    $psi.CreateNoWindow = $true
                                    $psi.RedirectStandardError = $true
                                    $psi.RedirectStandardOutput = $true
                                    [void]$psi.ArgumentList.Add('-NoProfile')
                                    [void]$psi.ArgumentList.Add('-NonInteractive')
                                    [void]$psi.ArgumentList.Add('-File')
                                    [void]$psi.ArgumentList.Add($psPath)
                                    [void]$psi.ArgumentList.Add($csPath)
                                    [void]$psi.ArgumentList.Add($dllPath)
                                    $proc = [System.Diagnostics.Process]::Start($psi)
                                    if ($CancelToken.IsCancellationRequested -or [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $DeadlineTicks) {
                                        try { $proc.Kill($true) } catch {}
                                        $res = [pscustomobject]@{ ok = $false; timedOut = $true; exitCode = -1; err = ''; asmBytes = $null }
                                    } else {
                                        $errTask = $proc.StandardError.ReadToEndAsync()
                                        $null = $proc.StandardOutput.ReadToEndAsync()
                                        $killed = $false
                                        while (-not $proc.HasExited) {
                                            if ($CancelToken.IsCancellationRequested -or [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $DeadlineTicks) {
                                                try { $proc.Kill($true) } catch {}
                                                $killed = $true
                                                break
                                            }
                                            $remMs = [int][Math]::Floor([Math]::Max(0, ([long]($DeadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))
                                            if ($remMs -le 0) {
                                                [System.Threading.Thread]::SpinWait(64)
                                                continue
                                            }
                                            if ($proc.WaitForExit([Math]::Min(200, $remMs))) { break }
                                        }
                                        if ($killed -or $CancelToken.IsCancellationRequested -or [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $DeadlineTicks) {
                                            $res = [pscustomobject]@{ ok = $false; timedOut = $true; exitCode = -1; err = ''; asmBytes = $null }
                                        } elseif ($proc.ExitCode -ne 0) {
                                            $errText = ''
                                            try {
                                                while (-not $errTask.IsCompleted -and [System.Diagnostics.Stopwatch]::GetTimestamp() -lt $DeadlineTicks) {
                                                    $errRem = [int][Math]::Floor([Math]::Max(0, ([long]($DeadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))
                                                    if ($errRem -le 0) {
                                                        [System.Threading.Thread]::SpinWait(64)
                                                        continue
                                                    }
                                                    if ($errTask.Wait([Math]::Min(200, $errRem))) { break }
                                                }
                                                if ($errTask.IsCompleted) { $errText = $errTask.Result }
                                            } catch { $errText = '' }
                                            $res = [pscustomobject]@{ ok = $false; timedOut = $false; exitCode = $proc.ExitCode; err = $errText; asmBytes = $null }
                                        } else {
                                            $bytes = [IO.File]::ReadAllBytes($dllPath)
                                            $res = [pscustomobject]@{ ok = $true; timedOut = $false; exitCode = 0; err = ''; asmBytes = $bytes }
                                        }
                                    }
                                }
                            }
                        }
                    }
                } catch {
                    $res = [pscustomobject]@{ ok = $false; timedOut = $false; exitCode = -1; err = $_.Exception.Message; asmBytes = $null }
                } finally {
                    # PR 1098 r156/r157 (sol r155 #1, r156 #1): publish outcome + timestamp and signal
                    # DoneEvent BEFORE best-effort cleanup so slow Remove-Item can never turn a
                    # pre-deadline compile result or startup error into an exit-11 timeout.
                    [System.Threading.Monitor]::Enter($ResultSlot.sync)
                    try {
                        $ResultSlot.value = $res
                        $ResultSlot.publishedTicks = [System.Diagnostics.Stopwatch]::GetTimestamp()
                        $ResultSlot.done = $true
                    } finally {
                        [System.Threading.Monitor]::Exit($ResultSlot.sync)
                    }
                    try { $DoneEvent.Set() } catch {}
                    if ($null -ne $proc) { try { $proc.Dispose() } catch {} }
                    if ($createdDir) {
                        try { Remove-Item -LiteralPath $CompileDir -Recurse -Force -ErrorAction Stop } catch {}
                    }
                }
                return $res
            }).AddArgument($pwshExe).AddArgument($compileDir).AddArgument($renamedSource).AddArgument($compileScript).AddArgument($deadlineTicks).AddArgument($cts.Token).AddArgument($compileResult).AddArgument($doneEvent)
            $ar = $compilePs.BeginInvoke()
            $waitHandles = [System.Threading.WaitHandle[]]@($ar.AsyncWaitHandle, $doneEvent.WaitHandle)
            while ($true) {
                $snapDone = $false
                [System.Threading.Monitor]::Enter($compileResult.sync)
                try { $snapDone = [bool]$compileResult.done } finally { [System.Threading.Monitor]::Exit($compileResult.sync) }
                if ($snapDone) {
                    $compileCompleted = $true
                    $runspaceFinished = $ar.IsCompleted
                    break
                }
                $remMs = [int][Math]::Floor([Math]::Max(0, ([long]($deadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))
                if ($remMs -le 0) {
                    [System.Threading.Monitor]::Enter($compileResult.sync)
                    try { $snapDone = [bool]$compileResult.done } finally { [System.Threading.Monitor]::Exit($compileResult.sync) }
                    if ($snapDone) {
                        $compileCompleted = $true
                        $runspaceFinished = $ar.IsCompleted
                        break
                    }
                    # PR 1098 r158/r159 (sol r157 #1, key3 opus r158, fable r158): avoid rounding sub-ms
                    # tails down to an early exit-11 timeout, and re-check pre-deadline publication atomically
                    # after Cancel() before giving up.
                    if ([System.Diagnostics.Stopwatch]::GetTimestamp() -lt $deadlineTicks) {
                        [System.Threading.Thread]::SpinWait(64)
                        continue
                    }
                    $cts.Cancel()
                    [System.Threading.Monitor]::Enter($compileResult.sync)
                    try {
                        $snapDone = [bool]$compileResult.done
                        $snapTicks = [long]$compileResult.publishedTicks
                    } finally {
                        [System.Threading.Monitor]::Exit($compileResult.sync)
                    }
                    if ($snapDone -and $snapTicks -gt 0L -and $snapTicks -lt $deadlineTicks) {
                        $compileCompleted = $true
                        $runspaceFinished = $ar.IsCompleted
                        break
                    }
                    return [pscustomobject]@{ mutex = $null; stream = $null; held = $false }
                }
                $waitIdx = [System.Threading.WaitHandle]::WaitAny($waitHandles, [Math]::Min(200, $remMs))
                if ($waitIdx -ne [System.Threading.WaitHandle]::WaitTimeout) {
                    $compileCompleted = $true
                    $runspaceFinished = $ar.IsCompleted
                    break
                }
            }
            [System.Threading.Monitor]::Enter($compileResult.sync)
            try {
                $finalDone = [bool]$compileResult.done
                $finalTicks = [long]$compileResult.publishedTicks
                $finalValue = $compileResult.value
            } finally {
                [System.Threading.Monitor]::Exit($compileResult.sync)
            }
            $publishedBeforeDeadline = ($finalDone -and $finalTicks -gt 0L -and $finalTicks -lt $deadlineTicks)
            if (-not $publishedBeforeDeadline -and [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
                $cts.Cancel()
                return [pscustomobject]@{ mutex = $null; stream = $null; held = $false }
            }
            $cr = $null
            if ($finalDone) {
                $cr = $finalValue
            } else {
                $compileOut = @($compilePs.EndInvoke($ar))
                if (-not $compileOut.Count) {
                    $compileError = if ($compilePs.Streams.Error.Count) { $compilePs.Streams.Error[0].ToString() } else { 'helper compile runspace failed' }
                    throw "the package lock helper $lockTypeName failed to compile: $compileError"
                }
                $cr = $compileOut[-1]
            }
            if ($cr.timedOut -or (-not $publishedBeforeDeadline -and [System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks)) {
                return [pscustomobject]@{ mutex = $null; stream = $null; held = $false }
            }
            if (-not $cr.ok) {
                throw "the package lock helper $lockTypeName failed to compile (exit $($cr.exitCode)): $($cr.err)"
            }
            $asm = [System.Reflection.Assembly]::Load([byte[]]$cr.asmBytes)
            $lockType = $asm.GetType($lockTypeName)
        } finally {
            if ($runspaceFinished) {
                try { $compilePs.Dispose() } catch {}
                try { $doneEvent.Dispose() } catch {}
                try { $cts.Dispose() } catch {}
            } else {
                try { $cts.Cancel() } catch {}
            }
        }
        if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
            return [pscustomobject]@{ mutex = $null; stream = $null; held = $false }
        }
    }
    if (-not $lockType) { throw "the package lock helper $lockTypeName did not load" }
    $mutex = $null
    $lockStream = $null
    $held = $false
    $prepTimedOut = $false
    if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
        return [pscustomobject]@{ mutex = $null; stream = $null; held = $false }
    }
    $prep = $lockType::PrepareLockTarget($full, $deadlineTicks, [ref]$prepTimedOut)
    if ($prepTimedOut -or $null -eq $prep -or ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks)) {
        return [pscustomobject]@{ mutex = $null; stream = $null; held = $false }
    }
    $lockPath = $prep[0]
    $destHash = $prep[1]
    $lockTarget = $prep[2]
    while ($true) {
        if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) { break }
        $timedOut = $false
        $candidate = $null
        try {
            $candidate = $lockType::TryOpenLockFile($lockPath, $deadlineTicks, [ref]$timedOut)
        } catch [System.Management.Automation.MethodInvocationException] {
            if ($_.Exception.InnerException -is [IO.IOException]) {
                if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) { break }
                $remAfter = [int][Math]::Floor([Math]::Max(0, ([long]($deadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))
                if ($remAfter -le 0) { [System.Threading.Thread]::SpinWait(64); continue }
                Start-Sleep -Milliseconds ([Math]::Min(200, $remAfter))
                continue
            }
            throw $_.Exception.InnerException
        } catch [IO.IOException] {
            if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) { break }
            $remAfter = [int][Math]::Floor([Math]::Max(0, ([long]($deadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))
            if ($remAfter -le 0) { [System.Threading.Thread]::SpinWait(64); continue }
            Start-Sleep -Milliseconds ([Math]::Min(200, $remAfter))
            continue
        }
        if ($timedOut -or $null -eq $candidate) { break }
        if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
            try { $candidate.Dispose() } catch {}
            break
        }
        $lockStream = $candidate
        $held = $true
        break
    }
    if ($held) {
        try {
            $mutex = [System.Threading.Mutex]::new($false, "Global\MLVAppBuildRelease-$destHash")
            # PR 1098 r150 (sol r149 B-01/DC-02/TB-01): sliced WaitOne loop recomputes remaining
            # time from $deadlineTicks immediately before each slice instead of reusing one stale sample.
            while ($true) {
                $remMs = [int][Math]::Floor([Math]::Max(0, ([long]($deadlineTicks - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000) / [System.Diagnostics.Stopwatch]::Frequency))
                if ($remMs -le 0) {
                    if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
                        $held = $false
                        break
                    }
                    [System.Threading.Thread]::SpinWait(64)
                    continue
                }
                $sliceMs = [Math]::Min(200, $remMs)
                try {
                    if ($mutex.WaitOne($sliceMs)) {
                        if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
                            # adversary A5 (r1): a late acquisition is released before it is refused.
                            try { $mutex.ReleaseMutex() } catch {}
                            $held = $false
                        }
                        break
                    }
                } catch [System.Threading.AbandonedMutexException] {
                    if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
                        try { $mutex.ReleaseMutex() } catch {}
                        $held = $false
                    }
                    break
                }
            }
        } catch [System.UnauthorizedAccessException] {
            $mutex = $null
            if ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks) {
                $held = $false
            }
        } catch {
            # PR 1098 r4 (adversary b32ea695 A7): any other mutex failure (WaitHandleCannotBeOpenedException for a
            # same-named object of another type, an I/O error) releases the exclusive lock stream before it escapes,
            # so an in-process caller never keeps the lock file open until finalization.
            if ($null -ne $mutex) { try { $mutex.Dispose() } catch {} }
            $mutex = $null
            if ($null -ne $lockStream) { try { $lockStream.Dispose() } catch {} }
            $lockStream = $null
            $held = $false
            throw
        }
        if ($held -and ([System.Diagnostics.Stopwatch]::GetTimestamp() -ge $deadlineTicks)) {
            if ($null -ne $mutex) {
                try { $mutex.ReleaseMutex() } catch {}
            }
            $held = $false
        }
        if (-not $held) {
            if ($null -ne $mutex) {
                try { $mutex.Dispose() } catch {}
                $mutex = $null
            }
            if ($null -ne $lockStream) {
                try { $lockStream.Dispose() } catch {}
                $lockStream = $null
            }
        }
    }
    return [pscustomobject]@{
        mutex  = $mutex
        stream = $lockStream
        held   = $held
        target = $lockTarget
    }
}

function Exit-BuildPackageLock {
    param($LockState)
    if ($null -eq $LockState) { return }
    if ($null -ne $LockState.stream) {
        try { $LockState.stream.Dispose() } catch {}
    }
    if ($null -eq $LockState.mutex) { return }
    if ($LockState.held) {
        try { $LockState.mutex.ReleaseMutex() } catch {}
        $LockState.held = $false
    }
    $LockState.mutex.Dispose()
    $LockState.mutex = $null
}

$dest = Join-Path $OutRoot $tag
# adversary A4 (r1): the lock is taken BEFORE the package directory is created, so no unbounded
# filesystem call on the lock target precedes the lock budget (PrepareLockTarget creates the lock's
# parent inside its own bounded worker and keys a not-yet-existing $dest by its resolved parent).
$pkgLock = Enter-BuildPackageLock -DestPath $dest
if (-not $pkgLock.held) {
    Exit-BuildPackageLock -LockState $pkgLock
    Write-Host "FAIL: timed out waiting for build-release lock on $dest" -ForegroundColor Red
    exit 11
}
$null = Register-EngineEvent -SourceIdentifier PowerShell.Exiting -Action {
    if ($script:pkgLock) { Exit-BuildPackageLock -LockState $script:pkgLock }
}
# Idempotent release (Exit-BuildPackageLock disposes once and clears the state); every typed exit below
# calls it first, and the finally at the end calls the same release again as the structural backstop.
function Clear-BuildPackageLock {
    if ($script:pkgLock) {
        Exit-BuildPackageLock -LockState $script:pkgLock
        $script:pkgLock = $null
    }
}
# PR 1098 r2/r3: the lock is released by a catch-less try/finally, which runs on a throw AND on every
# `exit N` below, so a live session's `& build-release.ps1` that exits 6/7/8/9/10 keeps no lock
# (adversary 6f597941 A3; Grok ask 7875742249 G1), even for an exit that forgot its Clear-BuildPackageLock.
# Never a script-scope trap (c949cb39): a trap never runs on `exit`, so a typed exit with no release in
# front of it left the lock held in a live session (PowerShell.Exiting fires only when the engine itself
# exits). The try has no catch, so nothing in it is swallowed or made conditional
# (test_venue_package_ffmpeg_layout treats a catch-less try body as unconditional).
try {
# adversary 0f93efd6 A1: publish into the canonical directory the lock is keyed by (every junction resolved at
# acquisition), never into a fresh resolution of the alias, so an -OutRoot junction repointed after the lock was taken
# cannot send this build into another builder's locked package.
if ([string]::IsNullOrEmpty([string]$pkgLock.target)) {
    Write-Host "FAIL: build-release lock carries no canonical target for $dest" -ForegroundColor Red
    Clear-BuildPackageLock
    exit 11
}
$dest = [string]$pkgLock.target
New-Item -ItemType Directory -Force -Path $dest | Out-Null
# This tag may already have a successful release. Retire its receipt before
# the first payload change so a failed rebuild cannot advertise the old kit.
$priorManifest = Join-Path $dest 'build-manifest.json'
if (Test-Path -LiteralPath $priorManifest) {
    # Sibling :573: the history sits beside the canonical package, not under a re-resolved -OutRoot alias.
    $outFull = Split-Path -Parent $dest
    $history = Join-Path $outFull '.manifest-history'
    [void][IO.Directory]::CreateDirectory($history)
    [IO.File]::Move($priorManifest, (Join-Path $history "$tag-$([guid]::NewGuid()).json"))
}
$destExe = Join-Path $dest ("MLVApp-" + $tag + ".exe")
Copy-Item -LiteralPath $builtExe -Destination $destExe -Force
$destOracleExe = $null
if ($builtOracleExe) {
    $oracleText = [System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes($builtOracleExe))
    $oracleStamp = [regex]::Match($oracleText, 'MLVAPP_BUILDSTAMP_v1\|sha=([0-9a-f]{40})\|dirty=([01])')
    if (-not $oracleStamp.Success -or $oracleStamp.Groups[1].Value -ne $head -or [int]$oracleStamp.Groups[2].Value -ne [int]$dirty) {
        Write-Host "FAIL: oracle provenance stamp mismatch in $builtOracleExe" -ForegroundColor Red
        Clear-BuildPackageLock
        exit 6
    }
    $destOracleExe = Join-Path $dest 'pipeline_tests.exe'
    Copy-Item -LiteralPath $builtOracleExe -Destination $destOracleExe -Force
}

# ---------------------------------------------------------------------------
# Make the artifact SELF-CONTAINED. The exe load-time imports the Qt6 DLLs and the
# MinGW runtime (objdump -p MLVApp.exe: Qt6Core/Gui/Multimedia/Network/OpenGL/
# OpenGLWidgets/Widgets, libgcc_s_seh-1, libgomp-1, libstdc++-6, libwinpthread-1).
# With only the exe in the artifact dir, the loader fails those imports BEFORE main()
# and the process dies with 0xC0000135 (STATUS_DLL_NOT_FOUND), silently breaking any
# reviewer/gate that points -ExePath at the artifact. Deploy the runtime next to it.
# ---------------------------------------------------------------------------
$deploy = [ordered]@{
    windeployqt        = $false
    mingwRuntimeDlls   = @()
    runtimeExtras      = @()
    runtimeExtrasDonor = $null
    ffmpegExe          = $null
    selfContained      = $false
}

# 1) Qt runtime + plugin subdirs (platforms/, imageformats/, iconengines/, styles/, tls/,
#    networkinformation/, generic/, multimedia/) + opengl32sw + D3Dcompiler, plus the MinGW
#    base runtime via --compiler-runtime. windeployqt scans the exe's imports, so it deploys
#    exactly the Qt set THIS binary links (and pulls e.g. Qt6Svg for the svg image/icon plugins).
$windeployqt = Join-Path $QtBin "windeployqt.exe"
if (-not (Test-Path -LiteralPath $windeployqt)) {
    Write-Host "FAIL: windeployqt not found at $windeployqt -- cannot make the artifact self-contained" -ForegroundColor Red
    Clear-BuildPackageLock
    exit 7
}
& $windeployqt --release --no-translations --compiler-runtime $destExe 2>&1 | Out-Host
if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: windeployqt failed ($LASTEXITCODE)" -ForegroundColor Red; Clear-BuildPackageLock; exit 7 }
$deploy.windeployqt = $true
try {
    $deploy['qtPlatforms'] = & (Join-Path $PSScriptRoot 'Install-QtProfilePlatform.ps1') -QtBin $QtBin -Package $dest
} catch {
    Write-Host "FAIL: Qt platform deployment failed: $_" -ForegroundColor Red
    Clear-BuildPackageLock
    exit 7
}

# 2) MinGW runtime DLLs. libgomp-1 (OpenMP) is NOT covered by --compiler-runtime, so copy the
#    full load-time set explicitly. Missing any one of these is a 0xC0000135 at launch.
$mingwRuntime = @('libgomp-1.dll','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll')
foreach ($dll in $mingwRuntime) {
    $src = Join-Path $MingwBin $dll
    if (-not (Test-Path -LiteralPath $src)) {
        Write-Host "FAIL: required MinGW runtime DLL not found: $src" -ForegroundColor Red
        Clear-BuildPackageLock
        exit 7
    }
    Copy-Item -LiteralPath $src -Destination (Join-Path $dest $dll) -Force
    $deploy.mingwRuntimeDlls += $dll
}

# 3) Non-Qt runtime payload windeployqt cannot know about: FFmpeg (av*/sw*), CUDA (cudart64_12,
#    igpu_recon_cuda + its .arch.json), and app data files (pixel_maps, releases). These are
#    runtime-loaded (not load-time imports) so they don't gate startup, but a reviewer/gate that
#    exercises GPU recon or FFmpeg needs them. Admit only the exact reviewed payload names from a
#    fully deployed donor release tree. A broad donor-directory mirror can smuggle an old
#    hash-named MLVApp executable, stale manifest, or unrelated file into a new artifact and make
#    its provenance ambiguous even when the launched executable is correctly stamped.
$donorCandidates = @(
    $RuntimeDonorDir,
    (Join-Path $SourceRoot 'platform\qt\build-release\release'),
    (Join-Path $SourceRoot 'platform\qt\build-current\release')
) | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Container) }
$donor = $donorCandidates | Select-Object -First 1
if ($donor) {
    $deploy.runtimeExtrasDonor = (Resolve-Path -LiteralPath $donor).Path
    foreach ($item in Get-ChildItem -LiteralPath $donor -Force) {
        if (-not (Test-ReviewedReleaseRuntimeExtraName -Name $item.Name)) { continue }
        if ($item.PSIsContainer) {
            throw "Reviewed runtime extra must be a file, not a directory: $($item.FullName)"
        }
        $target = Join-Path $dest $item.Name
        if (Test-Path -LiteralPath $target) { continue }   # already deployed by windeployqt / step 2
        Copy-Item -LiteralPath $item.FullName -Destination $target -Force
        $deploy.runtimeExtras += $item.Name
    }
} else {
    Write-Host "WARN: no runtime donor dir found (looked at -RuntimeDonorDir, platform/qt/build-release|build-current/release);" -ForegroundColor Yellow
    Write-Host "      FFmpeg DLLs/CUDA/data not mirrored. The exe will START (Qt+MinGW deployed) but those features are unavailable in this artifact." -ForegroundColor Yellow
}

# 3b) ffmpeg.exe (EXPORT-PRORES-FFMPEG-EXE-PACKAGE-1). Rendered export (ProRes and the other ffmpeg codecs) runs an
#     ffmpeg.exe beside the app, and no donor admission above names one. Install it on EVERY build from the pinned
#     in-repo payload (tools/gates/vendored-native-payloads.json id ffmpeg-windows-x86_64, platform/qt/FFmpeg/ffmpegWin64.zip)
#     with the same extractor and --verify-installed the hosted Windows release runs. Bounded; a failure stops the build.
$ffmpegInstall = Install-PinnedVendoredPayload -RepoRoot $SourceRoot -PayloadId 'ffmpeg-windows-x86_64' -ArchiveReference 'ffmpegWin64.zip' -OutputDir $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($dest) -TimeoutSec 600
$ffmpegExePath = Join-Path $dest 'ffmpeg.exe'
$ffmpegRows = @($ffmpegInstall.installed | Where-Object { [string]::Equals([string]$_.name, 'ffmpeg.exe', [StringComparison]::OrdinalIgnoreCase) })
if (-not $ffmpegInstall.ok -or $ffmpegRows.Count -ne 1 -or -not (Test-Path -LiteralPath $ffmpegExePath -PathType Leaf)) {
    Write-Host "FAIL: ffmpeg.exe was not installed from the pinned payload ffmpeg-windows-x86_64: $($ffmpegInstall.reason)" -ForegroundColor Red
    if ($ffmpegInstall.stderr) { Write-Host $ffmpegInstall.stderr }
    Clear-BuildPackageLock
    exit 9
}
try {
    $deploy.ffmpegExe = [ordered]@{
        payloadId = 'ffmpeg-windows-x86_64'
        bytes     = [long](Get-Item -LiteralPath $ffmpegExePath -Force).Length
        sha256    = (Get-FileHash -LiteralPath $ffmpegExePath -Algorithm SHA256).Hash.ToLowerInvariant()
    }
} catch {
    # A locked installed file is the typed failure, never an exception past it (adversary 32bf39a9-A2).
    Write-Host "FAIL: the installed $ffmpegExePath could not be read back: $($_.Exception.Message)" -ForegroundColor Red
    Clear-BuildPackageLock
    exit 9
}
if ($deploy.ffmpegExe.sha256 -cne [string]$ffmpegRows[0].sha256 -or $deploy.ffmpegExe.bytes -ne [long]$ffmpegRows[0].bytes) {
    Write-Host "FAIL: $ffmpegExePath changed after the extractor verified it" -ForegroundColor Red
    Clear-BuildPackageLock
    exit 9
}
Write-Host "OK: ffmpeg.exe installed from the pinned payload (sha256 $($deploy.ffmpegExe.sha256))" -ForegroundColor Green

# 4) Prove runnability. Launch the stamped exe with a SANITIZED PATH (system dirs only) so the
#    ONLY DLLs that can resolve are the ones just deployed beside it -- otherwise the Qt/MinGW
#    bins still on this process's PATH would mask a missing deploy and give a false pass.
#    `--batch --help` constructs the real QApplication (forcing the loader to resolve every
#    Qt6/MinGW import AND load the platforms/ plugin), prints help, and exits 0. A DLL-load
#    NTSTATUS here (0xC0000135 etc.) proves the deploy is incomplete -> fail closed.
$dllLoadFailures = @(-1073741515, -1073741701, -1073741511)  # 0xC0000135, 0xC000007B, 0xC0000139
$probeDir = Join-Path ([System.IO.Path]::GetTempPath()) ("mlvprobe-" + $tag + "-" + $PID + "-" + $runNonce)
if (Test-Path -LiteralPath $probeDir) { Remove-Item -LiteralPath $probeDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $probeDir | Out-Null
$cleanPath = @(
    (Join-Path $env:SystemRoot 'System32'),
    $env:SystemRoot,
    (Join-Path $env:SystemRoot 'System32\Wbem')
) -join ';'
$probeExit = $null; $probeTimedOut = $false; $probeKillConfirmed = $null; $probeKillError = ''
$savedPath = $env:Path
$savedQpa = $env:QT_QPA_PLATFORM
$savedPluginPath = $env:QT_QPA_PLATFORM_PLUGIN_PATH
$savedQtPath = $env:QT_PLUGIN_PATH
try {
    $env:Path = $cleanPath
    $env:QT_QPA_PLATFORM = 'windows'
    $env:QT_QPA_PLATFORM_PLUGIN_PATH = Join-Path $dest 'platforms'
    $env:QT_PLUGIN_PATH = $dest
    # PR 862 r8 (adversary 500e2892-A1): listed before the probe exists, so a timeout's kill can place other processes outside its tree.
    $probeBaseline = Get-PinnedPayloadBaseline
    $p = Start-Process -FilePath $destExe -ArgumentList '--batch','--help' `
        -WorkingDirectory $probeDir -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput (Join-Path $probeDir 'out.txt') `
        -RedirectStandardError  (Join-Path $probeDir 'err.txt')
    if ($p.WaitForExit(30000)) { $probeExit = $p.ExitCode }
    else {
        # Confirmed or said to be unconfirmed (adversary 32bf39a9-A3): a Kill that threw is never reported as killed.
        $probeStop = Stop-PinnedPayloadChild -Process $p -Baseline $probeBaseline
        $probeKillConfirmed = [bool]$probeStop.confirmed; $probeKillError = [string]$probeStop.killError
        $probeTimedOut = $true
    }
} finally {
    $env:Path = $savedPath
    $env:QT_QPA_PLATFORM = $savedQpa
    $env:QT_QPA_PLATFORM_PLUGIN_PATH = $savedPluginPath
    $env:QT_PLUGIN_PATH = $savedQtPath
    Remove-Item -LiteralPath $probeDir -Recurse -Force -ErrorAction SilentlyContinue
}
$probeDllFailure = ($null -ne $probeExit -and $dllLoadFailures -contains $probeExit)
$deploy.selfContained = (-not $probeDllFailure -and -not $probeTimedOut)
# PR 862 r10 (sol r9 B1 caller :247, the split): the stop kills the probe's root only; a stop that is not confirmed (a descendant still
# listed, a kill that threw, an exit not seen) is a typed FAIL with exit 10, never a WARN. A confirmed-killed timeout keeps its WARN.
$probeStopUnconfirmed = ($probeTimedOut -and -not $probeKillConfirmed)
$launchProbe = [ordered]@{
    mode             = '--batch --help'
    sanitizedPath    = $true
    exitCode         = $probeExit
    timedOut         = $probeTimedOut
    killConfirmed    = $probeKillConfirmed
    dllLoadFailure   = $probeDllFailure
    statusDllNotFound = ($probeExit -eq -1073741515)
}
if ($probeDllFailure) {
    # Adversary a7bf472f-A5: an NTSTATUS such as 0xC0000135 is a NEGATIVE Int32, which [uint32] refuses (it threw before exit 8); the
    # X8 format of the Int32 itself prints its two's-complement hex.
    Write-Host ("FAIL: artifact is NOT self-contained -- launch probe exited 0x{0:X8} (DLL load failure)" -f ([int]$probeExit)) -ForegroundColor Red
    # Adversary bf1ac39c-A8 (sibling of a7bf472f-A2): exit 8 is IMMEDIATE, ahead of the ffmpeg hold below (exit 9).
    Clear-BuildPackageLock
    exit 8
} elseif ($probeStopUnconfirmed) {
    # Adversary a7bf472f-A2: exit 10 is IMMEDIATE, so neither the ffmpeg hold below (exit 9) nor a manifest write that throws can end
    # the script first with another code.
    Write-Host "FAIL: launch probe timed out after 30s and its stop was NOT confirmed (root-only kill; pid $($p.Id) or a descendant may still run$(if ($probeKillError) { ": $probeKillError" })); exit 10, nothing recovered" -ForegroundColor Red
    Clear-BuildPackageLock
    exit 10
} elseif ($probeTimedOut) {
    # PR 862 r11 (Grok G8): a confirmed stop means the root was killed and no tree member was still LISTED; it does not prove that no
    # descendant is alive (adversary bf1ac39c-A4/A5, fa89f1b3-A6; card PINNED-PAYLOAD-KILL-TREE-DST-1), so the text claims no more.
    Write-Host "WARN: launch probe timed out after 30s (root killed, no tree member still listed; not proof that no descendant runs, see PINNED-PAYLOAD-KILL-TREE-DST-1); could not confirm self-contained launch" -ForegroundColor Yellow
} elseif ($probeExit -ne 0) {
    Write-Host "NOTE: launch probe resolved all DLLs (no 0xC0000135) but --batch --help returned $probeExit (likely environment, e.g. no interactive desktop)" -ForegroundColor Yellow
} else {
    Write-Host "OK: launch probe (--batch --help, sanitized PATH) exited 0 -- artifact is self-contained" -ForegroundColor Green
}

$manifest = [ordered]@{
    head = $head; dirty = $dirty; tag = $tag
    describe = $describe
    provenanceStampShaMatchesHead = $shaOk; provenanceStampSha = $stampSha; provenanceStampDirty = $stampDirty
    embeddedShas = @($embedded)
    exe = (Split-Path $destExe -Leaf); sha256 = (Get-FileHash -LiteralPath $destExe -Algorithm SHA256).Hash
    oracle = if ($destOracleExe) { (Split-Path $destOracleExe -Leaf) } else { $null }
    oracleSha256 = if ($destOracleExe) { (Get-FileHash -LiteralPath $destOracleExe -Algorithm SHA256).Hash } else { $null }
    qt = "6.10.2"; toolchain = "mingw1310"; builtUtc = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')
    host = $env:COMPUTERNAME
    selfContained = $deploy.selfContained; deploy = $deploy; launchProbe = $launchProbe
}
# Adversary ae560106-A1: a delete or rewrite of ffmpeg.exe after the readback above (the launch probe runs in between) left the
# manifest claiming a deploy that was gone. Re-read and re-hash it immediately before the manifest, and HOLD it open (FileShare.Read:
# no writer, no delete) until build-manifest.json is written, so the deploy.ffmpegExe record describes the file in the artifact.
# PR 862 r9 (sol r8 B1): the hold opens the pathname itself and refuses a symbolic link or junction (reason reparse-point), so the
# held handle is the file entry at $ffmpegExePath, which can be neither renamed, unlinked nor rewritten until it is released.
$ffmpegHold = Open-PinnedFileHold -Path $ffmpegExePath -ExpectedSha256 $deploy.ffmpegExe.sha256 -ExpectedBytes $deploy.ffmpegExe.bytes
if (-not $ffmpegHold.ok) {
    Clear-BuildPackageLock; Write-Host "FAIL: ffmpeg.exe changed before build-manifest.json was written: $($ffmpegHold.reason)" -ForegroundColor Red
    exit 9
}
try {
    $qtStreams = [Collections.Generic.List[IO.Stream]]::new()
    try {
        $holdHelper = Join-Path $PSScriptRoot 'Open-QtPlatformHolds.ps1'
        if (-not (Test-Path -LiteralPath $holdHelper)) { $holdHelper = Join-Path $SourceRoot 'tools/Open-QtPlatformHolds.ps1' }
        & $holdHelper -Package $dest -Hashes $deploy.qtPlatforms -Streams $qtStreams
        $manifest | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $dest "build-manifest.json") -Encoding UTF8
    } finally {
        foreach ($stream in $qtStreams) { $stream.Dispose() }
    }
} finally {
    $ffmpegHold.stream.Dispose()
}
Write-Host "OK -> $destExe" -ForegroundColor Green
Write-Host "    embedded-SHA==HEAD: $shaOk ; self-contained: $($deploy.selfContained) ; manifest written"
} finally {
    Exit-BuildPackageLock -LockState $pkgLock
    $script:pkgLock = $null
}
if (-not $shaOk -or -not $stampDirtyOk) { exit 6 }
