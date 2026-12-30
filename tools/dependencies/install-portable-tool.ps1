#Requires -Version 7.0
<#
.SYNOPSIS
Gives a job on a self-hosted Windows runner its Python or its C compiler without an installer.

.DESCRIPTION
CI-MQ-SELF-HOSTED-PYTHON-SETUP-1. actions/setup-python runs the python.org installer, which failed under the
service account of our runners. This script downloads one archive named in portable-tools.json, compares it with the
SHA-256 written there, unpacks it into a NEW folder under RUNNER_TEMP and puts that folder on GITHUB_PATH. It writes
no registry key, needs no administrator right, and never looks at a tool an earlier job left behind.

Every refusal starts with its own name (PORTABLE_...), and nothing reaches GITHUB_PATH before every check has passed.
#>
[CmdletBinding()]
param([Parameter(Mandatory)][ValidateSet('python', 'mingw')][string]$Tool)

$ErrorActionPreference = 'Stop'
# Exit codes are read below, so that a failure carries its own name.
$PSNativeCommandUseErrorActionPreference = $false

foreach ($name in 'RUNNER_TEMP', 'GITHUB_PATH', 'GITHUB_ENV') {
    if (-not [Environment]::GetEnvironmentVariable($name)) { throw "PORTABLE_TOOL_ENV: $name is not set" }
}
$pin = (Get-Content -LiteralPath (Join-Path $PSScriptRoot 'portable-tools.json') -Raw | ConvertFrom-Json).$Tool
if ($pin.sha256 -cnotmatch '^[0-9a-f]{64}\z') { throw "PORTABLE_TOOL_PIN: portable-tools.json holds no SHA-256 for $Tool" }
if ($Tool -eq 'python') {
    $wanted = (Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\..\.python-version') -Raw).Trim()
    if ($pin.version -cne $wanted) { throw "PORTABLE_TOOL_PIN: .python-version names $wanted, portable-tools.json pins $($pin.version)" }
}

$folder = Join-Path $env:RUNNER_TEMP ("portable-$Tool-" + [guid]::NewGuid().ToString('N').Substring(0, 12))
$null = New-Item -ItemType Directory -Path $folder
$archive = Join-Path $folder 'archive'
# -q first: no curlrc of the account is read.
& "$env:SystemRoot\System32\curl.exe" -q --fail --silent --show-error --location --proto '=https,file' --proto-redir '=https' `
    --connect-timeout 30 --max-time 180 --retry 3 --retry-all-errors --output $archive $pin.url
if ($LASTEXITCODE -ne 0) { throw "PORTABLE_TOOL_DOWNLOAD: curl ended with code $LASTEXITCODE for $($pin.url)" }
$actual = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant()
if ($actual -cne $pin.sha256) { throw "PORTABLE_TOOL_HASH: $($pin.url) has SHA-256 $actual, the repository pins $($pin.sha256)" }
& "$env:SystemRoot\System32\tar.exe" -xf $archive -C $folder
if ($LASTEXITCODE -ne 0) { throw "PORTABLE_TOOL_UNPACK: tar ended with code $LASTEXITCODE" }
$root = Join-Path $folder $pin.folder

if ($Tool -eq 'mingw') {
    $bin = Join-Path $root 'bin'
    $found = [string](& (Join-Path $bin 'gcc.exe') -dumpfullversion)
    if ($LASTEXITCODE -ne 0 -or $found -cne $pin.version) { throw "PORTABLE_MINGW_VERSION: gcc reports '$found', not $($pin.version)" }
    $paths = @($bin)
} else {
    # The user site of the service account outlives a job and stands before site-packages, so it is off here and in every later step.
    $env:PYTHONNOUSERSITE = '1'
    $python = Join-Path $root 'python.exe'
    $found = @(& $python -c "import sys; print('.'.join(map(str, sys.version_info[:3])), sys.maxsize > 2**32); print(sys.prefix)")
    if ($LASTEXITCODE -ne 0 -or $found[0] -cne "$($pin.version) True") { throw "PORTABLE_PYTHON_VERSION: python.exe reports '$($found[0])', not 64-bit $($pin.version)" }
    # A PYTHONHOME of the machine would point this python.exe at another folder's library.
    if ($found[1] -ine $root) { throw "PORTABLE_PYTHON_FOLDER: python.exe runs from $($found[1]), not from $root" }
    $pip = [string](& $python -m pip --version)
    if ($LASTEXITCODE -ne 0 -or -not $pip.Contains(" from $root\", [StringComparison]::OrdinalIgnoreCase)) { throw "PORTABLE_PYTHON_PIP: this Python has no pip of its own: '$pip'" }
    # The archive holds no py.exe, and hosted runners have one.
    & $python (Join-Path $PSScriptRoot 'portable_py_launcher.py')
    if ($LASTEXITCODE -ne 0) { throw "PORTABLE_PYTHON_LAUNCHER: py.exe was not made (code $LASTEXITCODE)" }
    $launched = [string](& (Join-Path $root 'py.exe') -3 -c "import sys; print(sys.prefix)")
    if ($LASTEXITCODE -ne 0 -or $launched -ine $root) { throw "PORTABLE_PYTHON_LAUNCHER: py.exe -3 runs '$launched', not $root" }
    $scripts = Join-Path $root 'Scripts'
    $null = New-Item -ItemType Directory -Path $scripts -Force
    # The runner puts the last line first.
    $paths = @($scripts, $root)
    [IO.File]::AppendAllText($env:GITHUB_ENV, "PYTHONNOUSERSITE=1`n")
    Write-Output $pip
}
[IO.File]::AppendAllText($env:GITHUB_PATH, (($paths -join "`n") + "`n"))
Write-Output "PORTABLE_TOOL_READY tool=$Tool version=$($pin.version) folder=$root"
