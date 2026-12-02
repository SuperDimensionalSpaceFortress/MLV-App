# Cleanup: end any MLVApp started from the capture package and restore the app settings key to absent (the survey found none before it ran).
$killed = @(Get-Process MLVApp -ErrorAction SilentlyContinue | Where-Object { $_.Path -like 'G:\MLVApp-builds\20261202-master-c72a247b\*' })
foreach ($k in $killed) { Stop-Process -Id $k.Id -Force; "KILLED $($k.Id) $($k.Path)" }
"KEY_BEFORE=" + (Test-Path 'HKCU:\Software\magiclantern')
& reg.exe delete 'HKCU\Software\magiclantern' /f 2>$null | Out-Null
"KEY_AFTER=" + (Test-Path 'HKCU:\Software\magiclantern')
