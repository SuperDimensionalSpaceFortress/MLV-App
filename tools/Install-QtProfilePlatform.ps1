# windeployqt normally selects only qwindows. Offscreen automation needs
# a second backend from exactly the kit that supplied this package.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$QtBin, [Parameter(Mandatory)][string]$Package)
$ErrorActionPreference = 'Stop'
$source = Join-Path (Split-Path -Parent (Resolve-Path -LiteralPath $QtBin).Path) 'plugins\platforms'
$platforms = (Resolve-Path -LiteralPath (Join-Path $Package 'platforms')).Path
$expected = (Get-FileHash -LiteralPath (Join-Path $source 'qwindows.dll')).Hash
if ((Get-FileHash -LiteralPath (Join-Path $platforms 'qwindows.dll')).Hash -ne $expected) {
    throw 'QT_PLATFORM_KIT_MISMATCH qwindows.dll differs from the active Qt kit'
}
$plugin = Join-Path $source 'qoffscreen.dll'
$target = Join-Path $platforms 'qoffscreen.dll'
$sha = (Get-FileHash -LiteralPath $plugin).Hash
if (-not (Test-Path -LiteralPath $target)) {
    [IO.File]::Copy($plugin, $target, $false)
}
if ((Get-FileHash -LiteralPath $target).Hash -ne $sha) {
    throw 'QT_PLATFORM_KIT_MISMATCH qoffscreen.dll differs from the active Qt kit'
}
[ordered]@{ windows = $expected; offscreen = $sha }
