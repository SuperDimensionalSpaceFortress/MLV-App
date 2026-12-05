# Cleanup: end any MLVApp started from the capture package and restore the app settings key to absent (the survey found none before it ran).
# Runs after capture-lib.ps1, so $script:RegKey is the one app settings key (HKCU\Software\magiclantern.MLVApp\MLVApp). Never touch any other key.
$killed = @(Get-Process MLVApp -ErrorAction SilentlyContinue | Where-Object { $_.Path -like 'G:\MLVApp-builds\20261202-master-c72a247b\*' })
foreach ($k in $killed) { Stop-Process -Id $k.Id -Force; "KILLED $($k.Id) $($k.Path)" }
$appKeyPath = 'Registry::' + $script:RegKey
"KEY_BEFORE=" + (Test-Path $appKeyPath)
& reg.exe delete $script:RegKey /f 2>$null | Out-Null
"KEY_AFTER=" + (Test-Path $appKeyPath)
