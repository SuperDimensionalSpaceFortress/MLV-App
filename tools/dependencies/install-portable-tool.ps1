#Requires -Version 7.0
<#
.SYNOPSIS
Gives a job on a self-hosted Windows runner its Python or its C compiler without an installer.

.DESCRIPTION
CI-MQ-SELF-HOSTED-PYTHON-SETUP-1. actions/setup-python runs the python.org installer, which failed under the
service account of our runners. This script downloads one archive named in portable-tools.json, compares it with the
SHA-256 written there, unpacks it into a NEW folder under RUNNER_TEMP and puts that folder on GITHUB_PATH. It writes
no registry key, needs no administrator right, and never looks at a tool an earlier job left behind.

Once -Tool is bound, every refusal starts with its own name (PORTABLE_...), and nothing reaches GITHUB_PATH before every
check has passed. PowerShell itself refuses a missing or unknown -Tool, in its own words.
#>
[CmdletBinding()]
param([Parameter(Mandatory)][ValidateSet('python', 'mingw')][string]$Tool)

$ErrorActionPreference = 'Stop'
# Exit codes are read below, so that a failure carries its own name.
$PSNativeCommandUseErrorActionPreference = $false
# An error nobody foresaw gets a name too.
trap { if ("$_" -clike 'PORTABLE_*') { break }; throw "PORTABLE_TOOL_ERROR: $_" }

foreach ($name in 'RUNNER_TEMP', 'GITHUB_PATH', 'GITHUB_ENV') {
    if (-not [Environment]::GetEnvironmentVariable($name)) { throw "PORTABLE_TOOL_ENV: $name is not set" }
}
# PATH splits at a semicolon; tar.exe and a cp1252 pipe lose a letter outside ASCII.
if ($env:RUNNER_TEMP -cnotmatch '^[ -:<-~]+\z') { throw "PORTABLE_TOOL_ENV: RUNNER_TEMP holds a semicolon or a letter outside ASCII: $env:RUNNER_TEMP" }
$pin = (Get-Content -LiteralPath (Join-Path $PSScriptRoot 'portable-tools.json') -Raw | ConvertFrom-Json).$Tool
if ("$($pin.sha256)" -cnotmatch '^[0-9a-f]{64}\z') { throw "PORTABLE_TOOL_PIN: portable-tools.json holds no SHA-256 for $Tool" }
# One address: curl gives each address of a list, or of a pattern like {a,b}, its own time, and takes a leading - for an option.
if ($pin.url -isnot [string] -or $pin.url -cnotmatch '^[a-z]+://[^\s{}\[\]]+\z') { throw "PORTABLE_TOOL_PIN: portable-tools.json holds no single address for $Tool" }
# One plain name: the tool then lies directly in the new folder, and no value leads to one of an earlier job.
if ($pin.folder -isnot [string] -or $pin.folder -cnotmatch '^[0-9A-Za-z_-]+\z') { throw "PORTABLE_TOOL_FOLDER: portable-tools.json names the folder '$($pin.folder)' for $Tool, not one plain name" }
if ($Tool -eq 'python') {
    $wanted = (Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\..\.python-version') -Raw).Trim()
    if ("$($pin.version)" -cne $wanted) { throw "PORTABLE_TOOL_PIN: .python-version names $wanted, portable-tools.json pins $($pin.version)" }
}

$folder = Join-Path $env:RUNNER_TEMP ("portable-$Tool-" + [guid]::NewGuid().ToString('N').Substring(0, 12))
$null = New-Item -ItemType Directory -Path $folder
$archive = Join-Path $folder 'archive'
# Three attempts of at most 180 s with pauses of 5 and 15 s are 560 s. The limit is 590 s, less than a third of the
# shortest job that calls this script (30 minutes). The clock is read before every short wait of a pause and every
# transfer, and again after every transfer. If the process is stopped between a look and the wait or transfer behind it,
# that one can start after the limit; the next look then refuses, and its result does not count. curl does not retry: it
# would wait as long as a Retry-After of the server says, and with --retry-max-time it gives up with exit code 0.
# Get-Uptime does not jump; it counts whole seconds, so one second of the 590 stays unused.
$start = Get-Uptime
$failure = 'the time limit passed before the first attempt'
function Get-SecondsLeft { 589 - [int]((Get-Uptime) - $start).TotalSeconds }
foreach ($wait in 0, 5, 15) {
    if ((Get-SecondsLeft) -le $wait) { break }
    for ($piece = 0; $piece -lt 4 * $wait -and (Get-SecondsLeft) -ge 1; $piece++) { Start-Sleep -Milliseconds 250 }
    $left = Get-SecondsLeft
    if ($left -lt 1) { break }
    # -q first: no curlrc of the account is read.
    & "$env:SystemRoot\System32\curl.exe" -q --fail --silent --show-error --location --proto '=https,file' --proto-redir '=https' `
        --connect-timeout 30 --max-time ([Math]::Min(180, $left)) --output $archive $pin.url
    $code = $LASTEXITCODE
    $failure = if ((Get-SecondsLeft) -lt 1) { "the time limit passed before curl ended with code $code" } elseif ($code -ne 0) { "curl ended with code $code" }
    if (-not $failure) { break }
}
if ($failure) { throw "PORTABLE_TOOL_DOWNLOAD: $failure for $($pin.url)" }
$actual = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant()
if ($actual -cne $pin.sha256) { throw "PORTABLE_TOOL_HASH: $($pin.url) has SHA-256 $actual, the repository pins $($pin.sha256)" }
& "$env:SystemRoot\System32\tar.exe" -xf $archive -C $folder
if ($LASTEXITCODE -ne 0) { throw "PORTABLE_TOOL_UNPACK: tar ended with code $LASTEXITCODE" }
$links = @(Get-ChildItem -LiteralPath $folder -Recurse -Force -Attributes ReparsePoint)
if ($links) { throw "PORTABLE_TOOL_FOLDER: the archive holds a link, which can lead out of the new folder: $($links[0].FullName)" }
$root = Join-Path $folder $pin.folder
$settings = @()

if ($Tool -eq 'mingw') {
    $bin = Join-Path $root 'bin'
    $found = [string](& (Join-Path $bin 'gcc.exe') -dumpfullversion)
    if ($LASTEXITCODE -ne 0 -or $found -cne $pin.version) { throw "PORTABLE_MINGW_VERSION: gcc reports '$found', not $($pin.version)" }
    $paths = @($bin)
} else {
    # Python and pip settings of the machine or the account (PYTHONHOME, PIP_USER, pip.ini) end here, for this step and
    # every later one: an empty variable counts as not set. The user site is off because it outlives a job.
    $inherited = @(Get-ChildItem Env: | Where-Object { $_.Value -and $_.Name -match '^(PYTHON|PIP_|__PYVENV_LAUNCHER__\z)' } | ForEach-Object Name)
    foreach ($name in $inherited) { Remove-Item -LiteralPath "Env:$name" }
    $env:PYTHONNOUSERSITE = '1'
    $env:PIP_CONFIG_FILE = 'nul'
    $settings = @($inherited | ForEach-Object { "$_=" }) + 'PYTHONNOUSERSITE=1' + 'PIP_CONFIG_FILE=nul'
    $python = Join-Path $root 'python.exe'
    $found = [string](& $python -c "import sys; print('.'.join(map(str, sys.version_info[:3])), sys.maxsize > 2**32)")
    if ($LASTEXITCODE -ne 0 -or $found -cne "$($pin.version) True") { throw "PORTABLE_PYTHON_VERSION: python.exe reports '$found', not 64-bit $($pin.version)" }
    # The registry of the machine can add folders to sys.path, and no variable turns that off.
    $foreign = [string](& $python -c "import sys; print(*(p for p in sys.path if p and not (p + chr(92)).lower().startswith(sys.argv[1].lower())))" "$root\")
    if ($LASTEXITCODE -ne 0 -or $foreign) { throw "PORTABLE_PYTHON_FOLDER: this Python also reads '$foreign' outside $root" }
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
    Write-Output $pip
}
# Both files are open before either is written, and the path goes last: without it the settings publish no tool. When a
# write fails, both files get their old length back, so no later step sees settings without the tool. No buffer (1): a
# failed write is then not tried again when the file is closed. A last line without an end gets one first; the first new
# record would join it. That end is CR LF: the runner would take a lone LF and a CR that ends an old value for one line end.
$files = foreach ($file in $env:GITHUB_ENV, $env:GITHUB_PATH) { [IO.FileStream]::new($file, 'OpenOrCreate', 'ReadWrite', 'Read', 1) }
$before = $files | ForEach-Object Length
try {
    foreach ($i in 0, 1) {
        $lines = @(($settings, $paths)[$i]) + ''
        if ($before[$i]) {
            $null = $files[$i].Seek(-1, 'End')
            if ($files[$i].ReadByte() -ne 10) { $lines = @("`r") + $lines }
        }
        $bytes = [Text.Encoding]::UTF8.GetBytes($lines -join "`n")
        $files[$i].Write($bytes, 0, $bytes.Length)
    }
} catch {
    foreach ($i in 0, 1) { $files[$i].SetLength($before[$i]) }
    throw
} finally { $files.Dispose() }
Write-Output "PORTABLE_TOOL_READY tool=$Tool version=$($pin.version) folder=$root"
