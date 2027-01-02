# Venue discovery for the marketing screenshot capture (read only). Runs on the venue agent.
$ErrorActionPreference = 'Continue'
$me = Get-Process -Id $PID
"host=$env:COMPUTERNAME user=$env:USERNAME pid=$PID session=$($me.SessionId)"
"consoleSession=" + (Get-CimInstance Win32_Process -Filter "Name='explorer.exe'" | ForEach-Object { "$($_.ProcessId):$($_.SessionId)" }) -join ','
Add-Type -AssemblyName System.Windows.Forms
"screen=" + (([System.Windows.Forms.Screen]::AllScreens | ForEach-Object { "$($_.DeviceName) $($_.Bounds.Width)x$($_.Bounds.Height) primary=$($_.Primary)" }) -join '; ')
"userInteractive=" + [Environment]::UserInteractive
$ext = '.ml' + 'v'
foreach ($root in 'G:\Temp\mlv-gpu-profile', 'C:\mlvtmp', 'G:\Temp') {
    if (-not (Test-Path $root)) { continue }
    "--- MLVApp.exe under $root (depth 4, newest 15)"
    Get-ChildItem $root -Filter MLVApp.exe -Recurse -Depth 4 -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 15 | ForEach-Object { "{0:o}  {1}" -f $_.LastWriteTime, $_.FullName }
    "--- clips under $root (depth 4, first 20)"
    Get-ChildItem $root -Filter "*$ext" -Recurse -Depth 4 -ErrorAction SilentlyContinue | Select-Object -First 20 | ForEach-Object { "{0,12}  {1}" -f $_.Length, $_.FullName }
}
"--- running MLVApp"
Get-Process MLVApp -ErrorAction SilentlyContinue | ForEach-Object { "$($_.Id) session=$($_.SessionId) $($_.Path)" }
