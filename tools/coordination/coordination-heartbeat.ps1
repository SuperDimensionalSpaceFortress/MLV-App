param(
    [Parameter(Mandatory = $true)]
    [string]$RepoRoot,
    [switch]$Once
)

$ErrorActionPreference = 'Stop'
$script = Join-Path $PSScriptRoot 'coordination_watchdog.py'
$arguments = @($script, '--repo-root', $RepoRoot)
. (Join-Path $PSScriptRoot '..\Resolve-RepoPython.ps1')
$rp = Resolve-RepoPython
$pythonExe = $rp.Path
$pythonLead = @($rp.Lead)
if ($rp.Fallback) {
    $python3 = Get-Command python3.exe -ErrorAction SilentlyContinue
    if ($python3) { $pythonExe = $python3.Source; $pythonLead = @() }
}
if (-not $pythonExe) {
    throw 'Python 3 launcher not found (tried the installed runtime, python3.exe and py)'
}
$result = & $pythonExe @pythonLead @arguments 2>&1
$exitCode = $LASTEXITCODE
$result | Write-Output

if (-not $Once) {
    while ($true) {
        Start-Sleep -Seconds 600
        $result = & $pythonExe @pythonLead @arguments 2>&1
        $exitCode = $LASTEXITCODE
        $result | Write-Output
    }
}

exit $exitCode
