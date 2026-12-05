# Cleanup: end any MLVApp started from the capture package and return the app settings key to absent.
# Runs after capture-lib.ps1, so $script:RegKey is the one app settings key (HKCU\Software\magiclantern.MLVApp\MLVApp). Never touch any other key.
# The key is checked now, not trusted from an earlier survey: if it exists, it is exported into this run's folder first and the delete is
# refused unless that backup file exists and is non-empty. Restore it with: reg.exe import <SETTINGS_BACKUP_PATH>.
$Tag = '__TAG__'
$Out = "G:\Temp\mlv-gpu-profile\marketing-capture\cleanup-$Tag"
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$killed = @(Get-Process MLVApp -ErrorAction SilentlyContinue | Where-Object { $_.Path -like 'G:\MLVApp-builds\20261202-master-c72a247b\*' })
foreach ($k in $killed) { Stop-Process -Id $k.Id -Force; "KILLED $($k.Id) $($k.Path)" }
$appKeyPath = 'Registry::' + $script:RegKey
"KEY_BEFORE=" + (Test-Path $appKeyPath)
Backup-AppSettings $Out
if ($script:RegExisted) {
    $backup = Join-Path $Out 'settings-backup.reg'
    if (-not (Test-Path $backup) -or (Get-Item $backup).Length -eq 0) { throw "REFUSED: no backup of $($script:RegKey) at $backup, so the key is not deleted" }
    "SETTINGS_BACKUP_PATH=$backup"
}
& reg.exe delete $script:RegKey /f 2>$null | Out-Null
"KEY_AFTER=" + (Test-Path $appKeyPath)
