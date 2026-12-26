# Round 2: the guide's shot list on the Dual ISO fixture, full-resolution playback scale, window 2560x1440 at the venue's own DPI.
$Tag = '__TAG__'
$Out = "G:\Temp\mlv-gpu-profile\marketing-capture\$Tag"
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Exe = 'G:\MLVApp-builds\20261202-master-c72a247b\MLVApp.exe'
$Clip = 'G:\Temp\mlv-amaze\tests\fixtures\clips\large_dual_iso.mlv'
$ClipSha = '4815051E7E95D8ED861BF0C71B51EE88D052D63ED49AFCEEDEBDF14F993ED267'
if ((Get-FileHash $Clip -Algorithm SHA256).Hash -ne $ClipSha) { throw 'CLIP_HASH_MISMATCH' }
"EXE_SHA=" + (Get-FileHash $Exe -Algorithm SHA256).Hash

function Snap([string]$Name, [int]$WaitSec = 5) {
    Start-Sleep -Seconds $WaitSec
    Save-WindowPng $script:Main (Join-Path $Out "$Name.png")
}

function Open-Dialog([string]$ButtonName, [string]$ShotName) {
    # A modal dialog blocks the UIA Invoke call until it closes, so the click runs on its own thread and this one captures.
    $before = @(Get-AppWindows $script:P.Id | ForEach-Object { [long]$_.hwnd })
    $job = Start-ThreadJob -ArgumentList $script:P.Id, $ButtonName -ScriptBlock {
        param($procId, $name)
        Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
        $A = [System.Windows.Automation.AutomationElement]
        $c = New-Object System.Windows.Automation.PropertyCondition($A::ProcessIdProperty, $procId)
        $w = $A::RootElement.FindFirst([System.Windows.Automation.TreeScope]::Children, $c)
        $e = $w.FindFirst([System.Windows.Automation.TreeScope]::Descendants, (New-Object System.Windows.Automation.PropertyCondition($A::NameProperty, $name)))
        try { $e.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke() } catch { "invoke: $($_.Exception.Message)" }
    }
    $dlg = $null
    for ($i = 0; $i -lt 40 -and -not $dlg; $i++) {
        Start-Sleep -Milliseconds 500
        $dlg = @(Get-AppWindows $script:P.Id | Where-Object { [long]$_.hwnd -notin $before -and $_.w -gt 200 -and $_.h -gt 150 }) | Select-Object -First 1
    }
    if (-not $dlg) { "DIALOG_MISSING $ButtonName" }
    else {
        "DIALOG '$($dlg.title)' $($dlg.w)x$($dlg.h)"
        [void][MW]::SetForegroundWindow($dlg.hwnd); Start-Sleep -Seconds 2
        Save-WindowPng $dlg.hwnd (Join-Path $Out "$ShotName.png")
        [void][MW]::PostMessage($dlg.hwnd, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
        Start-Sleep -Seconds 2
    }
    Close-Dialogs $script:P.Id $script:Main
    Wait-Job $job -Timeout 20 | Out-Null; Receive-Job $job -ErrorAction SilentlyContinue; Remove-Job $job -Force -ErrorAction SilentlyContinue
}

function Show-Range([string]$Id) {
    $e = Find-Uia $script:P.Id $Id
    if ($e) { $rv = $e.GetCurrentPattern([System.Windows.Automation.RangeValuePattern]::Pattern); "RANGE $Id value=$($rv.Current.Value) $($rv.Current.Minimum)..$($rv.Current.Maximum)" }
}
function Set-Frac([string]$Id, [double]$Frac) {
    $e = Find-Uia $script:P.Id $Id
    if (-not $e) { "UIA_MISSING $Id"; return }
    $rv = $e.GetCurrentPattern([System.Windows.Automation.RangeValuePattern]::Pattern)
    $v = [Math]::Round($rv.Current.Minimum + ($rv.Current.Maximum - $rv.Current.Minimum) * $Frac)
    $rv.SetValue($v); Start-Sleep -Milliseconds 600
    "SET $Id=$v ($($rv.Current.Minimum)..$($rv.Current.Maximum))"
}

Backup-AppSettings $Out
# Full-resolution playback scale (Playback > Playback Resolution > Full res (1x) persists this value; the key is restored after the run).
& reg.exe add 'HKCU\Software\magiclantern.MLVApp\MLVApp\Playback' /v ScaleFactorOverride /t REG_DWORD /d 1 /f | Out-Null
"SEEDED ScaleFactorOverride=1"
$script:P = $null
try {
    $script:P = Start-CaptureApp -Exe $Exe -Clip $Clip
    $script:Main = $script:P.MainWindowHandle
    # Look Assist is on by default; on this fixture its colour-cast guard falls back to the baseline. Switch it off so the
    # status bar reads what the shots show (Look: Off). Pressed, never toggled: it runs on the clicked signal.
    (Find-Uia $script:P.Id 'checkBoxLookAssistEnable').GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
    Start-Sleep -Seconds 5
    'LOOK ' + (Find-Uia $script:P.Id 'lookLabelStatus').Current.Name

    Snap 's01-ungraded' 6
    'STATUS ' + ((Find-Uia $script:P.Id 'playbackInfoStatus').Current.Name)

    # Dual ISO Off / On (the clip opens with Dual ISO On).
    Invoke-Uia $script:P.Id 'toolButtonDualIsoOff'
    Snap 's02-dualiso-off' 8
    Invoke-Uia $script:P.Id 'toolButtonDualIsoOn'
    Snap 's03-dualiso-on' 10

    # Dialogs.
    Open-Dialog 'Clip Information' 's04-dialog-clipinfo'
    Open-Dialog 'Export Settings' 's05-dialog-export'

    # Manual grade: collapse RAW Correction so the processing sliders sit in view, then move them.
    foreach ($s in 'Exposure', 'Contrast', 'Temperature', 'Tint', 'Clarity', 'Vibrance', 'Saturation', 'DS', 'LS', 'Highlights', 'Shadows') { Show-Range "horizontalSlider$s" }
    Set-UiaToggle $script:P.Id 'groupBoxRawCorrection' $false
    Snap 's07-ungraded-panel' 4
    Set-Frac 'horizontalSliderExposure' 0.56
    Set-Frac 'horizontalSliderContrast' 0.64
    Set-Frac 'horizontalSliderClarity' 0.62
    Set-Frac 'horizontalSliderVibrance' 0.70
    Set-Frac 'horizontalSliderSaturation' 0.60
    Set-Frac 'horizontalSliderHighlights' 0.35
    Set-Frac 'horizontalSliderShadows' 0.62
    Snap 's08-graded' 8
    Write-UiaDump $script:P.Id (Join-Path $Out 'uia-graded.tsv')
} finally {
    if ($script:P) { Stop-CaptureApp $script:P }
    Restore-AppSettings $Out
}
"DONE $Out"
