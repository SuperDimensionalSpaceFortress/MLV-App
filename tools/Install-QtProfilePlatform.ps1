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
# PR 1098 r2 (adversary 6f597941 A4): a rebuild of the same tag with another kit finds the previous kit's
# qoffscreen.dll (windeployqt refreshes only qwindows). That file is REPLACED from the active kit, never
# refused: build-release.ps1 has already retired the old manifest, so a refusal made the tag unbuildable.
# The copy goes to a temp name beside it and is moved over the old entry (a link there is replaced, not
# followed); the hash check below still refuses anything that is not the active kit's plugin.
# PR 1098 r4 (adversary b32ea695 A6): a link is never "already the active kit's plugin", even when the file it
# points at hashes right (the publication hold refuses any reparse entry), so it is replaced like a stale file.
function Test-RegularPluginFile([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
    return ($null -ne $item -and -not $item.PSIsContainer -and -not ($item.Attributes -band [IO.FileAttributes]::ReparsePoint))
}
$targetSha = if (Test-RegularPluginFile $target) { (Get-FileHash -LiteralPath $target).Hash } else { $null }
if ($targetSha -ne $sha) {
    $staged = Join-Path $platforms ('.qoffscreen-' + [guid]::NewGuid().ToString('N') + '.tmp')
    try {
        [IO.File]::Copy($plugin, $staged, $false)
        [IO.File]::Move($staged, $target, $true)
    } finally {
        if (Test-Path -LiteralPath $staged) { Remove-Item -LiteralPath $staged -Force }
    }
}
if (-not (Test-RegularPluginFile $target) -or (Get-FileHash -LiteralPath $target).Hash -ne $sha) {
    throw 'QT_PLATFORM_KIT_MISMATCH qoffscreen.dll differs from the active Qt kit'
}
[ordered]@{ windows = $expected; offscreen = $sha }
