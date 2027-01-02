# Shared helpers for the marketing capture jobs. A job is this file followed by a step script (the joining script is card MARKETING-GUIDE-BUILD-SCRIPT-1), so the job that reaches the
# venue agent is one self-contained script. Everything here runs ON THE VENUE (Ultra-Magnus or Bachelor), in the agent's
# interactive desktop session. Nothing here may run on PC-MINI3.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Off
if ($env:COMPUTERNAME -notin @('ULTRA-MAGNUS', 'BACHELOR')) { throw "REFUSED: capture jobs run only on Ultra-Magnus or Bachelor, not $env:COMPUTERNAME" }
Add-Type -AssemblyName System.Drawing, System.Windows.Forms, UIAutomationClient, UIAutomationTypes
Add-Type @'
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class MW {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool MoveWindow(IntPtr h, int x, int y, int w, int hh, bool repaint);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, int f);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
}
'@
[void][MW]::SetProcessDPIAware()
$script:A = [System.Windows.Automation.AutomationElement]
$script:TS = [System.Windows.Automation.TreeScope]

function Get-AppWindows([int]$ProcessId) {
    $list = [System.Collections.Generic.List[object]]::new()
    $cb = [MW+EnumProc]{ param($h, $l)
        $wp = [uint32]0; [void][MW]::GetWindowThreadProcessId($h, [ref]$wp)
        if ($wp -eq $ProcessId -and [MW]::IsWindowVisible($h)) {
            $sb = [Text.StringBuilder]::new(512); [void][MW]::GetWindowText($h, $sb, 512)
            $r = New-Object MW+RECT; [void][MW]::GetWindowRect($h, [ref]$r)
            $list.Add([pscustomobject]@{ hwnd = $h; title = $sb.ToString(); w = $r.R - $r.L; h = $r.B - $r.T })
        }
        $true }
    [void][MW]::EnumWindows($cb, [IntPtr]::Zero)
    $list
}

function Save-WindowPng([IntPtr]$Hwnd, [string]$OutFile) {
    $r = New-Object MW+RECT; [void][MW]::GetWindowRect($Hwnd, [ref]$r)
    $w = $r.R - $r.L; $h = $r.B - $r.T
    $bmp = New-Object System.Drawing.Bitmap $w, $h
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $dc = $g.GetHdc(); [void][MW]::PrintWindow($Hwnd, $dc, 2); $g.ReleaseHdc($dc)
    $bmp.Save($OutFile, [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    "SAVED $OutFile ${w}x${h}"
}

function Get-UiaRoots([int]$ProcessId) {
    $cond = New-Object System.Windows.Automation.PropertyCondition($A::ProcessIdProperty, $ProcessId)
    @($A::RootElement.FindAll($TS::Children, $cond))
}

function Find-Uia([int]$ProcessId, [string]$Id) {
    # By objectName: Qt exposes the objectName path as the UIA AutomationId; the last segment is matched. Falls back to the Name.
    foreach ($w in Get-UiaRoots $ProcessId) {
        foreach ($e in @($w.FindAll($TS::Descendants, [System.Windows.Automation.Condition]::TrueCondition))) {
            $aid = [string]$e.Current.AutomationId
            if ($aid -ceq $Id -or $aid.EndsWith(".$Id")) { return $e }
        }
    }
    foreach ($w in Get-UiaRoots $ProcessId) {
        $nc = New-Object System.Windows.Automation.PropertyCondition($A::NameProperty, $Id)
        $e = $w.FindFirst($TS::Descendants, $nc); if ($e) { return $e }
    }
    $null
}

function Invoke-Uia([int]$ProcessId, [string]$Id, [int]$SettleMs = 900) {
    $e = Find-Uia $ProcessId $Id
    if (-not $e) { "UIA_MISSING $Id"; return $false }
    foreach ($pat in $e.GetSupportedPatterns()) {
        $o = $e.GetCurrentPattern($pat)
        switch ($pat.ProgrammaticName) {
            'InvokePatternIdentifiers.Pattern' { $o.Invoke(); Start-Sleep -Milliseconds $SettleMs; "UIA_INVOKE $Id"; return $true }
            'TogglePatternIdentifiers.Pattern' { $o.Toggle(); Start-Sleep -Milliseconds $SettleMs; "UIA_TOGGLE $Id"; return $true }
            'SelectionItemPatternIdentifiers.Pattern' { $o.Select(); Start-Sleep -Milliseconds $SettleMs; "UIA_SELECT $Id"; return $true }
            'ExpandCollapsePatternIdentifiers.Pattern' { $o.Expand(); Start-Sleep -Milliseconds $SettleMs; "UIA_EXPAND $Id"; return $true }
        }
    }
    "UIA_NOPATTERN $Id"; $false
}

function Set-UiaToggle([int]$ProcessId, [string]$Id, [bool]$On) {
    $e = Find-Uia $ProcessId $Id
    if (-not $e) { "UIA_MISSING $Id"; return }
    $t = $e.GetCurrentPattern([System.Windows.Automation.TogglePattern]::Pattern)
    $want = $(if ($On) { 'On' } else { 'Off' })
    for ($i = 0; $i -lt 3 -and [string]$t.Current.ToggleState -ne $want; $i++) { $t.Toggle(); Start-Sleep -Milliseconds 900 }
    "UIA_TOGGLESTATE $Id=$($t.Current.ToggleState)"
}

function Set-UiaRange([int]$ProcessId, [string]$Id, [double]$Value) {
    $e = Find-Uia $ProcessId $Id
    if (-not $e) { "UIA_MISSING $Id"; return }
    $rv = $e.GetCurrentPattern([System.Windows.Automation.RangeValuePattern]::Pattern)
    $rv.SetValue($Value); Start-Sleep -Milliseconds 500
    "UIA_RANGE $Id=$($rv.Current.Value) ($($rv.Current.Minimum)..$($rv.Current.Maximum))"
}

function Select-UiaComboItem([int]$ProcessId, [string]$Id, [string]$ItemName) {
    $e = Find-Uia $ProcessId $Id
    if (-not $e) { "UIA_MISSING $Id"; return }
    try { $e.GetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern).Expand(); Start-Sleep -Milliseconds 600 } catch {}
    $nc = New-Object System.Windows.Automation.PropertyCondition($A::NameProperty, $ItemName)
    $it = $e.FindFirst($TS::Descendants, $nc)
    if (-not $it) { foreach ($w in Get-UiaRoots $ProcessId) { $it = $w.FindFirst($TS::Descendants, $nc); if ($it) { break } } }
    if (-not $it) { "UIA_MISSING item $ItemName"; return }
    try { $it.GetCurrentPattern([System.Windows.Automation.SelectionItemPattern]::Pattern).Select() } catch { $it.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke() }
    Start-Sleep -Milliseconds 600
    try { $e.GetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern).Collapse() } catch {}
    "UIA_COMBO $Id=$ItemName"
}

function Write-UiaDump([int]$ProcessId, [string]$OutFile) {
    $lines = foreach ($w in Get-UiaRoots $ProcessId) {
        foreach ($e in @($w.FindAll($TS::Descendants, [System.Windows.Automation.Condition]::TrueCondition))) {
            $c = $e.Current; $b = $c.BoundingRectangle
            "{0}`t{1}`t{2}`t{3},{4},{5},{6}`t{7}" -f $c.ControlType.ProgrammaticName, $c.Name, $c.AutomationId, "$($b.X)", "$($b.Y)", "$($b.Width)", "$($b.Height)", $c.IsOffscreen
        }
    }
    $lines | Set-Content -Path $OutFile -Encoding utf8
    "UIA_DUMP $OutFile lines=$(@($lines).Count)"
}

$script:RegKey = 'HKCU\Software\magiclantern.MLVApp\MLVApp'   # AutomationSettings.h: QSettings(UserScope, "magiclantern.MLVApp", "MLVApp")
function Backup-AppSettings([string]$Dir) {
    $script:RegExisted = Test-Path 'HKCU:\Software\magiclantern.MLVApp\MLVApp'
    if ($script:RegExisted) {
        & reg.exe export $RegKey (Join-Path $Dir 'settings-backup.reg') /y | Out-Null
        if ($LASTEXITCODE -ne 0) { throw 'SETTINGS_BACKUP_FAILED' }
        $script:RegHash = (Get-FileHash (Join-Path $Dir 'settings-backup.reg')).Hash
    }
    "SETTINGS_BACKUP existed=$($script:RegExisted) values=$(if ($script:RegExisted) { (Get-Item 'HKCU:\Software\magiclantern.MLVApp\MLVApp').ValueCount }) lastUpdateCheck=$((Get-ItemProperty 'HKCU:\Software\magiclantern.MLVApp\MLVApp' -ErrorAction SilentlyContinue).lastUpdateCheck)"
}
function Restore-AppSettings([string]$Dir) {
    & reg.exe delete $RegKey /f 2>$null | Out-Null
    if ($script:RegExisted) { & reg.exe import (Join-Path $Dir 'settings-backup.reg') 2>$null | Out-Null }
    $check = ''
    if ($script:RegExisted) { & reg.exe export $RegKey (Join-Path $Dir 'settings-after.reg') /y | Out-Null; $check = ' identical=' + ((Get-FileHash (Join-Path $Dir 'settings-after.reg')).Hash -eq $script:RegHash) }
    "SETTINGS_RESTORED existed=$($script:RegExisted) now=$(Test-Path 'HKCU:\Software\magiclantern.MLVApp\MLVApp')$check"
}

function Start-CaptureApp([string]$Exe, [string]$Clip, [int]$X = 0, [int]$Y = 0, [int]$W = 2560, [int]$H = 1440) {
    $p = Start-Process -FilePath $Exe -ArgumentList ('"' + $Clip + '"') -WorkingDirectory (Split-Path $Exe) -PassThru
    $deadline = (Get-Date).AddSeconds(90)
    while ((Get-Date) -lt $deadline) { $p.Refresh(); if ($p.MainWindowHandle -ne [IntPtr]::Zero) { break }; Start-Sleep -Milliseconds 500 }
    if ($p.MainWindowHandle -eq [IntPtr]::Zero) { throw 'APP_NO_WINDOW' }
    Start-Sleep -Seconds 6
    [void][MW]::ShowWindow($p.MainWindowHandle, 9)
    [void][MW]::MoveWindow($p.MainWindowHandle, $X, $Y, $W, $H, $true)
    [void][MW]::SetForegroundWindow($p.MainWindowHandle)
    Start-Sleep -Seconds 4
    Write-Host "APP_STARTED pid=$($p.Id) hwnd=$($p.MainWindowHandle)"
    $p
}

function Stop-CaptureApp($Proc) {
    $Proc = @($Proc | Where-Object { $_ -is [System.Diagnostics.Process] })[0]
    if ($null -eq $Proc) { return 'APP_NONE' }
    if ($Proc.HasExited) { return 'APP_ALREADY_EXITED' }
    # Never save a session or settings: the process is ended, then the settings key is restored from the backup.
    Stop-Process -Id $Proc.Id -Force -ErrorAction SilentlyContinue
    $Proc.WaitForExit(15000) | Out-Null
    "APP_STOPPED exited=$($Proc.HasExited)"
}

function Close-Dialogs([int]$ProcessId, [IntPtr]$Main) {
    foreach ($d in Get-AppWindows $ProcessId) { if ($d.hwnd -ne $Main) { [void][MW]::PostMessage($d.hwnd, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero) } }
    Start-Sleep -Milliseconds 900
}
