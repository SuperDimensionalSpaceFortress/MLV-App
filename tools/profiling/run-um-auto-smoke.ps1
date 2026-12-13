<#
.SYNOPSIS
    Automated Ultra-Magnus Playback Performance & Multi-Flavor Look Assist Smoke Suite.

.DESCRIPTION
    Runs gated playback performance legs (Suite A: GPU Windowed/Fullscreen, Pure CPU AMaZE,
    optional 60p full-res CUDA) and Multi-Flavor Look Assist aesthetic captures (Suite B:
    classic, cinematic, film, vision50d, alexa) against an MLVApp build with isolated
    QSettings per leg, per-leg MLVAPP_RUN_NONCE correlation, display wake + mouse nudge +
    foreground bring-up, live progress logging, 64-bit log seeking, per-suite clip-1
    preflights, and 2-consecutive-failure fail-fast abort.

    Zero hardcoded footage paths or usernames (NA-4 compliant). Pass clips via
    -ManifestJson or CLI parameters (-ClipsDir, -PerfClip, -Perf60pClip, -FlavorClips).
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ExePath,

    [Parameter(Mandatory = $true)]
    [string]$OutDir,

    [string]$ClipsDir = '',
    [string]$ManifestJson = '',
    [string]$PerfClip = '',
    [string]$Perf60pClip = '',
    [string[]]$FlavorClips = @(),
    [string[]]$Flavors = @('classic', 'cinematic', 'film', 'vision50d', 'alexa'),

    [ValidateSet('All', 'Perf', 'Flavors')]
    [string]$Suite = 'All',

    [switch]$Quick,
    [switch]$Full,

    [int]$Seconds = 20,
    [int]$SettleMs = 4000,
    [int]$LegTimeoutMs = 85000,
    [string]$LogFile = '',
    [string]$AnalyzerScript = '',
    [switch]$RequireAmazeSlotRoute,
    [switch]$SkipAnalyze,
    [switch]$SkipDisplayWake
)

# HUB-VM-NO-LOCAL-PLAYBACK-1 guard (tools/profiling/dual-venue/hub-hosts.json; pinned by tools/repo_hygiene/test_hub_vm_no_local_playback.py):
# no MLVApp playback, smoke or profile run starts on the hub VM, a guest on Ultra-Magnus. Run it as a venue job through the tracked venue chain.
$hubHostsNoLocalPlayback = @('VIRTUAL-TEN')
if (($hubHostsNoLocalPlayback -contains ([string]$env:COMPUTERNAME).Trim().ToUpperInvariant()) -and ($env:MLVAPP_HUB_PLAYBACK_CI_FIXTURE -cne 'CI_FIXTURE_ONLY')) {
    [Console]::Error.WriteLine("HUB_VM_LOCAL_PLAYBACK_REFUSED: host $env:COMPUTERNAME is the hub VM (a guest on Ultra-Magnus); run this as a venue job through the tracked venue chain")
    exit 17
}

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# PLAYBACK-CLIP-LENGTH-ENFORCE-1/2/3/4: load the shared clip-length gate and receipt oracle (works in-repo and staged sibling kit).
$gateCandidates = @(
    (Join-Path $PSScriptRoot 'gui-smoke-length-gate.ps1'),
    (Join-Path (Split-Path -Parent $PSScriptRoot) 'profiling\gui-smoke-length-gate.ps1')
)
$gateScript = $gateCandidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
if ([string]::IsNullOrWhiteSpace($gateScript)) {
    throw "PLAYBACK-CLIP-LENGTH-ENFORCE-1: missing gui-smoke-length-gate.ps1 beside $PSScriptRoot"
}
. $gateScript

$parentEnvironmentGate = Test-GuiSmokeParentEnvironment
if ($parentEnvironmentGate.verdict -ne 'OK') {
    [Console]::Error.WriteLine("PLAYBACK-CLIP-LENGTH-ENFORCE-2: $($parentEnvironmentGate.message)")
    exit 44
}

if ($Seconds -lt 20) {
    throw "Refusing -Seconds $Seconds (< 20s playback floor)."
}

$exeAbs = [IO.Path]::GetFullPath($ExePath)
if (-not (Test-Path -LiteralPath $exeAbs -PathType Leaf)) {
    throw "Missing MLVApp executable: $exeAbs"
}
$exeFull = (Resolve-Path -LiteralPath $exeAbs).Path
$pkgDir = Split-Path -Parent $exeFull

$OutDir = [IO.Path]::GetFullPath($OutDir)
if (-not [string]::IsNullOrWhiteSpace($ClipsDir)) {
    $ClipsDir = [IO.Path]::GetFullPath($ClipsDir)
}
if (-not [string]::IsNullOrWhiteSpace($ManifestJson)) {
    $ManifestJson = [IO.Path]::GetFullPath($ManifestJson)
}

[void](New-Item -ItemType Directory -Path $OutDir -Force)
$pngDir = Join-Path $OutDir 'pngs'
[void](New-Item -ItemType Directory -Path $pngDir -Force)
$progressPath = Join-Path $OutDir 'live-progress.log'
$resultsJsonPath = Join-Path $OutDir 'results.json'
$resultsCsvPath = Join-Path $OutDir 'results.csv'

if (-not [string]::IsNullOrWhiteSpace($LogFile)) {
    $LogFile = [IO.Path]::GetFullPath($LogFile)
}
if ([string]::IsNullOrWhiteSpace($AnalyzerScript)) {
    $AnalyzerScript = Join-Path $PSScriptRoot 'analyze-multiflavor-matrix.py'
} else {
    $AnalyzerScript = [IO.Path]::GetFullPath($AnalyzerScript)
}

$script:utf8NoBom = [Text.UTF8Encoding]::new($false)

function Write-ProgressLog([string]$Message) {
    $line = ("[{0}] {1}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $Message)
    [IO.File]::AppendAllText($progressPath, $line + [Environment]::NewLine, $script:utf8NoBom)
    # Write-Host keeps progress logging off the PowerShell success pipeline.
    Write-Host $line
}

function Resolve-ClipPath([string]$Spec) {
    if ([string]::IsNullOrWhiteSpace($Spec)) { return '' }
    if (Test-Path -LiteralPath $Spec) { return (Resolve-Path -LiteralPath $Spec).Path }
    if (-not [string]::IsNullOrWhiteSpace($ClipsDir)) {
        $joined = Join-Path $ClipsDir $Spec
        if (Test-Path -LiteralPath $joined) { return (Resolve-Path -LiteralPath $joined).Path }
    }
    return [IO.Path]::GetFullPath($Spec)
}

function Get-Kv([string]$Text, [string]$Key) {
    if ([string]::IsNullOrEmpty($Text)) { return '' }
    $esc = [regex]::Escape($Key)
    if ($Text -match "(?:^|\s)$esc=`"([^`"]*)`"") { return $Matches[1] }
    if ($Text -match "(?:^|\s)$esc=(\S+)") { return $Matches[1] }
    return ''
}

function To-DoubleOrZero([string]$Val) {
    $d = 0.0
    if ([double]::TryParse($Val, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$d)) {
        return $d
    }
    return 0.0
}

function To-IntOrZero([string]$Val) {
    $i = 0
    if ([int]::TryParse($Val, [ref]$i)) { return $i }
    return 0
}

function Register-MlvAutoSmokeWin32 {
    if ('MlvUmAutoSmokeWin32.NativeMethods' -as [type]) { return $true }
    try {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

namespace MlvUmAutoSmokeWin32
{
    [StructLayout(LayoutKind.Sequential)]
    public struct MOUSEINPUT
    {
        public int dx;
        public int dy;
        public uint mouseData;
        public uint dwFlags;
        public uint time;
        public IntPtr dwExtraInfo;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct KEYBDINPUT
    {
        public ushort wVk;
        public ushort wScan;
        public uint dwFlags;
        public uint time;
        public IntPtr dwExtraInfo;
    }

    [StructLayout(LayoutKind.Explicit)]
    public struct INPUTUNION
    {
        [FieldOffset(0)] public MOUSEINPUT mi;
        [FieldOffset(0)] public KEYBDINPUT ki;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct INPUT
    {
        public int type;
        public INPUTUNION u;
    }

    public static class NativeMethods
    {
        public const uint ES_CONTINUOUS = 0x80000000u;
        public const uint ES_SYSTEM_REQUIRED = 0x00000001u;
        public const uint ES_DISPLAY_REQUIRED = 0x00000002u;
        public const int INPUT_MOUSE = 0;
        public const int INPUT_KEYBOARD = 1;
        public const uint MOUSEEVENTF_MOVE = 0x0001u;
        public const ushort VK_MENU = 0x12;
        public const uint KEYEVENTF_KEYUP = 0x0002u;
        public const uint SPI_GETSCREENSAVERRUNNING = 0x0072u;
        public const uint SPI_GETSCREENSAVESECURE = 0x0076u;
        public const uint DESKTOP_READOBJECTS = 0x0001u;
        public const int UOI_NAME = 2;

        [DllImport("kernel32.dll")]
        public static extern uint SetThreadExecutionState(uint esFlags);

        [DllImport("user32.dll", SetLastError = true)]
        public static extern uint SendInput(uint nInputs, INPUT[] pInputs, int cbSize);

        [DllImport("user32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool SystemParametersInfo(uint uiAction, uint uiParam, ref bool pvParam, uint fWinIni);

        [DllImport("user32.dll", SetLastError = true)]
        public static extern IntPtr OpenInputDesktop(uint dwFlags, [MarshalAs(UnmanagedType.Bool)] bool fInherit, uint dwDesiredAccess);

        [DllImport("user32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool CloseDesktop(IntPtr hDesktop);

        [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool GetUserObjectInformationW(IntPtr hObj, int nIndex, byte[] pvInfo, uint nLength, out uint lpnLengthNeeded);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool IsIconic(IntPtr hWnd);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool SetForegroundWindow(IntPtr hWnd);

        public static bool ProbeInputDesktopSafe(out string reason)
        {
            bool ssRunning = false;
            if (!SystemParametersInfo(SPI_GETSCREENSAVERRUNNING, 0, ref ssRunning, 0))
            {
                reason = "screensaver_running_probe_failed_" + Marshal.GetLastWin32Error();
                return false;
            }
            bool ssSecure = false;
            if (!SystemParametersInfo(SPI_GETSCREENSAVESECURE, 0, ref ssSecure, 0))
            {
                reason = "screensaver_secure_probe_failed_" + Marshal.GetLastWin32Error();
                return false;
            }
            if (ssRunning && ssSecure)
            {
                reason = "screensaver_secure_owner_only";
                return false;
            }
            IntPtr hDesk = OpenInputDesktop(0, false, DESKTOP_READOBJECTS);
            if (hDesk == IntPtr.Zero)
            {
                reason = "input_desktop_locked_or_unavailable_" + Marshal.GetLastWin32Error();
                return false;
            }
            try
            {
                byte[] buf = new byte[512];
                uint needed = 0;
                if (!GetUserObjectInformationW(hDesk, UOI_NAME, buf, (uint)buf.Length, out needed) || needed < 2)
                {
                    reason = "input_desktop_name_unreadable_" + Marshal.GetLastWin32Error();
                    return false;
                }
                int len = (int)Math.Min(needed, (uint)buf.Length);
                string deskName = Encoding.Unicode.GetString(buf, 0, len).TrimEnd('\0');
                if (string.Equals(deskName, "Winlogon", StringComparison.OrdinalIgnoreCase))
                {
                    reason = "session_locked_winlogon_desktop";
                    return false;
                }
                if (!string.Equals(deskName, "Default", StringComparison.OrdinalIgnoreCase))
                {
                    reason = "input_desktop_not_default:" + deskName;
                    return false;
                }
                reason = ssRunning ? "screensaver_running_nonsecure" : "ok";
                return true;
            }
            finally
            {
                CloseDesktop(hDesk);
            }
        }

        public static uint SendRelativeMouseNudge(out int lastError)
        {
            INPUT[] inputs = new INPUT[2];
            inputs[0].type = INPUT_MOUSE;
            inputs[0].u.mi.dx = 1;
            inputs[0].u.mi.dy = 0;
            inputs[0].u.mi.dwFlags = MOUSEEVENTF_MOVE;
            inputs[0].u.mi.dwExtraInfo = IntPtr.Zero;

            inputs[1].type = INPUT_MOUSE;
            inputs[1].u.mi.dx = -1;
            inputs[1].u.mi.dy = 0;
            inputs[1].u.mi.dwFlags = MOUSEEVENTF_MOVE;
            inputs[1].u.mi.dwExtraInfo = IntPtr.Zero;

            uint sent = SendInput((uint)inputs.Length, inputs, Marshal.SizeOf(typeof(INPUT)));
            lastError = (sent == (uint)inputs.Length) ? 0 : Marshal.GetLastWin32Error();
            return sent;
        }

        public static uint SendAltUnlockTap(out int lastError)
        {
            INPUT[] inputs = new INPUT[2];
            inputs[0].type = INPUT_KEYBOARD;
            inputs[0].u.ki.wVk = VK_MENU;
            inputs[0].u.ki.dwFlags = 0;
            inputs[0].u.ki.dwExtraInfo = IntPtr.Zero;

            inputs[1].type = INPUT_KEYBOARD;
            inputs[1].u.ki.wVk = VK_MENU;
            inputs[1].u.ki.dwFlags = KEYEVENTF_KEYUP;
            inputs[1].u.ki.dwExtraInfo = IntPtr.Zero;

            uint sent = SendInput((uint)inputs.Length, inputs, Marshal.SizeOf(typeof(INPUT)));
            lastError = (sent == (uint)inputs.Length) ? 0 : Marshal.GetLastWin32Error();
            return sent;
        }
    }
}
'@ -ErrorAction Stop
        return $true
    } catch {
        return $false
    }
}

function Test-MlvInputDesktopSafe {
    if (-not (Register-MlvAutoSmokeWin32)) {
        return [PSCustomObject]@{ safe = $false; reason = 'win32_native_unavailable' }
    }
    try {
        $reason = ''
        $safe = [MlvUmAutoSmokeWin32.NativeMethods]::ProbeInputDesktopSafe([ref]$reason)
        return [PSCustomObject]@{ safe = [bool]$safe; reason = [string]$reason }
    } catch {
        return [PSCustomObject]@{ safe = $false; reason = $_.Exception.Message }
    }
}

function Invoke-MlvMouseNudge {
    $probe = Test-MlvInputDesktopSafe
    if (-not $probe.safe) {
        return [PSCustomObject]@{ ok = $false; sent = 0; refused = $true; error = "refused_unsafe_desktop:$($probe.reason)" }
    }
    try {
        $lastErr = 0
        $sent = [MlvUmAutoSmokeWin32.NativeMethods]::SendRelativeMouseNudge([ref]$lastErr)
        $err = if ($sent -eq 2) { '' } else { "SendInput sent $sent/2 lastError=$lastErr" }
        return [PSCustomObject]@{ ok = ($sent -eq 2); sent = [int]$sent; refused = $false; error = $err }
    } catch {
        return [PSCustomObject]@{ ok = $false; sent = 0; refused = $false; error = $_.Exception.Message }
    }
}

function Set-MlvWindowForeground {
    param(
        [Parameter(Mandatory = $true)]
        [Diagnostics.Process]$Process,
        [Parameter(Mandatory = $true)]
        [Diagnostics.Stopwatch]$LegStopwatch,
        [Parameter(Mandatory = $true)]
        [int]$LegDeadlineMs,
        [int]$MaxWaitMs = 4000
    )

    if (-not (Register-MlvAutoSmokeWin32)) {
        return [PSCustomObject]@{ ok = $false; hwnd = 0; waited_ms = 0; used_alt_unlock = $false; alt_sent = 0; reason = 'win32_native_unavailable' }
    }

    $pollSw = [Diagnostics.Stopwatch]::StartNew()
    $hwnd = [IntPtr]::Zero
    while ($true) {
        $legRem = $LegDeadlineMs - [int]$LegStopwatch.ElapsedMilliseconds
        $pollRem = $MaxWaitMs - [int]$pollSw.ElapsedMilliseconds
        if ($legRem -le 0 -or $pollRem -le 0) { break }
        if ($Process.HasExited) {
            return [PSCustomObject]@{ ok = $false; hwnd = 0; waited_ms = [int]$pollSw.ElapsedMilliseconds; used_alt_unlock = $false; alt_sent = 0; reason = 'process_exited' }
        }
        try {
            $Process.Refresh()
            $hwnd = $Process.MainWindowHandle
        } catch {
            $hwnd = [IntPtr]::Zero
        }
        if ($hwnd -ne [IntPtr]::Zero) { break }
        $sleepMs = [Math]::Min(150, [Math]::Min($LegDeadlineMs - [int]$LegStopwatch.ElapsedMilliseconds, $MaxWaitMs - [int]$pollSw.ElapsedMilliseconds))
        if ($sleepMs -le 0) { break }
        Start-Sleep -Milliseconds $sleepMs
    }

    if ($hwnd -eq [IntPtr]::Zero) {
        return [PSCustomObject]@{ ok = $false; hwnd = 0; waited_ms = [int]$pollSw.ElapsedMilliseconds; used_alt_unlock = $false; alt_sent = 0; reason = 'no_main_window_handle' }
    }

    $isPastDeadline = { $LegStopwatch -and $LegDeadlineMs -gt 0 -and $LegStopwatch.ElapsedMilliseconds -ge $LegDeadlineMs }
    if (& $isPastDeadline) {
        return [PSCustomObject]@{ ok = $false; hwnd = $hwnd.ToInt64(); waited_ms = [int]$pollSw.ElapsedMilliseconds; used_alt_unlock = $false; alt_sent = 0; reason = 'deadline_exceeded_before_foreground' }
    }

    $SW_RESTORE = 9
    $usedAltUnlock = $false
    $altSent = 0
    try {
        if ([MlvUmAutoSmokeWin32.NativeMethods]::IsIconic($hwnd)) {
            if (& $isPastDeadline) {
                return [PSCustomObject]@{ ok = $false; hwnd = $hwnd.ToInt64(); waited_ms = [int]$pollSw.ElapsedMilliseconds; used_alt_unlock = $false; alt_sent = 0; reason = 'deadline_exceeded_before_restore' }
            }
            [void][MlvUmAutoSmokeWin32.NativeMethods]::ShowWindow($hwnd, $SW_RESTORE)
        }
        if (& $isPastDeadline) {
            return [PSCustomObject]@{ ok = $false; hwnd = $hwnd.ToInt64(); waited_ms = [int]$pollSw.ElapsedMilliseconds; used_alt_unlock = $false; alt_sent = 0; reason = 'deadline_exceeded_before_set_foreground' }
        }
        $fgOk = [MlvUmAutoSmokeWin32.NativeMethods]::SetForegroundWindow($hwnd)
        $failReason = ''
        if (-not $fgOk) {
            if (& $isPastDeadline) {
                return [PSCustomObject]@{ ok = $false; hwnd = $hwnd.ToInt64(); waited_ms = [int]$pollSw.ElapsedMilliseconds; used_alt_unlock = $false; alt_sent = 0; reason = 'deadline_exceeded_before_alt_unlock' }
            }
            # Verify input desktop is unlocked/non-secure before sending ALT unlock tap
            $probe = Test-MlvInputDesktopSafe
            if (-not $probe.safe) {
                $failReason = "alt_unlock_refused:$($probe.reason)"
            } elseif (& $isPastDeadline) {
                return [PSCustomObject]@{ ok = $false; hwnd = $hwnd.ToInt64(); waited_ms = [int]$pollSw.ElapsedMilliseconds; used_alt_unlock = $false; alt_sent = 0; reason = 'deadline_exceeded_before_alt_send' }
            } else {
                $usedAltUnlock = $true
                $altErr = 0
                $altSent = [int][MlvUmAutoSmokeWin32.NativeMethods]::SendAltUnlockTap([ref]$altErr)
                if ($altSent -ne 2) {
                    $failReason = "alt_unlock_sendinput_failed_sent=${altSent}_err=${altErr}"
                } elseif (& $isPastDeadline) {
                    return [PSCustomObject]@{ ok = $false; hwnd = $hwnd.ToInt64(); waited_ms = [int]$pollSw.ElapsedMilliseconds; used_alt_unlock = $usedAltUnlock; alt_sent = $altSent; reason = 'deadline_exceeded_before_retry_foreground' }
                } else {
                    $fgOk = [MlvUmAutoSmokeWin32.NativeMethods]::SetForegroundWindow($hwnd)
                    if (-not $fgOk) { $failReason = 'set_foreground_returned_false_after_alt' }
                }
            }
        }
        return [PSCustomObject]@{
            ok = [bool]$fgOk
            hwnd = $hwnd.ToInt64()
            waited_ms = [int]$pollSw.ElapsedMilliseconds
            used_alt_unlock = $usedAltUnlock
            alt_sent = $altSent
            reason = $(if ($fgOk) { '' } else { $failReason })
        }
    } catch {
        return [PSCustomObject]@{
            ok = $false
            hwnd = $hwnd.ToInt64()
            waited_ms = [int]$pollSw.ElapsedMilliseconds
            used_alt_unlock = $usedAltUnlock
            alt_sent = $altSent
            reason = $_.Exception.Message
        }
    }
}

# Load optional manifest JSON
$flavorEntries = @()
if (-not [string]::IsNullOrWhiteSpace($ManifestJson)) {
    if (-not (Test-Path -LiteralPath $ManifestJson -PathType Leaf)) {
        throw "Missing manifest JSON: $ManifestJson"
    }
    $m = Get-Content -LiteralPath $ManifestJson -Raw -Encoding UTF8 | ConvertFrom-Json
    if ([string]::IsNullOrWhiteSpace($ClipsDir) -and $m.PSObject.Properties['clips_dir'] -and $m.clips_dir) {
        $ClipsDir = [IO.Path]::GetFullPath([string]$m.clips_dir)
    }
    if ([string]::IsNullOrWhiteSpace($PerfClip) -and $m.PSObject.Properties['perf_clip'] -and $m.perf_clip) {
        $PerfClip = [string]$m.perf_clip
    }
    if ([string]::IsNullOrWhiteSpace($Perf60pClip) -and $m.PSObject.Properties['perf_60p_clip'] -and $m.perf_60p_clip) {
        $Perf60pClip = [string]$m.perf_60p_clip
    }
    if (-not $RequireAmazeSlotRoute -and $m.PSObject.Properties['require_amaze_route'] -and [string]::Equals([string]$m.require_amaze_route, 'slot', [StringComparison]::OrdinalIgnoreCase)) {
        $RequireAmazeSlotRoute = $true
    }
    if ($FlavorClips.Count -eq 0 -and $m.PSObject.Properties['flavor_clips'] -and $m.flavor_clips) {
        foreach ($fc in $m.flavor_clips) {
            if ($fc -is [string]) {
                $flavorEntries += [PSCustomObject]@{ file = $fc; scene_type = 'daytime' }
            } else {
                $st = if ($fc.PSObject.Properties['scene_type'] -and $fc.scene_type) { [string]$fc.scene_type } else { 'daytime' }
                $flavorEntries += [PSCustomObject]@{ file = [string]$fc.file; scene_type = $st }
            }
        }
    }
}

if ($FlavorClips.Count -gt 0) {
    foreach ($fcRaw in $FlavorClips) {
        foreach ($fcPart in ([string]$fcRaw).Split(',')) {
            $fcTrim = $fcPart.Trim()
            if (-not [string]::IsNullOrWhiteSpace($fcTrim)) {
                $flavorEntries += [PSCustomObject]@{ file = $fcTrim; scene_type = 'daytime' }
            }
        }
    }
}

$resolvedPerfClip = Resolve-ClipPath $PerfClip
$resolvedPerf60pClip = Resolve-ClipPath $Perf60pClip

if ($Quick -and $flavorEntries.Count -gt 2) {
    $flavorEntries = @($flavorEntries | Select-Object -First 2)
}

# Validate explicit 60p clip path up front (never silently omit an explicit 60p clip)
if ($Suite -in @('All', 'Perf') -and -not [string]::IsNullOrWhiteSpace($Perf60pClip)) {
    if (-not (Test-Path -LiteralPath $resolvedPerf60pClip -PathType Leaf)) {
        throw "MISSING_PERF_60P_CLIP: Explicit -Perf60pClip not found: $resolvedPerf60pClip"
    }
}

# Reject duplicate clip basenames and duplicate flavors up front so PNGs never overwrite each other
$seenFlavorNames = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$normalizedFlavors = New-Object Collections.Generic.List[string]
foreach ($flRaw in $Flavors) {
    foreach ($flPart in ([string]$flRaw).Split(',')) {
        $flTrim = $flPart.Trim().ToLowerInvariant()
        if ([string]::IsNullOrWhiteSpace($flTrim)) { continue }
        if (-not $seenFlavorNames.Add($flTrim)) {
            throw "DUPLICATE_FLAVOR: Flavor '$flTrim' listed more than once."
        }
        $normalizedFlavors.Add($flTrim)
    }
}
$Flavors = @($normalizedFlavors.ToArray())

$seenClipBases = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$resolvedFlavorEntries = @()
if ($Suite -in @('All', 'Flavors')) {
    foreach ($entry in $flavorEntries) {
        $cp = Resolve-ClipPath $entry.file
        $cb = [IO.Path]::GetFileNameWithoutExtension($cp)
        if ([string]::IsNullOrWhiteSpace($cb)) {
            throw "INVALID_FLAVOR_CLIP: Empty clip basename for '$($entry.file)'"
        }
        if (-not $seenClipBases.Add($cb)) {
            throw "DUPLICATE_CLIP_BASENAME: Multiple flavor clips share basename '$cb' (would overwrite PNGs)."
        }
        $resolvedFlavorEntries += [PSCustomObject]@{
            file = $cp
            clip_base = $cb
            scene_type = $entry.scene_type
        }
    }
}

# Pre-build planned leg manifests so results.json always declares exact expected legs
$perfPlan = @()
$plannedPerfLegs = @()
if ($Suite -in @('All', 'Perf')) {
    if ([string]::IsNullOrWhiteSpace($resolvedPerfClip)) {
        throw "Suite '$Suite' requires -PerfClip (or perf_clip in -ManifestJson)."
    }
    $perfPlan = @(
        @{ Id = 'GPU_WIN_S1';   Clip = $resolvedPerfClip; Mode = 'GPU_WIN'; Scale = 1; Debayer = 'amaze'; Gate = @{ min_fps = 22.5; max_work_ms = 5.0; require_gpu_nr = $true } },
        @{ Id = 'GPU_WIN_S4';   Clip = $resolvedPerfClip; Mode = 'GPU_WIN'; Scale = 4; Debayer = 'amaze'; Gate = @{ min_fps = 22.5; max_work_ms = 5.0; require_gpu_nr = $true } },
        @{ Id = 'GPU_FS_S1';    Clip = $resolvedPerfClip; Mode = 'GPU_FS';  Scale = 1; Debayer = 'amaze'; Gate = @{ min_fps = 22.5; max_work_ms = 5.0; require_gpu_nr = $true; require_fs_ok = $true } },
        @{ Id = 'CPU_S4_AMAZE'; Clip = $resolvedPerfClip; Mode = 'CPU_WIN'; Scale = 4; Debayer = 'amaze'; Gate = @{ min_fps = 20.0; require_cpu_recon = $true } }
    )
    if (-not $Quick) {
        $perfPlan += @(
            @{ Id = 'GPU_WIN_S2';   Clip = $resolvedPerfClip; Mode = 'GPU_WIN'; Scale = 2; Debayer = 'amaze'; Gate = @{ min_fps = 22.5; max_work_ms = 5.0; require_gpu_nr = $true } },
            @{ Id = 'CPU_S2_AMAZE'; Clip = $resolvedPerfClip; Mode = 'CPU_WIN'; Scale = 2; Debayer = 'amaze'; Gate = @{ require_cpu_recon = $true } }
        )
    }
    if (-not [string]::IsNullOrWhiteSpace($Perf60pClip)) {
        $gate60p = @{ min_fps = 55.0; max_work_ms = 6.0; require_gpu_nr = $true; require_fs_ok = $true }
        if ($RequireAmazeSlotRoute) {
            $gate60p['min_fps'] = 58.0
            $gate60p['require_amaze_route'] = 'slot'
        }
        $perfPlan += @{ Id = 'GPU_60P_S1'; Clip = $resolvedPerf60pClip; Mode = 'GPU_WIN'; Scale = 1; Debayer = 'amaze'; Gate = $gate60p }
    }
    foreach ($leg in $perfPlan) {
        $plannedPerfLegs += [PSCustomObject]@{
            name = $leg.Id
            clip_base = [IO.Path]::GetFileNameWithoutExtension($leg.Clip)
            mode = $leg.Mode
            scale = $leg.Scale
            debayer = $leg.Debayer
            png_name = ("perf-{0}.png" -f $leg.Id)
        }
    }
}

$plannedFlavorLegs = @()
if ($Suite -in @('All', 'Flavors')) {
    if ($Flavors.Count -lt 2) {
        throw "INSUFFICIENT_FLAVORS: Suite '$Suite' requires at least 2 distinct flavors for pairwise comparison (got $($Flavors.Count))."
    }
    if ($resolvedFlavorEntries.Count -eq 0) {
        throw "Suite '$Suite' requires -FlavorClips (or flavor_clips in -ManifestJson)."
    }
    foreach ($entry in $resolvedFlavorEntries) {
        foreach ($flav in $Flavors) {
            $plannedFlavorLegs += [PSCustomObject]@{
                name = ("{0}-{1}" -f $entry.clip_base, $flav)
                clip_base = $entry.clip_base
                flavor = $flav
                scene_type = $entry.scene_type
                png_name = ("{0}-{1}.png" -f $entry.clip_base, $flav)
            }
        }
    }
}

$script:consecFail = 0
$script:wakeUsingBachelor = $false
$script:wakeKeepAliveHandle = $null
$script:wakeFallbackActive = $false
$script:typedExitCode = $null
$script:abortReason = ''
$perfResults = @()
$flavorResults = @()

$legScopedEnvVars = @(
    'MLVAPP_AUTOMATION_SETTINGS_DIR',
    'MLVAPP_CRASH_FORENSICS_LOG_DIR',
    'MLVAPP_RUN_NONCE',
    'MLVAPP_LOOK_ASSIST_FLAVOR',
    'MLVAPP_NO_LOOK_ASSIST',
    'MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT',
    'MLVAPP_EXPERIMENTAL_GL_VIEWPORT',
    'MLVAPP_GPU_PLAYBACK_RECON',
    'MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT',
    'MLVAPP_PLAYBACK_QUALITY_MODE',
    'MLVAPP_PLAYBACK_PHASE3_UNATTENDED',
    'MLVAPP_PLAYBACK_SCALE_FACTOR',
    'MLVAPP_PLAYBACK_SMOKE_TELEMETRY',
    'MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG',
    'MLVAPP_PLAY_PACE_MODE',
    'MLVAPP_CPU_DEBAYERED16_HONOUR_SCALE',
    'MLVAPP_DISABLE_GPU'
)

function Invoke-MlvSmokeLeg {
    param(
        [string]$LegId,
        [string]$ClipPath,
        [string]$PngPath,
        [string]$Mode,          # GPU_WIN | GPU_FS | CPU_WIN
        [int]$Scale,
        [string]$Debayer,
        [bool]$UseLookAssist,
        [string]$Flavor,
        [int]$LegSeconds,
        [int]$LegSettleMs
    )

    if (-not (Test-Path -LiteralPath $ClipPath -PathType Leaf)) {
        throw "Clip not found for leg ${LegId}: $ClipPath"
    }

    # PLAYBACK-CLIP-LENGTH-ENFORCE-1: refuse short, unreadable, or truncated clips before launching the app.
    $clipLengthGate = Test-GuiSmokeClipLength -Path $ClipPath -WindowSeconds $LegSeconds
    if ($clipLengthGate.verdict -ne 'OK') {
        $script:typedExitCode = Get-GuiSmokeGateExitCode -Verdict $clipLengthGate.verdict
        $script:abortReason = "PLAYBACK-CLIP-LENGTH-ENFORCE-1 ($LegId): $($clipLengthGate.message)"
        [Console]::Error.WriteLine($script:abortReason)
        throw $script:abortReason
    }

    $settingsDir = Join-Path $OutDir ("settings-" + ($LegId -replace '[^A-Za-z0-9_-]', '_'))
    [void](New-Item -ItemType Directory -Path $settingsDir -Force)
    $iniPath = Join-Path $settingsDir 'MLVApp.ini'
    $iniBody = if ($UseLookAssist -and -not [string]::IsNullOrWhiteSpace($Flavor)) {
        "[General]`r`nlookAssistFlavor=$Flavor`r`n`r`n[LookAssist]`r`nDefaultFlavor=$Flavor`r`n"
    } else {
        "[General]`r`n"
    }
    [IO.File]::WriteAllText($iniPath, $iniBody, [Text.Encoding]::ASCII)

    # PLAYBACK-CLIP-LENGTH-ENFORCE-4: move any pre-existing receipt/PNG aside before launch and bind a fresh nonce.
    $asideResult = Move-GuiSmokeStaleReceiptAside -Path $PngPath
    if (-not $asideResult.ok) {
        throw "PLAYBACK-CLIP-LENGTH-ENFORCE-4 ($LegId): $($asideResult.message)"
    }
    $runNonce = New-GuiSmokeRunNonce
    $useIsolatedLogDir = [string]::IsNullOrWhiteSpace($LogFile)
    $legLogDir = ''
    $logBefore = [int64]0
    if ($useIsolatedLogDir) {
        $legLogDir = Join-Path $OutDir ("logs-" + ($LegId -replace '[^A-Za-z0-9_-]', '_') + "-" + $runNonce.Substring(0, 8))
        [void](New-Item -ItemType Directory -Path $legLogDir -Force)
    } else {
        $logBefore = if (Test-Path -LiteralPath $LogFile) { [int64](Get-Item -LiteralPath $LogFile).Length } else { [int64]0 }
    }

    $argParts = New-Object Collections.Generic.List[string]
    $argParts.Add('--gui-smoke-playback')
    if ($Mode -ne 'GPU_FS') {
        $argParts.Add('--windowed')
    }
    $argParts.Add('--scope')
    $argParts.Add('none')
    $argParts.Add('--input')
    $argParts.Add("`"$ClipPath`"")
    $argParts.Add('--seconds')
    $argParts.Add([string]$LegSeconds)
    $argParts.Add('--settle-ms')
    $argParts.Add([string]$LegSettleMs)
    $argParts.Add('--settle-cpu-percent')
    $argParts.Add('-1')
    $argParts.Add('--enable-phase3-quality-modes')
    $argParts.Add('--playback-debayer')
    $argParts.Add($Debayer)
    if (-not $UseLookAssist) {
        $argParts.Add('--no-look-assist')
    }
    $argParts.Add('--window-screenshot-output')
    $argParts.Add("`"$PngPath`"")

    $psi = New-Object Diagnostics.ProcessStartInfo($exeFull)
    $psi.Arguments = ($argParts -join ' ')
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $pkgDir

    # Clear inherited leg-scoped env vars so parent state never leaks across legs
    foreach ($envKey in $legScopedEnvVars) {
        if ($psi.EnvironmentVariables.ContainsKey($envKey)) {
            $psi.EnvironmentVariables.Remove($envKey)
        }
    }

    $psi.EnvironmentVariables['MLVAPP_AUTOMATION_SETTINGS_DIR'] = $settingsDir
    if ($useIsolatedLogDir) {
        $psi.EnvironmentVariables['MLVAPP_CRASH_FORENSICS_LOG_DIR'] = $legLogDir
    }
    $psi.EnvironmentVariables['MLVAPP_RUN_NONCE'] = $runNonce
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_QUALITY_MODE'] = 'phase3_hq'
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_PHASE3_UNATTENDED'] = '1'
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_SCALE_FACTOR'] = [string]$Scale
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_SMOKE_TELEMETRY'] = '1'
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG'] = '1'
    $psi.EnvironmentVariables['MLVAPP_PLAY_PACE_MODE'] = 'informational'

    if ($Mode -eq 'CPU_WIN') {
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT'] = '0'
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GL_VIEWPORT'] = '0'
        $psi.EnvironmentVariables['MLVAPP_GPU_PLAYBACK_RECON'] = '0'
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT'] = '0'
    } else {
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT'] = '1'
        $psi.EnvironmentVariables['MLVAPP_GPU_PLAYBACK_RECON'] = '1'
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT'] = '1'
    }

    if (-not $SkipDisplayWake) {
        if ($script:wakeUsingBachelor) {
            $kaHealth = Get-AttrCudaDisplayWakeKeepAliveHealth -Handle $script:wakeKeepAliveHandle
            if (-not $kaHealth.healthy) {
                Write-ProgressLog ("DISPLAY_WAKE_KEEPALIVE_UNHEALTHY {0} reason={1} failures={2} last_err={3}" -f `
                    $LegId, $kaHealth.reason, $kaHealth.failureCount, $kaHealth.lastError)
                throw "DISPLAY_WAKE_KEEPALIVE_UNHEALTHY: Keep-alive unhealthy before leg $LegId ($($kaHealth.reason))"
            }
        }
        $legNudge = Invoke-MlvMouseNudge
        if (-not $legNudge.ok) {
            Write-ProgressLog ("DISPLAY_WAKE_NUDGE_WARN {0} sent={1} refused={2} err={3}" -f $LegId, $legNudge.sent, $legNudge.refused, $legNudge.error)
            if ($legNudge.refused) {
                throw "DISPLAY_WAKE_UNSAFE_DESKTOP: Refused pre-leg nudge for $LegId ($($legNudge.error))"
            }
        }
    }

    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = $null
    $exitCode = -1
    $timedOut = $false
    $killedByLauncher = $false
    $appStderr = ''
    $childTerminateFailed = $false
    try {
        $p = [Diagnostics.Process]::Start($psi)
        $oTask = $p.StandardOutput.ReadToEndAsync()
        $eTask = $p.StandardError.ReadToEndAsync()
        if (-not $SkipDisplayWake) {
            $fgWaitBudget = [Math]::Min(4000, [Math]::Max(0, $LegTimeoutMs - [int]$sw.ElapsedMilliseconds))
            if ($fgWaitBudget -gt 0) {
                $fgRes = Set-MlvWindowForeground -Process $p -LegStopwatch $sw -LegDeadlineMs $LegTimeoutMs -MaxWaitMs $fgWaitBudget
                Write-ProgressLog ("FOREGROUND {0} ok={1} hwnd={2} waited_ms={3} alt_unlock={4} alt_sent={5} {6}" -f `
                    $LegId, $fgRes.ok, $fgRes.hwnd, $fgRes.waited_ms, $fgRes.used_alt_unlock, $fgRes.alt_sent, $fgRes.reason)
            }
        }
        $remainingMs = [int]($LegTimeoutMs - $sw.ElapsedMilliseconds)
        if ($remainingMs -le 0) {
            $timedOut = $true
        } else {
            $exitedInTime = $p.WaitForExit($remainingMs)
            $timedOut = (-not $exitedInTime) -or ($sw.ElapsedMilliseconds -ge $LegTimeoutMs)
        }
        if ($timedOut) {
            if (-not $p.HasExited) {
                $killedByLauncher = $true
                try { [void]$p.Kill($true) } catch { try { [void]$p.Kill() } catch {} }
                [void]$p.WaitForExit(5000)
            }
        } else {
            [void]$p.WaitForExit(5000)
        }
        $sw.Stop()
        if ($p.HasExited) { $exitCode = $p.ExitCode }
        try { [void]$oTask.Wait(2000) } catch {}
        try {
            if ($eTask.Wait(2000)) { $appStderr = [string]$eTask.Result }
        } catch {}
    } finally {
        if ($null -ne $p) {
            try {
                if (-not $p.HasExited) {
                    $killedByLauncher = $true
                    try { [void]$p.Kill($true) } catch { try { [void]$p.Kill() } catch {} }
                    [void]$p.WaitForExit(5000)
                    if (-not $p.HasExited) {
                        $childTerminateFailed = $true
                        Write-ProgressLog ("CHILD_TERMINATE_FAILED {0} pid={1} still running after Kill+5000ms" -f $LegId, $p.Id)
                    }
                }
            } catch {
                $childTerminateFailed = $true
                Write-ProgressLog ("CHILD_TERMINATE_FAILED {0} exception={1}" -f $LegId, $_.Exception.Message)
            }
            try { $p.Dispose() } catch {}
        }
    }
    if ($childTerminateFailed) {
        throw "CHILD_TERMINATE_FAILED: Child process for leg $LegId could not be terminated cleanly."
    }

    $summaryLine = ''
    $gpuSumLine = ''
    $reconSumLine = ''
    $texSplitLine = ''
    $laResultLine = ''
    $laLastLine = ''
    $laSafetyFallback = $false
    $laSafetyRetreat = $false
    $fsLostCount = 0
    $fsLostMidSession = $false

    $deltaLines = New-Object Collections.Generic.List[string]
    if ($useIsolatedLogDir) {
        if (Test-Path -LiteralPath $legLogDir -PathType Container) {
            $legLogFiles = @(Get-ChildItem -LiteralPath $legLogDir -Filter 'mlvapp-*.log' -File | Sort-Object Name)
            foreach ($lf in $legLogFiles) {
                $fs = [IO.File]::Open($lf.FullName, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
                try {
                    $sr = New-Object IO.StreamReader($fs)
                    while (-not $sr.EndOfStream) {
                        $deltaLines.Add($sr.ReadLine())
                    }
                } finally {
                    $fs.Close()
                }
            }
        }
    } elseif (Test-Path -LiteralPath $LogFile) {
        $fs = [IO.File]::Open($LogFile, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
        try {
            # Guard against stale log reads: when file did not grow past $logBefore, skip completely.
            if ($fs.Length -gt $logBefore) {
                if ($logBefore -gt 0) {
                    [void]$fs.Seek([int64]$logBefore, [IO.SeekOrigin]::Begin)
                }
                $sr = New-Object IO.StreamReader($fs)
                while (-not $sr.EndOfStream) {
                    $deltaLines.Add($sr.ReadLine())
                }
            }
        } finally {
            $fs.Close()
        }
    }

    # First pass: locate the playback_smoke.summary line bound to THIS leg's MLVAPP_RUN_NONCE
    foreach ($ln in $deltaLines) {
        if ($ln -match 'playback_smoke\.summary ') {
            $lineNonce = Get-Kv $ln 'run_nonce'
            if ([string]::Equals($lineNonce, $runNonce, [StringComparison]::Ordinal)) {
                $summaryLine = $ln
            }
        }
    }

    $runNonceMatched = -not [string]::IsNullOrEmpty($summaryLine)
    $matchedSession = if ($runNonceMatched) { Get-Kv $summaryLine 'session' } else { '' }
    $bestTexSplitFrames = -1

    # Second pass: correlate sibling summary lines by session= (when matched) and collect Look Assist / fullscreen markers
    foreach ($ln in $deltaLines) {
        if ($runNonceMatched -and -not [string]::IsNullOrEmpty($matchedSession)) {
            $lnSession = Get-Kv $ln 'session'
            if ($ln -match 'playback_smoke\.gpu_summary ' -and $lnSession -eq $matchedSession) {
                $gpuSumLine = $ln
            } elseif ($ln -match 'playback_smoke\.debayered16_recon_reuse_summary ' -and $lnSession -eq $matchedSession) {
                $reconSumLine = $ln
            } elseif ($ln -match 'playback_smoke\.texture_present_split\b' -and $lnSession -eq $matchedSession) {
                $splitFrames = To-IntOrZero (Get-Kv $ln 'frames')
                if ($splitFrames -gt $bestTexSplitFrames -or ($splitFrames -eq $bestTexSplitFrames -and -not [string]::IsNullOrEmpty((Get-Kv $ln 'amaze_route')))) {
                    $bestTexSplitFrames = $splitFrames
                    $texSplitLine = $ln
                }
            }
        }
        if ($ln -match 'look_assist\.apply\.result\b') {
            $laResultLine = $ln
            $laLastLine = $ln
        } elseif ($ln -match 'look_assist\.apply\.safety_fallback\b') {
            $laSafetyFallback = $true
            $laLastLine = $ln
        } elseif ($ln -match 'look_assist\.apply\.safety_retreat\b') {
            $laSafetyRetreat = $true
            $laLastLine = $ln
        } elseif ($ln -match 'look_assist\.apply\.auto_wb_async_applied\b') {
            $laLastLine = $ln
        }
        if ($ln -match 'fullscreen_lost_count=([1-9]\d*)') { $fsLostCount = [Math]::Max($fsLostCount, [int]$Matches[1]) }
        if ($ln -match 'fullscreen_lost_mid_session') { $fsLostMidSession = $true }
    }

    $pngBytes = if (Test-Path -LiteralPath $PngPath) { [int64](Get-Item -LiteralPath $PngPath).Length } else { [int64]0 }
    $fps = To-DoubleOrZero (Get-Kv $summaryLine 'presented_fps')
    $pf = To-IntOrZero (Get-Kv $summaryLine 'presented_frames')
    $avgWorkMs = To-DoubleOrZero (Get-Kv $summaryLine 'avg_render_work_ms')
    $gpuNr = To-IntOrZero (Get-Kv $gpuSumLine 'gpu_texture_no_readback_frames')
    $gpuRb = To-IntOrZero (Get-Kv $gpuSumLine 'gpu_texture_readback_frames')

    $texSplitSeen = -not [string]::IsNullOrEmpty($texSplitLine)
    $amazeRoute = Get-Kv $texSplitLine 'amaze_route'
    $amazeSlot = To-IntOrZero (Get-Kv $texSplitLine 'amaze_route_slot')
    $amazeInline = To-IntOrZero (Get-Kv $texSplitLine 'amaze_route_inline')
    $amazeSlotFallback = To-IntOrZero (Get-Kv $texSplitLine 'amaze_route_slot_fallback')
    $amazeWarmReuse = To-IntOrZero (Get-Kv $texSplitLine 'amaze_route_warm_reuse')
    $amazeBridge = To-IntOrZero (Get-Kv $texSplitLine 'amaze_route_bridge')

    $reconConsumed = To-IntOrZero (Get-Kv $reconSumLine 'debayered16_recon_consumed_frames')
    $reconOwn = To-IntOrZero (Get-Kv $reconSumLine 'debayered16_own_recon_frames')
    $honourRefusal = Get-Kv $reconSumLine 'honour_scale_refusal_last'

    $laAppliedFlavor = Get-Kv $laResultLine 'flavor'
    $fsLostTotal = if ($fsLostMidSession -and $fsLostCount -eq 0) { 1 } else { $fsLostCount }

    # PLAYBACK-CLIP-LENGTH-ENFORCE-3/4: evaluate the shared receipt oracle bound to this run's nonce.
    $parsedSummary = if (-not [string]::IsNullOrEmpty($summaryLine)) { Convert-PlaybackLogLineToObject $summaryLine } else { $null }
    $clipFrames = if ($null -ne $clipLengthGate.frames) { [int64]$clipLengthGate.frames } else { [int64]0 }
    $appExitForVerdict = if ($killedByLauncher) { $null } else { $exitCode }
    $playbackVerdict = Get-GuiSmokeEvidencePlayVerdict `
        -Summary $parsedSummary `
        -ExitCode $appExitForVerdict `
        -ExpectedRunNonce $runNonce `
        -KilledByLauncher $killedByLauncher `
        -WindowSeconds $LegSeconds `
        -ClipFrames $clipFrames `
        -AppMessage $appStderr
    $validationFailures = New-Object Collections.Generic.List[string]
    if ($playbackVerdict.invalid) {
        foreach ($vf in @($playbackVerdict.failures)) {
            $validationFailures.Add([string]$vf)
        }
        if (Test-Path -LiteralPath $PngPath -PathType Leaf) {
            [void](Set-GuiSmokeReceiptInvalid -Path $PngPath -Failures @($playbackVerdict.failures))
        }
    }
    $receiptOracleValid = (-not $playbackVerdict.invalid)
    $launchOk = (-not $timedOut) -and ($exitCode -eq 0) -and ($pngBytes -ge 20000) -and $runNonceMatched -and ($pf -gt 0) -and $receiptOracleValid
    $launchFailReason = if ($launchOk) {
        ''
    } else {
        $baseReason = "exit=$exitCode timed_out=$timedOut nonce_ok=$runNonceMatched png=${pngBytes}B pf=$pf"
        if ($validationFailures.Count -gt 0) {
            "$baseReason; " + ($validationFailures -join '; ')
        } else {
            $baseReason
        }
    }

    return [PSCustomObject]@{
        name = $LegId
        clip = $ClipPath
        clip_base = [IO.Path]::GetFileNameWithoutExtension($ClipPath)
        mode = $Mode
        scale = $Scale
        debayer = $Debayer
        flavor = $Flavor
        run_nonce = $runNonce
        run_nonce_matched = $runNonceMatched
        session_id = $matchedSession
        log_dir = $legLogDir
        exit_code = $exitCode
        timed_out = $timedOut
        killed_by_launcher = $killedByLauncher
        wall_ms = [Math]::Round($sw.Elapsed.TotalMilliseconds, 0)
        png_path = $PngPath
        png_bytes = $pngBytes
        presented_fps = [Math]::Round($fps, 3)
        presented_frames = $pf
        avg_render_work_ms = [Math]::Round($avgWorkMs, 3)
        gpu_nr = $gpuNr
        gpu_rb = $gpuRb
        texture_split_seen = $texSplitSeen
        amaze_route = $amazeRoute
        amaze_route_slot = $amazeSlot
        amaze_route_inline = $amazeInline
        amaze_route_slot_fallback = $amazeSlotFallback
        amaze_route_warm_reuse = $amazeWarmReuse
        amaze_route_bridge = $amazeBridge
        fullscreen_lost = $fsLostTotal
        fullscreen_lost_mid_session = $fsLostMidSession
        recon_consumed = $reconConsumed
        recon_own = $reconOwn
        honour_scale_refusal_last = $honourRefusal
        look_assist_applied_flavor = $laAppliedFlavor
        look_assist_safety_fallback = $laSafetyFallback
        look_assist_safety_retreat = $laSafetyRetreat
        look_assist_line = $laLastLine
        receipt_oracle_valid = $receiptOracleValid
        receipt_oracle_failures = @($validationFailures)
        launch_ok = $launchOk
        passed = $launchOk
        fail_reason = $launchFailReason
    }
}

function Evaluate-LegGate([PSCustomObject]$Row, [hashtable]$Gate) {
    $reasons = New-Object Collections.Generic.List[string]
    if (-not $Row.launch_ok) { $reasons.Add($Row.fail_reason) }
    if ($Row.presented_frames -le 0) {
        $reasons.Add("presented_frames=$($Row.presented_frames) <= 0")
    }
    if ($Gate.ContainsKey('min_fps') -and $Row.presented_fps -lt $Gate.min_fps) {
        $reasons.Add("fps $($Row.presented_fps) < $($Gate.min_fps)")
    }
    if ($Gate.ContainsKey('max_work_ms') -and $Row.avg_render_work_ms -gt $Gate.max_work_ms) {
        $reasons.Add("avg_render_work_ms $($Row.avg_render_work_ms) > $($Gate.max_work_ms)")
    }
    if ($Gate.ContainsKey('require_gpu_nr') -and $Gate.require_gpu_nr) {
        if ($Row.gpu_rb -gt 0) { $reasons.Add("GPU_RB=$($Row.gpu_rb) > 0") }
        if ($Row.presented_frames -le 0 -or $Row.gpu_nr -ne $Row.presented_frames) {
            $reasons.Add("GPU_NR=$($Row.gpu_nr)/$($Row.presented_frames) != 100%")
        }
    }
    if ($Gate.ContainsKey('require_fs_ok') -and $Gate.require_fs_ok) {
        if ($Row.fullscreen_lost -gt 0 -or $Row.fullscreen_lost_mid_session) {
            $reasons.Add("fullscreen_lost=$($Row.fullscreen_lost) mid_session=$($Row.fullscreen_lost_mid_session)")
        }
    }
    if ($Gate.ContainsKey('require_cpu_recon') -and $Gate.require_cpu_recon) {
        if ($Row.presented_frames -le 0 -or ($Row.recon_consumed / [double]$Row.presented_frames) -lt 0.95) {
            $reasons.Add("recon_consumed=$($Row.recon_consumed)/$($Row.presented_frames) < 95%")
        }
        if ($Row.recon_own -gt 2) {
            $reasons.Add("recon_own=$($Row.recon_own) > 2")
        }
    }
    if ($Gate.ContainsKey('require_amaze_route') -and $Gate.require_amaze_route -eq 'slot') {
        if (-not $Row.texture_split_seen) {
            $reasons.Add("missing playback_smoke.texture_present_split telemetry")
        } elseif ([string]::IsNullOrWhiteSpace($Row.amaze_route)) {
            $reasons.Add("texture_present_split missing amaze_route telemetry")
        } else {
            if ($Row.amaze_route_slot -le 0) {
                $reasons.Add("amaze_route_slot=$($Row.amaze_route_slot) <= 0")
            }
            if ($Row.amaze_route_slot_fallback -gt 0) {
                $reasons.Add("amaze_route_slot_fallback=$($Row.amaze_route_slot_fallback) > 0")
            }
            $routeTotal = $Row.amaze_route_slot + $Row.amaze_route_inline + $Row.amaze_route_slot_fallback + $Row.amaze_route_warm_reuse + $Row.amaze_route_bridge
            if ($routeTotal -le 0 -or ($Row.amaze_route_slot / [double]$routeTotal) -lt 0.95) {
                $reasons.Add("amaze_route_slot=$($Row.amaze_route_slot)/$routeTotal < 95% (route=$($Row.amaze_route))")
            }
        }
    }
    if ($Gate.ContainsKey('require_look_assist_flavor') -and -not [string]::IsNullOrWhiteSpace([string]$Gate.require_look_assist_flavor)) {
        $reqFlavor = [string]$Gate.require_look_assist_flavor
        if ($Row.look_assist_safety_fallback) {
            $reasons.Add("look_assist safety_fallback triggered for flavor=$reqFlavor")
        }
        if ([string]::IsNullOrWhiteSpace($Row.look_assist_applied_flavor)) {
            $reasons.Add("missing look_assist.apply.result telemetry for flavor=$reqFlavor")
        } elseif (-not [string]::Equals($Row.look_assist_applied_flavor, $reqFlavor, [StringComparison]::OrdinalIgnoreCase)) {
            $reasons.Add("look_assist applied flavor='$($Row.look_assist_applied_flavor)' != '$reqFlavor'")
        }
    }
    $Row.passed = ($reasons.Count -eq 0)
    $Row.fail_reason = ($reasons -join '; ')
}

function Update-FailFast([PSCustomObject]$Row, [string]$SuiteLabel) {
    if (-not $Row.passed) {
        $script:consecFail++
        if ($script:consecFail -ge 2) {
            throw "FAIL_FAST: 2 consecutive failed legs in $SuiteLabel suite (last=$($Row.name): $($Row.fail_reason))"
        }
    } else {
        $script:consecFail = 0
    }
}

function Save-Results {
    $payload = [PSCustomObject]@{
        schema_version = 2
        generated_utc = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
        exe_path = $exeFull
        suite = $Suite
        quick = [bool]$Quick
        full = [bool]$Full
        planned_perf_legs = @($plannedPerfLegs)
        planned_flavor_legs = @($plannedFlavorLegs)
        perf_legs = @($perfResults)
        flavor_legs = @($flavorResults)
    }
    [IO.File]::WriteAllText($resultsJsonPath, ($payload | ConvertTo-Json -Depth 6), $script:utf8NoBom)
    $allRows = @() + $perfResults + $flavorResults
    if ($allRows.Count -gt 0) {
        $allRows | Export-Csv -Path $resultsCsvPath -NoTypeInformation -Encoding UTF8
    }
}

Write-ProgressLog "START run-um-auto-smoke Suite=$Suite Quick=$Quick Full=$Full SkipDisplayWake=$SkipDisplayWake Exe=$exeFull OutDir=$OutDir"
Save-Results

$origPath = $env:PATH
$env:PATH = "$pkgDir;$origPath"

$script:wakeUsingBachelor = $false
$script:wakeKeepAliveHandle = $null
$script:wakeFallbackActive = $false
$script:typedExitCode = $null
$script:abortReason = ''
$bachelorWakeModule = Join-Path $PSScriptRoot 'bachelor\AttrCudaArtifacts.psm1'

try {
    if (-not $SkipDisplayWake) {
        $bachelorImported = $false
        if (Test-Path -LiteralPath $bachelorWakeModule -PathType Leaf) {
            try {
                [void](Import-Module -Name $bachelorWakeModule -Force -ErrorAction Stop)
                $bachelorImported = $true
            } catch {
                Write-ProgressLog "DISPLAY_WAKE_IMPORT_WARN failed to import $bachelorWakeModule ($($_.Exception.Message)); using Win32 fallback"
            }
        }

        if ($bachelorImported) {
            $wakeRes = Start-AttrCudaDisplayWake
            $script:wakeUsingBachelor = $true
            Write-ProgressLog ("DISPLAY_WAKE mode=bachelor method={0} session_locked={1} ss_before={2} ss_after={3} secure_owner_only={4} dismiss_failed={5} send_err={6} exec_err={7}" -f `
                $wakeRes.method, $wakeRes.sessionLocked, $wakeRes.screensaverRunningBefore, $wakeRes.screensaverRunningAfter, `
                $wakeRes.screensaverSecureOwnerOnly, $wakeRes.dismissFailed, $wakeRes.sendInputError, $wakeRes.executionStateError)
            if ($wakeRes.sessionLocked -ne $false) {
                throw "SESSION_LOCKED_OWNER_ONLY: Console session is locked or unreadable; aborting unattended smoke suite."
            }
            if ($wakeRes.screensaverSecureOwnerOnly) {
                throw "SCREENSAVER_SECURE_OWNER_ONLY: Password-protected or unreadable screen saver active; aborting unattended smoke suite."
            }
            if ($wakeRes.dismissFailed) {
                throw "DISPLAY_WAKE_DISMISS_FAILED: Active screen saver failed to dismiss (ss_after=$($wakeRes.screensaverRunningAfter))."
            }
            $script:wakeKeepAliveHandle = Start-AttrCudaDisplayWakeKeepAlive
            $keepAliveSetupErr = if ($null -ne $script:wakeKeepAliveHandle) { [string]$script:wakeKeepAliveHandle.setupError } else { 'null_handle' }
            Write-ProgressLog ("DISPLAY_WAKE_KEEPALIVE mode=bachelor started={0} setup_err={1}" -f ($null -ne $script:wakeKeepAliveHandle), $keepAliveSetupErr)
            if ($null -eq $script:wakeKeepAliveHandle -or -not [string]::IsNullOrWhiteSpace($keepAliveSetupErr)) {
                throw "DISPLAY_WAKE_KEEPALIVE_FAILED: Failed to start display-wake keep-alive ($keepAliveSetupErr)."
            }
            $initKaHealth = Get-AttrCudaDisplayWakeKeepAliveHealth -Handle $script:wakeKeepAliveHandle
            if (-not $initKaHealth.healthy) {
                throw "DISPLAY_WAKE_KEEPALIVE_UNHEALTHY: Keep-alive unhealthy at startup ($($initKaHealth.reason))."
            }
        } else {
            $probe = Test-MlvInputDesktopSafe
            if (-not $probe.safe) {
                throw "DISPLAY_WAKE_UNSAFE_DESKTOP: Cannot wake or inject input on desktop ($($probe.reason))."
            }
            $ES_CONTINUOUS = [uint32]2147483648
            $ES_SYSTEM_REQUIRED = [uint32]0x00000001
            $ES_DISPLAY_REQUIRED = [uint32]0x00000002
            $prevExec = [MlvUmAutoSmokeWin32.NativeMethods]::SetThreadExecutionState($ES_CONTINUOUS -bor $ES_SYSTEM_REQUIRED -bor $ES_DISPLAY_REQUIRED)
            $execOk = ($prevExec -ne 0)
            if (-not $execOk) {
                throw "DISPLAY_WAKE_EXECUTION_STATE_FAILED: SetThreadExecutionState returned 0."
            }
            $script:wakeFallbackActive = $true
            $suiteNudge = Invoke-MlvMouseNudge
            Write-ProgressLog ("DISPLAY_WAKE mode=win32_fallback exec_state_ok={0} nudge_ok={1} sent={2} err={3}" -f `
                $execOk, $suiteNudge.ok, $suiteNudge.sent, $suiteNudge.error)
            if (-not $suiteNudge.ok) {
                throw "DISPLAY_WAKE_NUDGE_FAILED: Initial display-wake mouse nudge failed ($($suiteNudge.error))."
            }
        }
    } else {
        Write-ProgressLog "DISPLAY_WAKE skipped=True"
    }

    # --- SUITE A: PLAYBACK PERFORMANCE GATE ---
    if ($Suite -in @('All', 'Perf')) {
        $script:consecFail = 0
        $perfPreflightDone = $false
        $idx = 0
        foreach ($leg in $perfPlan) {
            $idx++
            $pngPath = Join-Path $pngDir ("perf-{0}.png" -f $leg.Id)
            $row = Invoke-MlvSmokeLeg -LegId $leg.Id -ClipPath $leg.Clip -PngPath $pngPath `
                -Mode $leg.Mode -Scale $leg.Scale -Debayer $leg.Debayer `
                -UseLookAssist $false -Flavor '' -LegSeconds $Seconds -LegSettleMs 1500
            Evaluate-LegGate -Row $row -Gate $leg.Gate
            $perfResults += $row
            Save-Results

            Write-ProgressLog ("PERF {0}/{1} {2} PASS={3} EXIT={4} FPS={5} PF={6} WORK={7}ms GPU_NR={8} GPU_RB={9} RECON={10}/{11} ROUTE={12} PNG={13}B {14}" -f `
                $idx, $perfPlan.Count, $leg.Id, $row.passed, $row.exit_code, $row.presented_fps, $row.presented_frames, `
                $row.avg_render_work_ms, $row.gpu_nr, $row.gpu_rb, $row.recon_consumed, $row.recon_own, $row.amaze_route, $row.png_bytes, $row.fail_reason)

            if (-not $perfPreflightDone) {
                $perfPreflightDone = $true
                if (-not $row.launch_ok) {
                    throw "PREFLIGHT_ABORT: Suite A clip-1 preflight leg $($leg.Id) failed ($($row.fail_reason))"
                }
            }
            Update-FailFast -Row $row -SuiteLabel 'Perf'
        }
    }

    # --- SUITE B: MULTI-FLAVOR LOOK ASSIST MATRIX ---
    if ($Suite -in @('All', 'Flavors')) {
        $script:consecFail = 0
        $flavorPreflightDone = $false
        $totalLegs = $resolvedFlavorEntries.Count * $Flavors.Count
        $legNum = 0
        foreach ($entry in $resolvedFlavorEntries) {
            foreach ($flav in $Flavors) {
                $legNum++
                $legId = "{0}-{1}" -f $entry.clip_base, $flav
                $pngPath = Join-Path $pngDir ("{0}-{1}.png" -f $entry.clip_base, $flav)
                $row = Invoke-MlvSmokeLeg -LegId $legId -ClipPath $entry.file -PngPath $pngPath `
                    -Mode 'GPU_WIN' -Scale 1 -Debayer 'amaze' `
                    -UseLookAssist $true -Flavor $flav -LegSeconds $Seconds -LegSettleMs $SettleMs
                [void]($row | Add-Member -NotePropertyName 'scene_type' -NotePropertyValue $entry.scene_type -Force)
                $flavorGate = @{ require_gpu_nr = $true; require_look_assist_flavor = $flav }
                Evaluate-LegGate -Row $row -Gate $flavorGate
                $flavorResults += $row
                Save-Results

                Write-ProgressLog ("FLAVOR {0}/{1} {2} ({3}) PASS={4} EXIT={5} WALL={6}ms PNG={7}B FPS={8} PF={9} GPU_NR={10} GPU_RB={11} LA={12} FB={13} {14}" -f `
                    $legNum, $totalLegs, $legId, $entry.scene_type, $row.passed, $row.exit_code, $row.wall_ms, $row.png_bytes, `
                    $row.presented_fps, $row.presented_frames, $row.gpu_nr, $row.gpu_rb, $row.look_assist_applied_flavor, $row.look_assist_safety_fallback, $row.fail_reason)

                if (-not $flavorPreflightDone) {
                    $flavorPreflightDone = $true
                    if (-not $row.launch_ok) {
                        throw "PREFLIGHT_ABORT: Suite B clip-1 preflight leg $legId failed ($($row.fail_reason))"
                    }
                }
                Update-FailFast -Row $row -SuiteLabel 'Flavors'
            }
        }
    }
} catch {
    $errMsg = $_.Exception.Message
    if ($null -ne $script:typedExitCode) {
        Write-ProgressLog ("ABORT_TYPED exit={0} {1}" -f $script:typedExitCode, $errMsg)
    } elseif ($errMsg -like 'PREFLIGHT_ABORT:*' -or $errMsg -like 'FAIL_FAST:*') {
        Write-ProgressLog ("ABORT {0}" -f $errMsg)
        [Console]::Error.WriteLine($errMsg)
        $script:abortReason = $errMsg
    } else {
        throw
    }
} finally {
    $env:PATH = $origPath
    if (-not $SkipDisplayWake) {
        if ($script:wakeUsingBachelor) {
            try {
                if ($script:wakeKeepAliveHandle) {
                    [void](Stop-AttrCudaDisplayWakeKeepAlive -Handle $script:wakeKeepAliveHandle)
                }
            } catch {}
            try {
                [void](Stop-AttrCudaDisplayWake)
            } catch {}
            Write-ProgressLog "DISPLAY_WAKE_STOP mode=bachelor"
        }
        if ($script:wakeFallbackActive) {
            try {
                if (Register-MlvAutoSmokeWin32) {
                    [void][MlvUmAutoSmokeWin32.NativeMethods]::SetThreadExecutionState([uint32]2147483648)
                }
            } catch {}
            Write-ProgressLog "DISPLAY_WAKE_STOP mode=win32_fallback"
        }
    }
}

Save-Results

if ($null -ne $script:typedExitCode) {
    Write-ProgressLog "COMPLETE run-um-auto-smoke EXIT=$script:typedExitCode"
    exit $script:typedExitCode
}

$overallExit = 0
$anyOracleInvalid = $false
if (-not [string]::IsNullOrEmpty($script:abortReason)) {
    $overallExit = 1
}
if ($perfResults.Count -lt $plannedPerfLegs.Count -or $flavorResults.Count -lt $plannedFlavorLegs.Count) {
    $overallExit = 1
}
foreach ($r in $perfResults) {
    if (-not $r.receipt_oracle_valid) { $anyOracleInvalid = $true }
    if (-not $r.passed -or $r.timed_out -or $r.exit_code -ne 0) { $overallExit = 1 }
}
foreach ($r in $flavorResults) {
    if (-not $r.receipt_oracle_valid) { $anyOracleInvalid = $true }
    if (-not $r.passed -or $r.timed_out -or $r.exit_code -ne 0) { $overallExit = 1 }
}
if ($anyOracleInvalid) {
    $overallExit = 43
}

if (-not $SkipAnalyze -and [string]::IsNullOrEmpty($script:abortReason) -and -not $anyOracleInvalid) {
    if (-not (Test-Path -LiteralPath $AnalyzerScript -PathType Leaf)) {
        Write-ProgressLog "ANALYZE_FAILED missing analyzer script: $AnalyzerScript"
        $overallExit = 1
    } else {
        $py = Get-Command python -ErrorAction SilentlyContinue
        if (-not $py) { $py = Get-Command python3 -ErrorAction SilentlyContinue }
        if (-not $py) {
            Write-ProgressLog "ANALYZE_FAILED python executable not found in PATH"
            $overallExit = 1
        } else {
            Write-ProgressLog "ANALYZE running $($py.Source) $AnalyzerScript"
            & $py.Source $AnalyzerScript --png-dir $pngDir --out-dir $OutDir --results-json $resultsJsonPath
            if ($LASTEXITCODE -ne 0) { $overallExit = 1 }
            Write-ProgressLog "ANALYZE_DONE exit=$LASTEXITCODE report=$(Join-Path $OutDir 'report.json') gallery=$(Join-Path $OutDir 'gallery.html')"
        }
    }
}

Write-ProgressLog "COMPLETE run-um-auto-smoke EXIT=$overallExit"
exit $overallExit
