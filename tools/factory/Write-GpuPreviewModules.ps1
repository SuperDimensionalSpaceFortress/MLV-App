# Called by the booked venue during playback, with the smoke runner's child PID.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$RequestDir,
    [Parameter(Mandatory)][int]$AppProcessId,
    [Parameter(Mandatory)][ValidateSet(1,2,4,8)][int]$Scale,
    [Parameter(Mandatory)][ValidateSet('cold','warm','seek','pause','aba','no-readback')][string]$Mode
)
$ErrorActionPreference = 'Stop'
$RequestDir = (Resolve-Path -LiteralPath $RequestDir).Path
$binding = Join-Path $RequestDir 'binding.json'
$request = Get-Content -LiteralPath (Join-Path $RequestDir 'request.json') -Raw | ConvertFrom-Json
$hostName = [Environment]::MachineName.ToLowerInvariant()
if ($request.host -cne $hostName -or $request.cases -notcontains 'preview') { throw 'Wrong preview venue or request' }
# A request with any preview_hold has no approved reference. Its preview case is never observed.
if ($null -ne $request.PSObject.Properties['preview_hold']) { throw 'Preview case is held; no approved reference' }
$process = Get-Process -Id $AppProcessId -ErrorAction Stop
try {
    $exe = $process.MainModule.FileName
    if ((Split-Path $exe -Leaf) -notmatch '^MLVApp(-[a-f0-9]+)?\.exe$') { throw 'Unexpected preview process' }
    $modeLower = $Mode.ToLowerInvariant()
    $record = [ordered]@{
        host=$hostName; attempt=$request.attempt; pid=$process.Id
        scale=$Scale; mode=$modeLower
        binding=(Get-FileHash -LiteralPath $binding).Hash.ToLowerInvariant()
        exe=(Get-FileHash -LiteralPath $exe).Hash.ToLowerInvariant()
        observedUtc=[datetime]::UtcNow.ToString('o'); dll=$null; debayer=$null
    }
    if ($process.StartTime) { $record['processCreationTimeUtc'] = $process.StartTime.ToUniversalTime().ToString('o') }
    $modules = $process.Modules
    foreach ($key in 'dll','debayer') {
        $name = if ($key -eq 'dll') { 'igpu_recon_cuda.dll' } else { 'igpu_amaze_debayer_cuda.dll' }
        $found = @($modules | Where-Object ModuleName -eq $name)
        if ($found.Count -gt 1) { throw "Ambiguous loaded plugin $name" }
        if ($found.Count) { $record[$key] = (Get-FileHash -LiteralPath $found[0].FileName).Hash.ToLowerInvariant() }
    }
    if ($process.HasExited) { throw 'Preview ended during observation' }
    $path = Join-Path $RequestDir "preview-$Scale-$modeLower.modules.json"
    $file = [IO.File]::Open($path, 'CreateNew', 'Write', 'None')
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes(($record | ConvertTo-Json -Compress))
        $file.Write($bytes, 0, $bytes.Length)
    } finally { $file.Dispose() }
} finally { $process.Dispose() }
