# Round 1: launch the master package on the Dual ISO fixture, dump the UI Automation tree, capture the window once, close.
$Tag = '__TAG__'
$Out = "G:\Temp\mlv-gpu-profile\marketing-capture\$Tag"
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Exe = 'G:\MLVApp-builds\20261202-master-c72a247b\MLVApp.exe'
$Clip = 'G:\Temp\mlv-amaze\tests\fixtures\clips\large_dual_iso.mlv'
$ClipSha = '4815051E7E95D8ED861BF0C71B51EE88D052D63ED49AFCEEDEBDF14F993ED267'
if (-not (Test-Path $Exe)) { throw "EXE_MISSING $Exe" }
$h = (Get-FileHash $Clip -Algorithm SHA256).Hash
if ($h -ne $ClipSha) { throw "CLIP_HASH_MISMATCH $h" }
"EXE_SHA=" + (Get-FileHash $Exe -Algorithm SHA256).Hash
Add-Type -AssemblyName System.Windows.Forms
"SCREENS " + (([System.Windows.Forms.Screen]::AllScreens | ForEach-Object { "$($_.DeviceName) $($_.Bounds) primary=$($_.Primary)" }) -join '; ')
"DPI " + (Get-ItemProperty 'HKCU:\Control Panel\Desktop\WindowMetrics' -Name AppliedDPI -ErrorAction SilentlyContinue).AppliedDPI
Backup-AppSettings $Out
$p = $null
try {
    $p = Start-CaptureApp -Exe $Exe -Clip $Clip
    Start-Sleep -Seconds 6
    Save-WindowPng $p.MainWindowHandle (Join-Path $Out 'survey-main.png')
    Write-UiaDump $p.Id (Join-Path $Out 'uia.tsv')
    Get-AppWindows $p.Id | ForEach-Object { "WINDOW $($_.hwnd) '$($_.title)' $($_.w)x$($_.h)" }
} finally {
    if ($p) { Stop-CaptureApp $p }
    Restore-AppSettings $Out
}
"DONE $Out"
