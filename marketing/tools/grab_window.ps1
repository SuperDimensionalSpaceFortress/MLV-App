param(
    [Parameter(Mandatory = $true)][int]$ProcessId,
    [Parameter(Mandatory = $true)][string]$OutFile,
    [switch]$Maximize,
    [switch]$Foreground,
    [long]$Hwnd = 0
)
if ($env:COMPUTERNAME -notin @('ULTRA-MAGNUS', 'BACHELOR')) { throw "REFUSED: this helper drives MLVApp and runs only on Ultra-Magnus or Bachelor, not $env:COMPUTERNAME" }
# Capture the main window of a process to a PNG (screen copy of its rectangle).
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class W {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, int f);
  [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr h, int a, out RECT r, int s);
}
'@
[void][W]::SetProcessDPIAware()
$p = Get-Process -Id $ProcessId
$h = $p.MainWindowHandle
if ($h -eq [IntPtr]::Zero) { throw 'no main window' }
if ($Maximize) { [void][W]::ShowWindow($h, 3) ; Start-Sleep -Milliseconds 800 }
if ($Foreground -or $Maximize) { [void][W]::SetForegroundWindow($h); Start-Sleep -Milliseconds 600 }
$r = New-Object W+RECT
# DWMWA_EXTENDED_FRAME_BOUNDS = 9 excludes the invisible resize border
[void][W]::DwmGetWindowAttribute($h, 9, [ref]$r, 16)
$w = $r.R - $r.L; $hgt = $r.B - $r.T
$bmp = New-Object System.Drawing.Bitmap $w, $hgt
$g = [System.Drawing.Graphics]::FromImage($bmp)
if ($Hwnd) { $h = [IntPtr]$Hwnd }
[void][W]::GetWindowRect($h, [ref]$r); $w = $r.R - $r.L; $hgt = $r.B - $r.T
$g.Dispose(); $bmp.Dispose(); $bmp = New-Object System.Drawing.Bitmap $w, $hgt; $g = [System.Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc(); [void][W]::PrintWindow($h, $dc, 2); $g.ReleaseHdc($dc)
$bmp.Save($OutFile, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose(); $bmp.Dispose()
"saved $OutFile ${w}x${hgt}"

