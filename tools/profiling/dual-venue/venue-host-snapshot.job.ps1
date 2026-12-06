# venue-host-snapshot.job.ps1 -- READ-ONLY host snapshot, run ON THE VENUE (BACHELOR-HOST-SNAPSHOT-PER-BATCH-1).
# Invoke-VenueLeaseBatch.ps1 sends this file as a light agent job once after a batch's lease opens and once before it closes. It changes no setting.
# It prints ONE line: HOST_SNAPSHOT_JSON=<json>. A field that cannot be read is null and named in `errors`.
# The loop is the one PLAYBACK-CPU-OMP-T16P20-FULLSCREEN-BIMODAL-1 timed by hand: same arithmetic, same 600000000 iterations, one thread.
$ErrorActionPreference = 'Stop'
$errs = [ordered]@{}
function Read-Field([string]$Name, [scriptblock]$Get) {
    try { $v = & $Get; if ($null -eq $v) { throw 'no value' }; $v } catch { $errs[$Name] = ([string]$_.Exception.Message -replace '\s+', ' '); $null }
}
$schemes = 'HKLM:\SYSTEM\CurrentControlSet\Control\Power\User\PowerSchemes'
$n = 600000000
# adversary-3e261612.json A8: every instant is written Gregorian and with ':' separators whatever the venue's culture is (th-TH writes 2569, fi-FI writes dots)
$ci = [Globalization.CultureInfo]::InvariantCulture
$o = [ordered]@{ schema = 'mlv-app/venue-host-snapshot/v1'; capturedUtc = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ', $ci); host = [string]$env:COMPUTERNAME }
$o.activePowerSchemeGuid = Read-Field 'activePowerSchemeGuid' {
    $t = (powercfg /getactivescheme | Out-String)
    # adversary-510f7c6b.json A11: a query that failed prints no value, whatever it wrote
    if ($LASTEXITCODE -ne 0) { throw "the active scheme query ended with code $LASTEXITCODE" }
    if ($t -match '([0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12})') { $Matches[1].ToLowerInvariant() }
}
$o.overlayAcGuid = Read-Field 'overlayAcGuid' { ([string](Get-ItemProperty -Path $schemes -Name 'ActiveOverlayAcPowerScheme').ActiveOverlayAcPowerScheme).ToLowerInvariant() }
$o.overlayDcGuid = Read-Field 'overlayDcGuid' { ([string](Get-ItemProperty -Path $schemes -Name 'ActiveOverlayDcPowerScheme').ActiveOverlayDcPowerScheme).ToLowerInvariant() }
$o.subProcessorSha256 = Read-Field 'subProcessorSha256' {
    # adversary-510f7c6b.json A11: the processor settings of the scheme read above, by its GUID (SCHEME_CURRENT could be another scheme by now), and the dump must name that scheme
    $active = $o.activePowerSchemeGuid
    if (-not $active) { throw 'the active scheme is unknown, so its processor settings are not read' }
    $lines = @(powercfg /qh $active SUB_PROCESSOR)
    if ($LASTEXITCODE -ne 0) { throw "the settings query ended with code $LASTEXITCODE" }
    $block = (@($lines | ForEach-Object { ([string]$_).TrimEnd() }) -join "`n").Trim()
    if ($block -notmatch '54533251-82be-4824-96c1-47b60b740d00') { throw 'no SUB_PROCESSOR block in the output' }
    if ($block -notmatch [regex]::Escape($active)) { throw "the settings dump does not name the active scheme $active" }
    $sha = [Security.Cryptography.SHA256]::Create()
    try { -join @($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($block)) | ForEach-Object { $_.ToString('x2') }) } finally { $sha.Dispose() }
}
$o.lastBootUpTimeUtc = Read-Field 'lastBootUpTimeUtc' { (Get-CimInstance Win32_OperatingSystem -OperationTimeoutSec 10).LastBootUpTime.ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ', $ci) }
$o.acOnline = Read-Field 'acOnline' {
    Add-Type -AssemblyName System.Windows.Forms
    $line = [string][System.Windows.Forms.SystemInformation]::PowerStatus.PowerLineStatus
    if ($line -eq 'Online') { $true } elseif ($line -eq 'Offline') { $false } else { throw "PowerLineStatus $line" }
}
$o.cpuLoopIterations = $n
$o.cpuLoopMs = Read-Field 'cpuLoopMs' {
    Add-Type -TypeDefinition 'public static class VenueHostSnapshotLoop { public static ulong Run(long n) { ulong x = 88172645463325252UL; ulong acc = 0UL; for (long i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; acc += x & 0xFFUL; } return acc; } }'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    [void][VenueHostSnapshotLoop]::Run($n)
    $sw.Stop()
    [Math]::Round($sw.Elapsed.TotalMilliseconds, 1)
}
$o.errors = $errs
Write-Output ('HOST_SNAPSHOT_JSON=' + ($o | ConvertTo-Json -Compress -Depth 4))
