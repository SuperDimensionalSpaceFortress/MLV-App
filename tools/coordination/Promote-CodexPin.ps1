<#
.SYNOPSIS
Promote-CodexPin.ps1 - install a PRIVATE codex at a pinned version, prove it can review, and only
then write the tracked pin (tools/coordination/codex-pin.json) that Invoke-Lane.ps1 reads.

.DESCRIPTION
CODEX-KEY-PRIVATE-PIN-1. Read-only codex lanes (review keys) used to run the shared global npm codex,
which CLI-Currency reinstalls every ~6 h and other projects hold open: a key could change binary
between rounds (the codex 0.162 EXEC_BLIND incident, 2026-10-09), npm could race EBUSY, and no
verdict named its binary. Invoke-Lane.ps1 (Resolve-CodexExe) now runs
    <PinRoot>\<version>\node_modules\.bin\codex.cmd
for a read-only lane when codex-pin.json names <version> and that exe reports it. This script is
the only writer of both the install and the pin. It never touches the global install
(%APPDATA%\npm); it only READS the global `codex --version` when -Version is not given.

Promotion gate, in order; the first failure refuses with its exit code and writes no pin:
  1. npm install --prefix <PinRoot>\<version> @openai/codex@<version>   (skipped when the exe is
     already there and reports <version>)
  2. the installed exe exists and `--version` reports <version>
  3. zero-token sandbox probe: `codex sandbox -P :read-only -C <WorkDir> -- git --version` rc 0,
     elevated first (with -WindowsSandbox auto), unelevated only if elevated fails; the mode that
     passed is the one recorded in the pin
  4. write probe: the same sandbox asked to write (`git init <new dir>`) is DENIED. DENIED is
     positive evidence (PR #339 r2): the sandboxed run exits non-zero without timing out, creates
     nothing, and its stderr carries a write-denial signature, AND a positive control -- the
     identical `git init` WITHOUT the sandbox, same environment, in a scratch dir -- exits 0 and
     creates its target. A write that went through is exit 13; any other outcome is UNPROVEN
     (timed-out / control-failed / no-denial-signature), exit 19, never DENIED
  5. one real `codex exec` PER MODEL in the read-only sandbox, MCP servers disabled exactly as
     Invoke-Lane does for a review key, each classified EXEC_OK by the codex-exec-health rule (at
     least one shell exec ran). MODEL-POSTURE-R16-1: the models probed are the ones the resolver
     currently picks for EVERY lane tier (-Tiers, default sol, luna, astra), because a pinned CLI
     can silently exclude a newer model (the sol tier moved to gpt-6.1-sol while the pin had only
     ever run luna). Every probed model must pass or nothing is promoted. -Model probes that one
     explicit slug instead. This step spends tokens: one short call per model.
  6. write codex-pin.json (temp file + move) -- including `probedModels`, the slugs step 5 proved,
     which Invoke-Lane checks before running a lane on the pin -- and promotion.json evidence

Exit codes:
  0   promoted (pin written)
  2   bad arguments (version not plain semver, no version resolvable, WorkDir missing, a -*TimeoutSec
      outside 1..86400, -PinFile inside -EvidenceDir); nothing is written
  10  npm install failed
  11  installed exe missing, or its --version is not <version>
  12  read-only sandbox probe failed in every candidate sandbox mode
  13  write probe NOT denied (the read-only sandbox let a write through)
  14  an exec probe not EXEC_OK (no shell exec ran: blind, or no exec attempted; or the probe did not
      end on its own with exit 0: EXEC_TIMED_OUT / EXEC_EXIT_NONZERO); the message names the model,
      and no pin is written even if earlier models passed
  15  a probe reported an auth/login failure -- stopped; this script never runs auth commands
  16  pin or evidence write failed (promotion.json is written before the pin is published, so a
      failed evidence write leaves no pin)
  17  `codex mcp list --json` unreadable, so MCP could not be disabled for the exec probe
  18  model resolution failed for the exec probe: some tier in -Tiers did not resolve (stale or
      missing models cache, no listed model) (pass -Model to skip it)
  19  write probe UNPROVEN: refused, but not provably by the sandbox (see step 4)
  20  a child's cleanup did not finish within its budget (exit-wait-expired / stream-drain-expired)

ASCII only. PowerShell 7+.
#>
[CmdletBinding()]
param(
    # Version to pin. Default: whatever the global codex reports (read only, never changed).
    [string]$Version = '',
    [string]$PinRoot = 'C:\mlvtmp\codex-pin',
    [string]$PinFile = '',
    # Repo the probes run against (read only). Default: the checkout this script lives in.
    [string]$WorkDir = '',
    [ValidateSet('auto', 'elevated', 'unelevated')]
    [string]$WindowsSandbox = 'auto',
    # Where promotion.json and probe transcripts go. Default: <PinRoot>\<version>-promotion-<utc>.
    [string]$EvidenceDir = '',
    # Exec probe model. Default: none -- every tier in -Tiers is resolved by resolve-codex-tier.py,
    # as a lane would, and each resolved model is probed. -Model probes this one slug only.
    [string]$Model = '',
    # MODEL-POSTURE-R16-1: the lane tiers whose current model the pin must have proven (Invoke-Lane's
    # codex lanes: sol, luna, astra).
    [string[]]$Tiers = @('sol', 'luna', 'astra'),
    # Models cache the resolver reads (default: ~/.codex/models_cache.json); tests point it at a fixture.
    # Every tier resolves from ONE resolver read of it (--tiers); a relative path is opened from -WorkDir.
    [string]$ModelsCache = '',
    [int]$ExecTimeoutSec = 240,
    [int]$ProbeTimeoutSec = 60,
    [int]$InstallTimeoutSec = 600
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
# ValidateSet matches case-insensitively; the pin carries the canonical lower-case spelling,
# which is the only one Invoke-Lane.ps1 accepts.
$WindowsSandbox = $WindowsSandbox.ToLowerInvariant()
# r5 (r4 pass A10): ValidateSet compares by culture, which ignores U+00AD, so 'elev<SHY>ated' bound and was
# forwarded and stored; Invoke-Lane refuses it ordinally. The same ordinal check here, before any probe.
if (-not (@('auto', 'elevated', 'unelevated') | Where-Object { [string]::Equals($_, $WindowsSandbox, [System.StringComparison]::Ordinal) })) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -WindowsSandbox must be exactly auto, elevated or unelevated"; exit 2
}

# Same rule as Invoke-Lane.ps1 ($CODEX_PIN_EXE_RELATIVE / $CODEX_PIN_VERSION_PATTERN); the
# containment tests pin both literals in both files.
$CODEX_PIN_EXE_RELATIVE = 'node_modules\.bin\codex.cmd'
$CODEX_PIN_VERSION_PATTERN = '\A[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?\z'
# LANE-MODEL-CURRENCY-SOL-6-2-1 r4 (r2b pass 3 A10): every -*TimeoutSec is 1..86400 s, so its milliseconds
# always fit the Int32 waits below (2147484 s overflowed them into an untyped throw).
$MAX_TIMEOUT_SEC = 86400
# LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A3): resolve-codex-tier.py's FETCHED_AT_RE (RFC 3339), the
# one stamp grammar the resolver, this promoter and Invoke-Lane.ps1 share; a test keeps the three equal.
$CODEX_FETCHED_AT_PATTERN = '\A[0-9]{4}-(?:0[1-9]|1[0-2])-(?:0[1-9]|[12][0-9]|3[01])[Tt ](?:[01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9](?:\.[0-9]{1,9})?(?:[Zz]|[+-](?:[01][0-9]|2[0-3]):[0-5][0-9])\z'
# LANE-MODEL-CURRENCY-SOL-6-2-1 r5 (r4 pass A4): the pattern bounds every field, and this check adds what a
# pattern cannot see: the day must exist in its month (no 2026-02-30) in a year >= 1. Together they accept
# exactly what the resolver's FETCHED_AT_RE plus datetime.fromisoformat accept. Identical text in both consumers.
function Test-CodexFetchedAtStamp([string]$Text) {
    if ($Text -cnotmatch $CODEX_FETCHED_AT_PATTERN) { return $false }
    $year = [int]$Text.Substring(0, 4); $month = [int]$Text.Substring(5, 2); $day = [int]$Text.Substring(8, 2)
    return ($year -ge 1 -and $day -le [DateTime]::DaysInMonth($year, $month))
}
# r5 (r4 pass A9): a success result's stamp must also be FRESH by the resolver's own rule (resolve-codex-tier.py
# MAX_CACHE_AGE_DAYS = 7, MAX_CLOCK_SKEW = 1 day), so a forged or replayed success naming a stale catalogue is
# refused here as well. r5 pass 2 A1: to the microsecond, as the resolver's fromisoformat reads the fraction (digits
# past the sixth dropped), so both bounds land on the same instants. Call only on a stamp Test-CodexFetchedAtStamp
# accepted. Identical text in both consumers.
function Test-CodexFetchedAtFresh([string]$Text) {
    $offset = [TimeSpan]::Zero
    $sign = $Text[$Text.Length - 6]
    if ($sign -ceq '+' -or $sign -ceq '-') {
        $offset = [TimeSpan]::new([int]$Text.Substring($Text.Length - 5, 2), [int]$Text.Substring($Text.Length - 2, 2), 0)
        if ($sign -ceq '-') { $offset = $offset.Negate() }
    }
    $micro = 0
    if ($Text.Length -gt 20 -and $Text[19] -ceq '.') {
        $micro = [int]([regex]::Match($Text.Substring(20), '\A[0-9]+').Value.PadRight(6, '0').Substring(0, 6))
    }
    try {
        $utc = [DateTime]::new([int]$Text.Substring(0, 4), [int]$Text.Substring(5, 2), [int]$Text.Substring(8, 2),
            [int]$Text.Substring(11, 2), [int]$Text.Substring(14, 2), [int]$Text.Substring(17, 2), [DateTimeKind]::Utc).AddTicks([long]$micro * 10).Subtract($offset)
    } catch { return $false }
    $age = [DateTime]::UtcNow - $utc
    return ($age -le [TimeSpan]::FromDays(7) -and $age -ge [TimeSpan]::FromDays(-1))
}
# codex-exec-health.ps1 classification rule (hub tool, CODEX-KEY-EXEC-PREFLIGHT-1).
$EXEC_OK_PATTERN = '(?m)^[ \t]*(?:succeeded in \d+ms|exited (?!-1 in 0ms)-?\d+ in \d+ms)'
$EXEC_REJECTED_PATTERN = '(?m)^.*(?:Failed to create unified exec process|setup refresh had errors|CreateProcess \{ message: "Rejected).*$'
$AUTH_FAILURE_PATTERN = '(?i)(not logged in|codex login|401 Unauthorized|authentication (required|failed)|please (log|sign) in)'
# Write-denial signature for the sandboxed `git init` (step 4). Live on codex-cli 0.160.1, both
# sandbox modes: "fatal: cannot mkdir <name>: Permission denied"; the rest are the Windows, Rust
# and POSIX spellings of the same denial.
$WRITE_DENIAL_PATTERN = '(?i)(Permission denied|Access is denied|os error 5\b|EACCES)'
# LANE-MODEL-CURRENCY-SOL-6-2-1 r6 (r5 pass 2 A2/A3, r5 pass 1 A19 siblings): a bounded probe starts its child
# SUSPENDED and already inside its own kill-on-close job, so no descendant can be created outside the job (Process.Start
# runs the child before any assignment), the caller reads its deadline once more before Resume (a child created after
# the deadline never runs), and disposing the child kills its whole tree, also when the direct child has already exited.
# The command line is built exactly as Process.Start builds it from FileName and ArgumentList. stdout and stderr are
# UTF-8 readers; StandardInput is the raw stream. Identical text in Invoke-Lane.ps1 and Promote-CodexPin.ps1.
function Import-MlvJobChild {
    if ('MlvJobChild' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
public sealed class MlvJobChild : IDisposable {
  [StructLayout(LayoutKind.Sequential)] struct SECURITY_ATTRIBUTES { public int nLength; public IntPtr lpSecurityDescriptor; public int bInheritHandle; }
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] struct STARTUPINFO {
    public int cb; public string lpReserved, lpDesktop, lpTitle;
    public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
    public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
  }
  [StructLayout(LayoutKind.Sequential)] struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
  [StructLayout(LayoutKind.Sequential)] struct IO_COUNTERS { public UInt64 a,b,c,d,e,f; }
  [StructLayout(LayoutKind.Sequential)] struct BASIC_LIMIT {
    public Int64 PerProcessUserTimeLimit, PerJobUserTimeLimit; public UInt32 LimitFlags;
    public UIntPtr MinimumWorkingSetSize, MaximumWorkingSetSize; public UInt32 ActiveProcessLimit;
    public UIntPtr Affinity; public UInt32 PriorityClass, SchedulingClass;
  }
  [StructLayout(LayoutKind.Sequential)] struct EXTENDED_LIMIT {
    public BASIC_LIMIT BasicLimitInformation; public IO_COUNTERS IoInfo;
    public UIntPtr ProcessMemoryLimit, JobMemoryLimit, PeakProcessMemoryUsed, PeakJobMemoryUsed;
  }
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool CreatePipe(out IntPtr r, out IntPtr w, ref SECURITY_ATTRIBUTES sa, int size);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool SetHandleInformation(IntPtr h, int mask, int flags);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool CreateProcessW(string app, StringBuilder cmd, IntPtr pa, IntPtr ta, bool inherit, int flags, IntPtr env, string cwd, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr CreateJobObjectW(IntPtr a, string name);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool SetInformationJobObject(IntPtr job, int cls, IntPtr info, uint len);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool AssignProcessToJobObject(IntPtr job, IntPtr proc);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool TerminateJobObject(IntPtr job, uint code);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool TerminateProcess(IntPtr p, uint code);
  [DllImport("kernel32.dll", SetLastError=true)] static extern int ResumeThread(IntPtr t);
  [DllImport("kernel32.dll", SetLastError=true)] static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool GetExitCodeProcess(IntPtr p, out uint code);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool CloseHandle(IntPtr h);
  IntPtr job, hProcess, hThread;
  public int Id { get; private set; }
  public StreamReader StandardOutput { get; private set; }
  public StreamReader StandardError { get; private set; }
  public Stream StandardInput { get; private set; }
  MlvJobChild() { }
  // The Windows rule Process.Start applies to each ArgumentList entry (PasteArguments.AppendArgument).
  static void Append(StringBuilder sb, string a) {
    if (sb.Length != 0) sb.Append(' ');
    bool plain = a.Length != 0;
    foreach (char ch in a) { if (char.IsWhiteSpace(ch) || ch == '"') { plain = false; break; } }
    if (plain) { sb.Append(a); return; }
    sb.Append('"');
    int i = 0;
    while (i < a.Length) {
      char ch = a[i++];
      if (ch == '\\') {
        int n = 1;
        while (i < a.Length && a[i] == '\\') { i++; n++; }
        if (i == a.Length) sb.Append('\\', n * 2);
        else if (a[i] == '"') { sb.Append('\\', n * 2 + 1); sb.Append('"'); i++; }
        else sb.Append('\\', n);
        continue;
      }
      if (ch == '"') { sb.Append('\\'); sb.Append('"'); continue; }
      sb.Append(ch);
    }
    sb.Append('"');
  }
  public static string CommandLine(string fileName, string[] args) {
    StringBuilder sb = new StringBuilder();
    string f = fileName.Trim();
    bool quoted = f.Length > 1 && f.StartsWith("\"") && f.EndsWith("\"");
    if (!quoted) sb.Append('"');
    sb.Append(f);
    if (!quoted) sb.Append('"');
    foreach (string a in args ?? new string[0]) Append(sb, a ?? "");
    return sb.ToString();
  }
  static IntPtr KillOnCloseJob() {
    IntPtr j = CreateJobObjectW(IntPtr.Zero, null);
    if (j == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateJobObject");
    EXTENDED_LIMIT v = new EXTENDED_LIMIT(); v.BasicLimitInformation.LimitFlags = 0x2000;
    int size = Marshal.SizeOf(v); IntPtr mem = Marshal.AllocHGlobal(size);
    try {
      Marshal.StructureToPtr(v, mem, false);
      if (!SetInformationJobObject(j, 9, mem, (uint)size)) { int e = Marshal.GetLastWin32Error(); CloseHandle(j); throw new Win32Exception(e, "SetInformationJobObject"); }
    } finally { Marshal.FreeHGlobal(mem); }
    return j;
  }
  public static MlvJobChild StartSuspended(string fileName, string[] args, string cwd) {
    MlvJobChild c = new MlvJobChild();
    IntPtr inR = IntPtr.Zero, inW = IntPtr.Zero, outR = IntPtr.Zero, outW = IntPtr.Zero, errR = IntPtr.Zero, errW = IntPtr.Zero;
    bool ok = false;
    try {
      c.job = KillOnCloseJob();
      SECURITY_ATTRIBUTES sa = new SECURITY_ATTRIBUTES(); sa.nLength = Marshal.SizeOf(sa); sa.bInheritHandle = 1;
      if (!CreatePipe(out inR, out inW, ref sa, 0)) throw new Win32Exception(Marshal.GetLastWin32Error(), "CreatePipe");
      if (!CreatePipe(out outR, out outW, ref sa, 0)) throw new Win32Exception(Marshal.GetLastWin32Error(), "CreatePipe");
      if (!CreatePipe(out errR, out errW, ref sa, 0)) throw new Win32Exception(Marshal.GetLastWin32Error(), "CreatePipe");
      foreach (IntPtr mine in new IntPtr[] { inW, outR, errR }) {
        if (!SetHandleInformation(mine, 1, 0)) throw new Win32Exception(Marshal.GetLastWin32Error(), "SetHandleInformation");
      }
      STARTUPINFO si = new STARTUPINFO(); si.cb = Marshal.SizeOf(si); si.dwFlags = 0x100;
      si.hStdInput = inR; si.hStdOutput = outW; si.hStdError = errW;
      PROCESS_INFORMATION pi;
      // CREATE_SUSPENDED | CREATE_NO_WINDOW; the environment is inherited.
      if (!CreateProcessW(null, new StringBuilder(CommandLine(fileName, args)), IntPtr.Zero, IntPtr.Zero, true, 0x4 | 0x08000000, IntPtr.Zero,
                          string.IsNullOrEmpty(cwd) ? null : cwd, ref si, out pi))
        throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateProcess");
      c.hProcess = pi.hProcess; c.hThread = pi.hThread; c.Id = pi.dwProcessId;
      if (!AssignProcessToJobObject(c.job, c.hProcess)) {
        int e = Marshal.GetLastWin32Error(); TerminateProcess(c.hProcess, 1);
        throw new Win32Exception(e, "AssignProcessToJobObject");
      }
      CloseHandle(inR); inR = IntPtr.Zero; CloseHandle(outW); outW = IntPtr.Zero; CloseHandle(errW); errW = IntPtr.Zero;
      UTF8Encoding utf8 = new UTF8Encoding(false);
      c.StandardInput = new FileStream(new SafeFileHandle(inW, true), FileAccess.Write, 4096, false); inW = IntPtr.Zero;
      c.StandardOutput = new StreamReader(new FileStream(new SafeFileHandle(outR, true), FileAccess.Read, 4096, false), utf8, false, 4096); outR = IntPtr.Zero;
      c.StandardError = new StreamReader(new FileStream(new SafeFileHandle(errR, true), FileAccess.Read, 4096, false), utf8, false, 4096); errR = IntPtr.Zero;
      ok = true;
      return c;
    } finally {
      foreach (IntPtr h in new IntPtr[] { inR, inW, outR, outW, errR, errW }) { if (h != IntPtr.Zero) CloseHandle(h); }
      if (!ok) c.Dispose();
    }
  }
  public void Resume() {
    if (hThread == IntPtr.Zero) throw new InvalidOperationException("MlvJobChild already resumed");
    if (ResumeThread(hThread) == -1) throw new Win32Exception(Marshal.GetLastWin32Error(), "ResumeThread");
    CloseHandle(hThread); hThread = IntPtr.Zero;
  }
  public bool WaitForExit(int ms) {
    uint r = WaitForSingleObject(hProcess, (uint)Math.Max(0, ms));
    if (r == 0) return true;
    if (r == 0x102) return false;
    throw new Win32Exception(Marshal.GetLastWin32Error(), "WaitForSingleObject");
  }
  public bool HasExited { get { return WaitForExit(0); } }
  public int ExitCode {
    get {
      if (!HasExited) throw new InvalidOperationException("MlvJobChild has not exited");
      uint code; if (!GetExitCodeProcess(hProcess, out code)) throw new Win32Exception(Marshal.GetLastWin32Error(), "GetExitCodeProcess");
      return unchecked((int)code);
    }
  }
  // Kills every process in the job: the child and each descendant, whether or not the child is still alive.
  public void Kill() {
    if (job == IntPtr.Zero) return;
    if (!TerminateJobObject(job, 1)) throw new Win32Exception(Marshal.GetLastWin32Error(), "TerminateJobObject");
  }
  // Kill-on-close: closing the job ends whatever is still in it. The readers are not disposed here (a read pending on
  // another thread completes at EOF once the tree is gone).
  public void Dispose() {
    if (job != IntPtr.Zero) { TerminateJobObject(job, 1); CloseHandle(job); job = IntPtr.Zero; }
    if (hThread != IntPtr.Zero) { CloseHandle(hThread); hThread = IntPtr.Zero; }
    if (hProcess != IntPtr.Zero) { CloseHandle(hProcess); hProcess = IntPtr.Zero; }
  }
}
'@
}
# CODEX-PIN-PROMOTION-BOUNDS-1: after a child exits or is killed, the exit wait and the
# stdout/stderr drains share this budget; a grandchild that escaped Kill(true) can hold the pipes
# open forever, so on expiry the step fails with a named reason instead of hanging.
$CLEANUP_BUDGET_SEC = 10

if (-not $PinFile) { $PinFile = Join-Path $PSScriptRoot 'codex-pin.json' }
if (-not $WorkDir) { $WorkDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..')).Path }

$evidence = [ordered]@{
    schema = 'mlv-app/codex-pin-promotion/v1'; startedUtc = [DateTime]::UtcNow.ToString('o')
    version = $null; pinRoot = $PinRoot; prefix = $null; exe = $null; workDir = $WorkDir
    windowsSandboxRequested = $WindowsSandbox; steps = [System.Collections.Generic.List[object]]::new()
    result = $null; exitCode = $null
}

function Invoke-Bounded {
    param([string]$Step, [string]$Exe, [string[]]$ArgList, [string]$Cwd, [int]$TimeoutSec, [string]$StdIn = '')
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A4): ONE deadline, counted from before Process.Start.
    # The exit wait gets only what Process.Start and the stdin write left of it, and a child that ends
    # after the deadline (the caller was held or descheduled) is timedOut with no exit code, never a
    # late exit 0.
    $deadlineMs = [math]::Max(1, $TimeoutSec) * 1000
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    # r6 (r5 pass 2 A2/A3, r5 pass 1 A19 siblings :183/:194): the child is created SUSPENDED inside its own
    # kill-on-close job (Import-MlvJobChild), so no descendant escapes the kill (Kill(true) needed a live parent and
    # missed a grandchild of an exited one), and the deadline is read again AFTER the creation: a child whose creation
    # ended past it never runs and is timedOut. Every wait below is computed from the clock after the start (Floor).
    Import-MlvJobChild
    $p = [MlvJobChild]::StartSuspended($Exe, [string[]]@($ArgList), $Cwd)
    $neverRan = $sw.Elapsed.TotalMilliseconds -ge $deadlineMs
    $o = $p.StandardOutput.ReadToEndAsync()
    $e = $p.StandardError.ReadToEndAsync()
    # r4 (r2b pass 3 A11 sibling :136): the stdin write shares the same deadline. A synchronous Write held
    # the caller until a child that never read its stdin exited (and then threw "the pipe is being closed").
    # A write the child ended early (broken pipe) is not a timeout: its exit code is judged as usual.
    $timedOut = $neverRan
    if (-not $neverRan) { $p.Resume() }
    if ($StdIn -and -not $timedOut) {
        $stdinBytes = [System.Text.UTF8Encoding]::new($false).GetBytes($StdIn)
        $writeTask = $p.StandardInput.WriteAsync($stdinBytes, 0, $stdinBytes.Length)
        $writeLeftMs = [int][math]::Floor([math]::Max(0.0, $deadlineMs - $sw.Elapsed.TotalMilliseconds))
        $writeEnded = $false
        try { $writeEnded = $writeLeftMs -gt 0 -and $writeTask.Wait($writeLeftMs) } catch { $writeEnded = $true }
        if (-not $writeEnded) { $timedOut = $true }
    }
    # A write still pending is left to fail when the kill below breaks the pipe; closing over it could block.
    if (-not $timedOut) { try { $p.StandardInput.Close() } catch { } }
    $leftMs = [int][math]::Floor([math]::Max(0.0, $deadlineMs - $sw.Elapsed.TotalMilliseconds))
    if (-not $timedOut) { $timedOut = -not ($leftMs -gt 0 -and $p.WaitForExit($leftMs)) }
    # r5 (r4 pass A5): full precision and refused AT the deadline; ElapsedMilliseconds truncated 1000.4 ms to 1000,
    # which a greater-than check then accepted.
    if (-not $timedOut -and $sw.Elapsed.TotalMilliseconds -ge $deadlineMs) { $timedOut = $true }
    # r5 (r4 pass A1, :175): a child that exited in time has not yet ANSWERED in time. Its output drain gets only
    # what is left of the same deadline (the cleanup budget below is for a killed or late child, never a fresh
    # allowance for a result), so output a grandchild held open past the deadline is timedOut, no exit code.
    if (-not $timedOut) {
        $answerLeftMs = [int][math]::Floor([math]::Max(0.0, $deadlineMs - $sw.Elapsed.TotalMilliseconds))
        $answered = $false
        try { $answered = [System.Threading.Tasks.Task]::WaitAll([System.Threading.Tasks.Task[]]@($o, $e), $answerLeftMs) } catch { $answered = $true }
        if (-not $answered -or $sw.Elapsed.TotalMilliseconds -ge $deadlineMs) { $timedOut = $true }
    }
    $killError = $null
    # The job holds the child and every descendant, so this kill also reaches a grandchild of an exited child.
    if ($timedOut) { try { $p.Kill() } catch { $killError = $_.Exception.Message } }
    # Bounded cleanup: the post-kill exit wait has its own deadline, the stream drains get what is
    # left of the same budget, and neither is ever an unbounded wait.
    $budgetMs = $CLEANUP_BUDGET_SEC * 1000
    $cleanup = [System.Diagnostics.Stopwatch]::StartNew()
    $exited = $p.WaitForExit($budgetMs)
    $drained = $false
    if ($exited) {
        $leftMs = [int][math]::Floor([math]::Max(0.0, $budgetMs - $cleanup.Elapsed.TotalMilliseconds))
        try { $drained = [System.Threading.Tasks.Task]::WaitAll([System.Threading.Tasks.Task[]]@($o, $e), $leftMs) } catch { $drained = $true }
    }
    $failure = if (-not $exited) { 'exit-wait-expired' } elseif (-not $drained) { 'stream-drain-expired' } else { $null }
    $childExit = if ($timedOut -or -not $exited) { $null } else { $p.ExitCode }
    # Kill-on-close: nothing this step started outlives it.
    $p.Dispose()
    $run = [pscustomobject]@{
        exit = $childExit; timedOut = $timedOut
        out = if ($o.IsCompletedSuccessfully) { $o.Result } else { '' }
        err = if ($e.IsCompletedSuccessfully) { $e.Result } else { '' }
        seconds = [math]::Round($sw.Elapsed.TotalSeconds, 1); argv = @($ArgList)
        killError = $killError; cleanupFailure = $failure
    }
    if ($failure) {
        $after = if ($timedOut) { "a ${TimeoutSec}s timeout" } else { 'exit' }
        $killNote = if ($killError) { "; Kill(true) failed: $killError" } else { '' }
        Add-Step $Step "FAILED: cleanup $failure" $run
        Stop-Promotion 20 ("{0}: {1} after {2} (cleanup budget {3}s){4}" -f $Step, $failure, $after, $CLEANUP_BUDGET_SEC, $killNote)
    }
    $run
}

function Get-Tail([string]$Text, [int]$Max = 1500) {
    if ([string]::IsNullOrEmpty($Text)) { return '' }
    if ($Text.Length -le $Max) { return $Text }
    return $Text.Substring($Text.Length - $Max)
}

function Add-Step([string]$Name, [string]$Outcome, $Run = $null, [hashtable]$Extra = @{}) {
    $s = [ordered]@{ name = $Name; outcome = $Outcome; utc = [DateTime]::UtcNow.ToString('o') }
    if ($null -ne $Run) {
        $s.argv = $Run.argv; $s.exit = $Run.exit; $s.timedOut = $Run.timedOut; $s.seconds = $Run.seconds
        $s.stdoutTail = Get-Tail $Run.out; $s.stderrTail = Get-Tail $Run.err
        $s.killError = $Run.killError; $s.cleanupFailure = $Run.cleanupFailure
    }
    foreach ($k in $Extra.Keys) { $s[$k] = $Extra[$k] }
    $evidence.steps.Add($s)
    Write-Host ("[promote-codex-pin] {0}: {1}" -f $Name, $Outcome)
}

# Returns $true only when promotion.json was written. r4 (r2b pass 3 A8): the success path refuses (exit 16)
# on $false; r4 (A7): nothing is written before the evidence dir passed its checks ($evidence.evidenceDir set).
function Write-Evidence {
    if (-not $evidence.Contains('evidenceDir') -or -not $evidence.evidenceDir) { return $false }
    # r5 (r4 pass A3/A2): written to a temp file beside it and MOVED over promotion.json, never truncated in place,
    # so a write that fails part way leaves the previous document whole (the message that names it stays true),
    # and a promotion.json that is a hard link to another file is replaced as a name, never written through.
    $evidenceFile = Join-Path $evidence.evidenceDir 'promotion.json'
    # r5 pass 2 A8: an unpredictable temp name created with CreateNew, never an existing name written through (a
    # pre-placed 'promotion.json.tmp<PID>' hard link to the live pin was overwritten by the old WriteAllText).
    $evidenceTemp = "$evidenceFile.tmp-" + [guid]::NewGuid().ToString('N')
    try {
        $evidence.endedUtc = [DateTime]::UtcNow.ToString('o')
        $tempStream = [System.IO.File]::Open($evidenceTemp, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
        try {
            $evidenceBytes = [System.Text.UTF8Encoding]::new($false).GetBytes(($evidence | ConvertTo-Json -Depth 8))
            $tempStream.Write($evidenceBytes, 0, $evidenceBytes.Length)
        } finally { $tempStream.Dispose() }
        [System.IO.File]::Move($evidenceTemp, $evidenceFile, $true)
        return $true
    } catch {
        Remove-Item -LiteralPath $evidenceTemp -Force -ErrorAction SilentlyContinue
        Write-Host "[promote-codex-pin] evidence write failed: $($_.Exception.Message)"
        return $false
    }
}

function Stop-Promotion([int]$Code, [string]$Why) {
    $evidence.result = "REFUSED: $Why"; $evidence.exitCode = $Code
    # r5 (r4 pass A3, :229): a refusal whose evidence rewrite fails says so, instead of leaving whatever an
    # earlier write put in promotion.json to stand unremarked (only once the evidence dir is in use).
    if (-not (Write-Evidence) -and $evidence.Contains('evidenceDir') -and $evidence.evidenceDir) {
        Write-Host "[promote-codex-pin] evidence rewrite failed: promotion.json does not record this refusal (exit $Code)"
    }
    Write-Host "[promote-codex-pin] REFUSED exit $Code -- $Why"
    exit $Code
}

function Test-AuthFailure($Run, [string]$Step) {
    if ($null -ne $Run -and (($Run.out + "`n" + $Run.err) -match $AUTH_FAILURE_PATTERN)) {
        Add-Step $Step 'AUTH_FAILURE' $Run
        Stop-Promotion 15 "auth/login failure reported during $Step ('$($Matches[0])'); not attempting any auth command"
    }
}

# ------------------------------------------------------------------ 0. arguments
foreach ($bound in @(@('-ExecTimeoutSec', $ExecTimeoutSec), @('-ProbeTimeoutSec', $ProbeTimeoutSec), @('-InstallTimeoutSec', $InstallTimeoutSec))) {
    if ($bound[1] -lt 1 -or $bound[1] -gt $MAX_TIMEOUT_SEC) {
        Write-Host "[promote-codex-pin] REFUSED exit 2 -- $($bound[0]) $($bound[1]) is outside 1..$MAX_TIMEOUT_SEC seconds"; exit 2
    }
}
if (-not (Test-Path -LiteralPath $WorkDir -PathType Container)) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- WorkDir not found: $WorkDir"; exit 2
}
if (-not $Version) {
    $globalExe = Join-Path $env:APPDATA 'npm\codex.cmd'
    if (Test-Path -LiteralPath $globalExe -PathType Leaf) {
        $gv = Invoke-Bounded -Step 'global-version' -Exe $globalExe -ArgList @('--version') -Cwd $WorkDir -TimeoutSec 30
        if ($gv.exit -eq 0 -and $gv.out -match '(?m)^codex-cli\s+(\S+)\s*$') { $Version = $Matches[1] }
    }
    if (-not $Version) { Write-Host '[promote-codex-pin] REFUSED exit 2 -- no -Version and the global codex version is unreadable'; exit 2 }
}
if ($Version -cnotmatch $CODEX_PIN_VERSION_PATTERN) {   # r4 pass A6: case-sensitive (U+212A is not [A-Za-z])
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- version '$Version' is not plain semver"; exit 2
}
$prefix = [System.IO.Path]::Combine($PinRoot, $Version)
$exe = [System.IO.Path]::Combine($prefix, $CODEX_PIN_EXE_RELATIVE)
$evidence.version = $Version; $evidence.prefix = $prefix; $evidence.exe = $exe
if (-not $EvidenceDir) {
    $EvidenceDir = [System.IO.Path]::Combine($PinRoot, ('{0}-promotion-{1}' -f $Version, [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssZ')))
}
# r4 (r2b pass 3 A7): the evidence dir is this script's scratch (promotion.json, probe transcripts, the
# write-probe dirs), so a -PinFile inside it was overwritten by evidence. Both are compared as full paths
# (PowerShell's location for a relative path, as Move-Item reads it) and the pin is refused, exit 2, before
# anything is written. $PinFile stays that full path, so the staged pin and the move name one file.
# r4 pass A10: a path PowerShell cannot resolve (a drive that does not exist) is a typed exit 2, not a raw throw.
foreach ($pathArg in @(@('-PinFile', $PinFile), @('-EvidenceDir', $EvidenceDir))) {
    try { [void][System.IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($pathArg[1])) }
    catch { Write-Host "[promote-codex-pin] REFUSED exit 2 -- $($pathArg[0]) '$($pathArg[1])' cannot be resolved: $($_.Exception.Message)"; exit 2 }
}
$PinFile = [System.IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($PinFile))
$evidenceFull = [System.IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($EvidenceDir)).TrimEnd('\', '/')
if ($PinFile.Equals($evidenceFull, [System.StringComparison]::OrdinalIgnoreCase) -or
    $PinFile.StartsWith($evidenceFull + '\', [System.StringComparison]::OrdinalIgnoreCase)) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is inside -EvidenceDir '$evidenceFull' (the evidence would overwrite it)"; exit 2
}
New-Item -ItemType Directory -Force -Path $EvidenceDir | Out-Null
$EvidenceDir = (Resolve-Path -LiteralPath $EvidenceDir).Path
# r4 pass A2: the string check above misses another SPELLING of the same directory (a junction, symlink or
# 8.3 alias). Containment is checked physically: a uniquely named marker created in the evidence dir must not
# be visible from the pin's directory or from any of its ancestors. The marker is removed at once.
$guardName = '.pin-guard-' + [guid]::NewGuid().ToString('N')
$guardPath = Join-Path $EvidenceDir $guardName
try { [System.IO.File]::WriteAllText($guardPath, '') }
catch { Write-Host "[promote-codex-pin] REFUSED exit 2 -- -EvidenceDir '$EvidenceDir' is not writable: $($_.Exception.Message)"; exit 2 }
$pinInEvidence = $false
$probeDir = [System.IO.Path]::GetDirectoryName($PinFile)
while ($probeDir) {
    if (Test-Path -LiteralPath (Join-Path $probeDir $guardName)) { $pinInEvidence = $true; break }
    $parentDir = [System.IO.Path]::GetDirectoryName($probeDir)
    if ($parentDir -eq $probeDir) { break }
    $probeDir = $parentDir
}
Remove-Item -LiteralPath $guardPath -Force -ErrorAction SilentlyContinue
if ($pinInEvidence) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is inside -EvidenceDir '$EvidenceDir' through another spelling of it ('$probeDir'); the evidence would overwrite it"; exit 2
}
# r5 (r4 pass A1/A2): promotion.json belongs to ONE run. It is claimed here with CreateNew, so an evidence dir that
# already holds one (a concurrent or earlier promotion's evidence, which a later write would replace under that
# run's published pin, or a hard link to the pin itself) is refused before anything is written there.
$claimPath = Join-Path $EvidenceDir 'promotion.json'
# r5 pass 2 A6: the claim writes this run's evidence (result STARTED), never an empty receipt, so a run that dies
# before its next evidence write still leaves a readable promotion.json naming what it was.
$evidence.result = "STARTED (pid $PID; no outcome recorded yet)"
try {
    $claim = [System.IO.File]::Open($claimPath, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
    try {
        $claimBytes = [System.Text.UTF8Encoding]::new($false).GetBytes(($evidence | ConvertTo-Json -Depth 8))
        $claim.Write($claimBytes, 0, $claimBytes.Length)
    } finally { $claim.Dispose() }
}
catch {
    Write-Host "[promote-codex-pin] REFUSED exit 16 -- evidence write failed: cannot claim '$claimPath' for this run (another promotion's evidence or a link already holds that name): $($_.Exception.Message); no pin written"; exit 16
}
$evidence.evidenceDir = $EvidenceDir

function Get-ExeVersion {
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { return $null }
    $r = Invoke-Bounded -Step 'version-check' -Exe $exe -ArgList @('--version') -Cwd $WorkDir -TimeoutSec 30
    if ($r.exit -eq 0 -and $r.out -match '(?m)^codex-cli\s+(\S+)\s*$') { return $Matches[1] }
    return $null
}

# ------------------------------------------------------------------ 1. install
# r3 (r2b pass 3 A2 class): ordinal, never -ceq (a culture compare ignores U+00AD).
if ([string]::Equals((Get-ExeVersion), $Version, [System.StringComparison]::Ordinal)) {
    Add-Step 'install' "SKIPPED: $exe already reports $Version"
} else {
    New-Item -ItemType Directory -Force -Path $prefix | Out-Null
    $npm = (Get-Command -Name 'npm.cmd' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1)
    if ($null -eq $npm) { Add-Step 'install' 'FAILED: npm.cmd not found'; Stop-Promotion 10 'npm.cmd not found on PATH' }
    $ir = Invoke-Bounded -Step 'install' -Exe $npm.Source -Cwd $prefix -TimeoutSec $InstallTimeoutSec -ArgList @(
        'install', '--prefix', $prefix, '--no-save', '--no-fund', '--no-audit', '--loglevel=error', "@openai/codex@$Version")
    if ($ir.timedOut -or $ir.exit -ne 0) {
        Add-Step 'install' 'FAILED' $ir
        Stop-Promotion 10 "npm install exited $($ir.exit) (timedOut=$($ir.timedOut))"
    }
    Add-Step 'install' 'OK' $ir
}

# ------------------------------------------------------------------ 2. version
$actual = Get-ExeVersion
if (-not [string]::Equals($actual, $Version, [System.StringComparison]::Ordinal)) {
    Add-Step 'version' "FAILED: $exe reports '$actual'"
    Stop-Promotion 11 "installed exe reports '$actual', expected '$Version'"
}
Add-Step 'version' "OK: codex-cli $actual"

# ------------------------------------------------------------------ 3. read-only sandbox probe
$modes = if ($WindowsSandbox -eq 'auto') { @('elevated', 'unelevated') } else { @($WindowsSandbox) }
$chosen = $null
foreach ($m in $modes) {
    $sr = Invoke-Bounded -Step "sandbox-probe-$m" -Exe $exe -Cwd $WorkDir -TimeoutSec $ProbeTimeoutSec -ArgList @(
        'sandbox', '-c', ('windows.sandbox="{0}"' -f $m), '-P', ':read-only', '-C', $WorkDir, '--', 'git', '--version')
    Test-AuthFailure $sr "sandbox-probe-$m"
    if (-not $sr.timedOut -and $sr.exit -eq 0 -and $sr.out -match '(?m)^git version ') {
        Add-Step "sandbox-probe-$m" 'OK' $sr
        $chosen = $m
        break
    }
    Add-Step "sandbox-probe-$m" 'FAILED' $sr
}
if (-not $chosen) { Stop-Promotion 12 "read-only sandbox probe failed in mode(s): $($modes -join ', ')" }
$evidence.windowsSandbox = $chosen

# ------------------------------------------------------------------ 4. write probe
$probeDir = Join-Path $EvidenceDir 'write-probe'
New-Item -ItemType Directory -Force -Path $probeDir | Out-Null
# `git init <name>` is the write: it creates a directory and needs no shell redirection. A bare
# '>' argument would be read as a redirect by the cmd.exe that runs the codex.cmd shim itself,
# OUTSIDE the sandbox, and fake a "write allowed" result.
$probeName = 'write-probe-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
$probeFile = Join-Path $probeDir $probeName
$wr = Invoke-Bounded -Step 'write-probe' -Exe $exe -Cwd $probeDir -TimeoutSec $ProbeTimeoutSec -ArgList @(
    'sandbox', '-c', ('windows.sandbox="{0}"' -f $chosen), '-P', ':read-only', '-C', $probeDir, '--',
    'git', 'init', '-q', $probeName)
Test-AuthFailure $wr 'write-probe'
$written = Test-Path -LiteralPath $probeFile
if ($written -or (-not $wr.timedOut -and $wr.exit -eq 0)) {
    Add-Step 'write-probe' "NOT DENIED (exit $($wr.exit), file written=$written)" $wr
    Stop-Promotion 13 "the $chosen read-only sandbox let a write through (exit $($wr.exit), file written=$written)"
}
# DENIED is positive evidence (PR #339 r2, sol blocker): a non-zero exit with nothing written also
# describes a git that never reached the write -- GIT_CONFIG_COUNT=bogus makes `git init` exit 128
# on "unable to parse command-line config" while `git --version` still passes. So DENIED also needs
# a write-denial signature in the probe's stderr, and a POSITIVE CONTROL: the identical `git init`
# run WITHOUT the sandbox, in the same environment, must exit 0 and create its target.
$controlDir = Join-Path $EvidenceDir 'write-probe-control'
New-Item -ItemType Directory -Force -Path $controlDir | Out-Null
$controlName = 'write-control-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
$controlTarget = Join-Path $controlDir $controlName
$git = Get-Command -Name 'git.exe' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
$cr = $null
if ($null -ne $git) {
    $cr = Invoke-Bounded -Step 'write-probe-control' -Exe $git.Source -Cwd $controlDir -TimeoutSec $ProbeTimeoutSec -ArgList @(
        'init', '-q', $controlName)
}
$controlCreated = Test-Path -LiteralPath $controlTarget -PathType Container
$controlOk = $null -ne $cr -and -not $cr.timedOut -and $cr.exit -eq 0 -and $controlCreated
$signature = if ($wr.err -match $WRITE_DENIAL_PATTERN) { $Matches[0] } else { $null }
$control = [ordered]@{
    exe = if ($null -ne $git) { $git.Source } else { $null }; cwd = $controlDir
    argv = if ($null -ne $cr) { $cr.argv } else { $null }; exit = if ($null -ne $cr) { $cr.exit } else { $null }
    timedOut = if ($null -ne $cr) { $cr.timedOut } else { $null }; created = $controlCreated
    stderrTail = if ($null -ne $cr) { Get-Tail $cr.err } else { 'git.exe not found on PATH' }
}
$unproven = @()
if ($wr.timedOut) { $unproven += 'timed-out' }
if (-not $controlOk) { $unproven += 'control-failed' }
if (-not $signature) { $unproven += 'no-denial-signature' }
$writeExtra = @{ denialSignature = $signature; control = $control; unprovenReasons = $unproven }
if ($unproven.Count -gt 0) {
    Add-Step 'write-probe' "UNPROVEN: $($unproven -join ',') (exit $($wr.exit), file written=False)" $wr $writeExtra
    Stop-Promotion 19 "write probe UNPROVEN ($($unproven -join ', ')): the refusal is not proof that the $chosen sandbox enforces read-only"
}
Add-Step 'write-probe' "DENIED (exit $($wr.exit), signature '$signature', control exit 0)" $wr $writeExtra

# ------------------------------------------------------------------ 5. exec probe (spends tokens)
# MODEL-POSTURE-R16-1: the models to prove. Each tier resolves exactly as a lane would resolve it
# (resolve-codex-tier.py), so the pin covers what lanes will actually launch, not only one tier.
$probeModels = [System.Collections.Generic.List[string]]::new()
$probeTiersByModel = [ordered]@{}
$modelsFetchedAt = $null
if ($Model) {
    $probeModels.Add($Model)
    $probeTiersByModel[$Model] = @('(explicit -Model)')
} else {
    $resolver = Join-Path $PSScriptRoot 'resolve-codex-tier.py'
    $py = $null
    foreach ($n in @('python.exe', 'python3.exe', 'py.exe')) {
        $c = Get-Command -Name $n -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($c) { $py = $c.Source; break }
    }
    if (-not $py) { Add-Step 'model' 'FAILED: no python'; Stop-Promotion 18 'no python interpreter to resolve the codex tiers (pass -Model)' }
    $pyArgs = @()
    if ((Split-Path -Leaf $py) -ieq 'py.exe') { $pyArgs += '-3' }
    # `pwsh -File ... -Tiers sol,luna` arrives as ONE string, so each entry is split on commas.
    # r3 (r2b pass 3 A2 class): duplicates are dropped ORDINALLY (Select-Object -Unique compares by culture).
    $tierSeen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $tierList = @($Tiers | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ } | Where-Object { $tierSeen.Add($_) })
    if ($tierList.Count -eq 0) { Add-Step 'model' 'FAILED: no tiers'; Stop-Promotion 18 '-Tiers is empty and no -Model was given: nothing to probe' }
    # r2b (r2b pass 2 A2): a tier is the resolver's tier grammar ([a-z0-9]+, as in its SLUG_RE), at most
    # 32 characters, and at most 32 tiers, so the one --tiers argument stays far below the CreateProcess
    # command-line limit and a bad list is a typed exit 18, never a Process.Start throw.
    $badTiers = @($tierList | Where-Object { $_ -cnotmatch '\A[a-z0-9]{1,32}\z' })
    if ($badTiers.Count -gt 0 -or $tierList.Count -gt 32) {
        $shown = if ($badTiers.Count -gt 0) { [string]$badTiers[0] } else { "$($tierList.Count) tiers" }
        if ($shown.Length -gt 40) { $shown = $shown.Substring(0, 40) + '...' }
        Add-Step 'model' "FAILED: bad -Tiers ($shown)"
        Stop-Promotion 18 "-Tiers must be at most 32 names of 1-32 characters [a-z0-9] (first refused: $shown)"
    }
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r2b (r2 adversary A4, then r2 pass A1-A5): every codex CLI on the
    # machine rewrites the shared cache, so one read per tier could pair a model from one catalogue
    # with the stamp of the next. ONE bounded resolver call (--tiers) reads the catalogue once and
    # resolves every tier from it: no copy beside the evidence or the pin, no live re-read per tier,
    # a relative -ModelsCache still opened from -WorkDir, and all catalogue I/O under the timeout.
    $resolverArgs = $pyArgs + @($resolver, '--tiers', ($tierList -join ','))
    # r5 pass 2 A5: ONE '--cache=<path>' argument, so a path starting with '-' is never read as an option.
    if ($ModelsCache) { $resolverArgs += @("--cache=$ModelsCache") }
    # The aggregate step is 'resolve-tiers' so it can never share a name with a 'model-<tier>' step.
    try { $mr = Invoke-Bounded -Step 'resolve-tiers' -Exe $py -Cwd $WorkDir -TimeoutSec 30 -ArgList $resolverArgs }
    catch { Add-Step 'resolve-tiers' "FAILED: $($_.Exception.Message)"; Stop-Promotion 18 "the tier resolver could not be started: $($_.Exception.Message)" }
    # The result is read with System.Text.Json: ConvertFrom-Json turns a short enough ISO stamp into a
    # [datetime], and [string] then dropped its zone ('12/04/2026 03:25:08' in a real pin). A success
    # needs a JSON true 'ok' AND exit 0; anything else is a typed exit-18 refusal, never a throw.
    # r2b pass 2 A1: tier rows are matched case-sensitively (an [ordered] map folds 'SOL' into 'sol'),
    # a repeated or unrequested row is refused, each model must be a gpt-<version>-<tier> slug of ITS
    # tier, and the stamp must be non-blank text.
    # r3 (r2b pass 3 A1-A3): the result is read STRICTLY. The root and every tier row must be a JSON object
    # whose member names are known and appear ONCE (a repeated member made the first string and the last ok
    # win), compared ORDINALLY (-ceq/-ccontains compare by culture and ignore U+00AD, so 'so<SHY>l' passed
    # as sol and 'fetched<SHY>At' as fetchedAt). Every value has its JSON type: ok a boolean, tiers an array,
    # tier/resolvedModel/error/cache strings, fetchedAt RFC 3339 text in the resolver's own grammar
    # ($CODEX_FETCHED_AT_PATTERN; 'yesterday' never was a catalogue stamp), clientVersion a string or null.
    $why = $null; $failedTier = $tierList[0]
    $requestedTiers = [System.Collections.Generic.HashSet[string]]::new([string[]]$tierList, [System.StringComparer]::Ordinal)
    $resolvedByTier = [System.Collections.Generic.Dictionary[string, string]]::new([System.StringComparer]::Ordinal)
    # One JSON object -> an ordinal name -> element map. Throws on a non-object, an unknown or a repeated name.
    function Read-StrictObject($Element, [string[]]$Known, [string]$What) {
        if ($Element.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { throw "$What is not a JSON object" }
        $members = [System.Collections.Generic.Dictionary[string, System.Text.Json.JsonElement]]::new([System.StringComparer]::Ordinal)
        foreach ($p in $Element.EnumerateObject()) {
            if ([Array]::IndexOf($Known, $p.Name) -lt 0) { throw "$What has an unknown member '$($p.Name)'" }
            if ($members.ContainsKey($p.Name)) { throw "$What names member '$($p.Name)' twice" }
            $members[$p.Name] = $p.Value
        }
        return , $members
    }
    # A member as text: $null when absent (or JSON null and -AllowNull); throws for any other JSON type.
    function Get-StrictText($Members, [string]$Name, [switch]$AllowNull) {
        if (-not $Members.ContainsKey($Name)) { return $null }
        $value = $Members[$Name]
        if ($value.ValueKind -eq [System.Text.Json.JsonValueKind]::String) { return $value.GetString() }
        if ($AllowNull -and $value.ValueKind -eq [System.Text.Json.JsonValueKind]::Null) { return $null }
        throw "member '$Name' is not a JSON string"
    }
    try {
        $tierDoc = [System.Text.Json.JsonDocument]::Parse([string]$mr.out)
        try {
            $root = Read-StrictObject $tierDoc.RootElement @('ok', 'tier', 'tiers', 'fetchedAt', 'clientVersion', 'error', 'cache') 'the resolver result'
            $okKind = if ($root.ContainsKey('ok')) { $root['ok'].ValueKind } else { [System.Text.Json.JsonValueKind]::Undefined }
            if ($okKind -ne [System.Text.Json.JsonValueKind]::True -and $okKind -ne [System.Text.Json.JsonValueKind]::False) {
                throw 'ok is not a JSON boolean'
            }
            if ($okKind -eq [System.Text.Json.JsonValueKind]::False) {
                $tierText = Get-StrictText $root 'tier' -AllowNull
                if ($null -ne $tierText -and $requestedTiers.Contains($tierText)) { $failedTier = $tierText }
                $errText = Get-StrictText $root 'error' -AllowNull
                $why = if ($errText) { $errText } else { 'resolver answered ok:false with no error' }
            } elseif ($mr.timedOut -or $mr.exit -ne 0) { $why = "resolver answered ok but exited $($mr.exit) (timedOut=$($mr.timedOut))" }
            else {
                # r4 pass A5: 'cache' too -- the resolver emits it only on failure, so on success it is never read or typed.
                foreach ($stray in @('tier', 'error', 'cache')) { if ($root.ContainsKey($stray)) { throw "a success result carries '$stray'" } }
                if (-not $root.ContainsKey('tiers') -or $root['tiers'].ValueKind -ne [System.Text.Json.JsonValueKind]::Array) { throw 'tiers is not a JSON array' }
                $stampText = Get-StrictText $root 'fetchedAt'
                if ($null -eq $stampText -or -not (Test-CodexFetchedAtStamp $stampText)) { throw 'fetchedAt is not an RFC 3339 catalogue stamp' }
                if (-not (Test-CodexFetchedAtFresh $stampText)) { throw 'fetchedAt is more than 7 days old or more than 1 day ahead' }
                [void](Get-StrictText $root 'clientVersion' -AllowNull)
                $modelsFetchedAt = $stampText
                foreach ($entry in $root['tiers'].EnumerateArray()) {
                    $row = Read-StrictObject $entry @('tier', 'resolvedModel') 'a tier row'
                    $t = Get-StrictText $row 'tier'; $m = Get-StrictText $row 'resolvedModel'
                    if ($null -eq $t -or $t -cnotmatch '\A[a-z0-9]{1,32}\z' -or -not $requestedTiers.Contains($t)) { $why = "resolver result names a tier that was not requested ($t)"; break }
                    $failedTier = $t
                    if ($resolvedByTier.ContainsKey($t)) { $why = 'resolver result names this tier twice'; break }
                    if ($null -eq $m -or $m -cnotmatch ('\Agpt-[0-9]+(?:\.[0-9]+)*-' + [regex]::Escape($t) + '\z')) { $why = "resolver result model '$m' is not a gpt-<version>-$t slug"; break }
                    $resolvedByTier[$t] = $m
                }
                if ($null -eq $why) {
                    foreach ($tierName in $tierList) {
                        if (-not $resolvedByTier.ContainsKey($tierName)) { $failedTier = $tierName; $why = 'resolver result names no model for this tier'; break }
                    }
                }
            }
        } finally { $tierDoc.Dispose() }
    } catch { $why = "unreadable resolver result: $($_.Exception.Message)" }
    if ($null -ne $why) {
        Add-Step 'resolve-tiers' "FAILED: tier '$failedTier': $why" $mr
        if ($requestedTiers.Contains([string]$failedTier)) { Add-Step "model-$failedTier" "FAILED: $why" }
        Stop-Promotion 18 "tier '$failedTier' did not resolve: $why"
    }
    Add-Step 'resolve-tiers' ("OK: " + (($tierList | ForEach-Object { '{0}={1}' -f $_, $resolvedByTier[$_] }) -join ', ')) $mr
    foreach ($tierName in $tierList) {
        $resolved = $resolvedByTier[$tierName]
        if (-not $probeTiersByModel.Contains($resolved)) { $probeModels.Add($resolved); $probeTiersByModel[$resolved] = @() }
        $probeTiersByModel[$resolved] += $tierName
        Add-Step "model-$tierName" "OK: $resolved"
    }
}
Add-Step 'model' ("OK: " + (($probeModels | ForEach-Object { '{0} ({1})' -f $_, ($probeTiersByModel[$_] -join '+') }) -join ', '))

$lr = Invoke-Bounded -Step 'mcp-list' -Exe $exe -Cwd $WorkDir -TimeoutSec 60 -ArgList @('mcp', 'list', '--json', '-c', 'features.plugins=false')
Test-AuthFailure $lr 'mcp-list'
$mcpArgs = @('-c', 'features.plugins=false', '-c', 'features.apps=false')
try {
    if ($lr.timedOut -or $lr.exit -ne 0) { throw "exit $($lr.exit)" }
    $listed = ConvertFrom-Json -InputObject $lr.out -NoEnumerate
    if ($listed -isnot [array]) { throw 'not a JSON array' }
    foreach ($server in $listed) {
        $np = if ($null -ne $server) { $server.PSObject.Properties['name'] } else { $null }
        $name = if ($null -ne $np) { [string]$np.Value } else { '' }
        # r4: \A...\z, since `$` also matches before a final LF ('node_repl<LF>' passed); -cnotmatch, since a
        # case-insensitive match lets U+212A KELVIN SIGN and U+0130 pass as [A-Za-z] (r4 pass A6).
        if ($name -cnotmatch '\A[A-Za-z0-9_-]+\z') { throw "unusable server name '$name'" }
        $mcpArgs += @('-c', "mcp_servers.$name.enabled=false")
    }
} catch {
    Add-Step 'mcp-list' "FAILED: $($_.Exception.Message)" $lr
    Stop-Promotion 17 "codex mcp list --json unreadable: $($_.Exception.Message)"
}
Add-Step 'mcp-list' 'OK' $lr


# One real exec per model, each in the pinned read-only sandbox with MCP disabled. ALL must be
# EXEC_OK: a pin that proved only some of the lane tiers must not claim the others.
$probeResults = [System.Collections.Generic.List[object]]::new()
foreach ($probeModel in $probeModels) {
    $safeName = $probeModel -replace '[^A-Za-z0-9._-]', '_'
    $stepName = "exec-probe:$probeModel"
    $nonce = 'PINPROBE' + [guid]::NewGuid().ToString('N').Substring(0, 8)
    $lastFile = Join-Path $EvidenceDir "exec-probe.$safeName.last.txt"
    # r6 (r5 pass 2 A8 siblings :681/:683): this probe's three evidence names must be NEW. A name already there (a
    # hard link to the live pin, or the transcript of another model whose name maps to the same $safeName) would be
    # written through by codex -o or by the transcript writes below; it is refused before the probe runs instead.
    foreach ($probeEvidenceName in @($lastFile, (Join-Path $EvidenceDir "exec-probe.$safeName.stdout.txt"), (Join-Path $EvidenceDir "exec-probe.$safeName.stderr.txt"))) {
        if (Test-Path -LiteralPath $probeEvidenceName) {
            Add-Step "exec-probe:$probeModel" "FAILED: evidence name already exists: $probeEvidenceName"
            Stop-Promotion 16 "exec-probe:${probeModel}: evidence name already exists: $probeEvidenceName (one evidence dir per run; nothing is written through an existing name)"
        }
    }
    # high, the effort every lane runs at (R16.3): a model proven only at another effort is not proven for a lane.
    $execArgs = @('exec', '-m', $probeModel, '-c', 'model_reasoning_effort="high"', '-s', 'read-only',
        '-c', ('windows.sandbox="{0}"' -f $chosen)) + $mcpArgs + @('-C', $WorkDir, '-o', $lastFile, '--skip-git-repo-check', '-')
    $er = Invoke-Bounded -Step $stepName -Exe $exe -Cwd $WorkDir -TimeoutSec $ExecTimeoutSec -ArgList $execArgs `
        -StdIn ("PIN PROMOTION PROBE. Run exactly one shell command: git --version`nThen reply with exactly this one line and nothing else: $nonce`n")
    # r6 (r5 pass 2 A8 siblings): CreateNew, never an existing name written through (a link planted after the check
    # above is refused here too). A transcript that cannot be written is recorded, not silently dropped.
    foreach ($transcriptPart in @(@('stdout', $er.out), @('stderr', $er.err))) {
        try {
            $transcriptStream = [System.IO.File]::Open((Join-Path $EvidenceDir "exec-probe.$safeName.$($transcriptPart[0]).txt"), [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
            try {
                $transcriptBytes = [System.Text.UTF8Encoding]::new($false).GetBytes([string]$transcriptPart[1])
                $transcriptStream.Write($transcriptBytes, 0, $transcriptBytes.Length)
            } finally { $transcriptStream.Dispose() }
        } catch {
            Write-Host "[promote-codex-pin] exec-probe:$probeModel $($transcriptPart[0]) transcript not written: $($_.Exception.Message)"
        }
    }
    Test-AuthFailure $er $stepName
    $transcript = $er.err + "`n" + $er.out
    $okCount = [regex]::Matches($transcript, $EXEC_OK_PATTERN).Count
    $rejCount = [regex]::Matches($transcript, $EXEC_REJECTED_PATTERN).Count
    # r4 (r2b pass 3 A9): a transcript line proves a shell exec ran, not that the probe finished. A CLI that
    # printed ' succeeded in 1ms:' and then hung to -ExecTimeoutSec (or failed) was EXEC_OK; the probe must
    # also end on its own with exit 0. The ok/rejected counts are still recorded either way.
    $execClass = if ($er.timedOut) { 'EXEC_TIMED_OUT' } elseif ($er.exit -ne 0) { 'EXEC_EXIT_NONZERO' }
                 elseif ($okCount -gt 0) { 'EXEC_OK' } elseif ($rejCount -gt 0) { 'EXEC_BLIND' } else { 'UNKNOWN' }
    $nonceEchoed = (Test-Path -LiteralPath $lastFile) -and ((Get-Content -LiteralPath $lastFile -Raw) -match [regex]::Escape($nonce))
    $execExtra = @{ model = $probeModel; tiers = @($probeTiersByModel[$probeModel]); execClass = $execClass
                    execOkCount = $okCount; execRejectedCount = $rejCount; nonceEchoed = $nonceEchoed }
    if ($execClass -ne 'EXEC_OK') {
        Add-Step $stepName "FAILED: $execClass" $er $execExtra
        Stop-Promotion 14 "exec probe of model '$probeModel' classified $execClass (exit $($er.exit), timedOut=$($er.timedOut), ok=$okCount, rejected=$rejCount); no pin written"
    }
    Add-Step $stepName "EXEC_OK (ok=$okCount rejected=$rejCount nonceEchoed=$nonceEchoed)" $er $execExtra
    $probeResults.Add([pscustomobject]@{ model = $probeModel; okCount = $okCount; rejCount = $rejCount })
}

# ------------------------------------------------------------------ 6. write the pin
$evidencePath = Join-Path $EvidenceDir 'promotion.json'
$execProbeText = (($probeResults | ForEach-Object { "EXEC_OK ok=$($_.okCount) rejected=$($_.rejCount) model=$($_.model)" }) -join '; ')
$pin = [ordered]@{
    schema            = 'mlv-app/codex-pin/v1'
    version           = $Version
    windowsSandbox    = $chosen
    installPrefix     = "<Invoke-Lane -CodexPinRoot, default $PinRoot>\$Version (exe $CODEX_PIN_EXE_RELATIVE); written by Promote-CodexPin.ps1"
    promotedAt        = [DateTime]::UtcNow.ToString('o')
    promotionEvidence = $evidencePath
    # MODEL-POSTURE-R16-1: the slugs exec-probed EXEC_OK on this version. Invoke-Lane runs a pinned
    # read-only lane on the pin only when its resolved model is listed here; any other model runs on
    # the global CLI (pinState PIN_MODEL_UNPROBED). probedTiers records which lane tier each slug was
    # resolved from, modelsFetchedAt the catalogue the tiers were resolved against.
    probedModels      = @($probeModels)
    probedTiers       = $probeTiersByModel
    modelsFetchedAt   = $modelsFetchedAt
    gate              = [ordered]@{
        sandboxProbe = "codex sandbox -P :read-only -- git --version rc 0 ($chosen)"
        writeProbe   = "DENIED (exit $($wr.exit), stderr '$signature'; unsandboxed control git init exit 0)"
        execProbe    = $execProbeText
    }
}
# r5 pass 2 A8 sibling: the staged pin too is an unpredictable name created with CreateNew, never written through.
$tmp = "$PinFile.tmp-" + [guid]::NewGuid().ToString('N')
try {
    $pinStream = [System.IO.File]::Open($tmp, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
    try {
        $pinBytes = [System.Text.UTF8Encoding]::new($false).GetBytes((($pin | ConvertTo-Json -Depth 4) + "`n"))
        $pinStream.Write($pinBytes, 0, $pinBytes.Length)
    } finally { $pinStream.Dispose() }
} catch {
    Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
    Stop-Promotion 16 "pin write failed: $($_.Exception.Message)"
}
# r4 (r2b pass 3 A8): the evidence the pin names (promotionEvidence) is written BEFORE the pin is published.
# A failed write used to print a line and still exit 0 with a pin pointing at nothing; now it is exit 16
# and no pin is written. A failed move afterwards rewrites the evidence as REFUSED (exit 16).
# r5 (r4 pass A3, :604): that pre-publication write said PROMOTED / exitCode 0 before the move, so a failed move
# whose REFUSED rewrite also failed (a reader held promotion.json) left durable PROMOTED evidence beside exit 16,
# and a reader could see the success before it happened. It now says PUBLISHING with no exit code; only after
# the move is the evidence PROMOTED / 0, and a failed final rewrite is exit 16 naming the published pin.
$promotedText = "PROMOTED codex $Version ($chosen sandbox, models: $(@($probeModels) -join ', ')) -> $PinFile"
$evidence.result = "PUBLISHING codex $Version ($chosen sandbox, models: $(@($probeModels) -join ', ')) -> $PinFile"; $evidence.exitCode = $null
if (-not (Write-Evidence)) {
    Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
    Stop-Promotion 16 "evidence write failed ($evidencePath); no pin written"
}
try {
    Move-Item -LiteralPath $tmp -Destination $PinFile -Force
} catch {
    Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
    Stop-Promotion 16 "pin write failed: $($_.Exception.Message)"
}
$evidence.result = $promotedText; $evidence.exitCode = 0
if (-not (Write-Evidence)) {
    Write-Host "[promote-codex-pin] REFUSED exit 16 -- final evidence write failed ($evidencePath still says PUBLISHING); the pin IS published at $PinFile"
    exit 16
}
Write-Host "[promote-codex-pin] PROMOTED codex $Version ($chosen sandbox); models $(@($probeModels) -join ', '); pin $PinFile; evidence $evidencePath"
exit 0
