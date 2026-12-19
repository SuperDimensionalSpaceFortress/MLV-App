# The caller owns every acquired stream, including on partial failure.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Package,
    [Parameter(Mandatory)][System.Collections.IDictionary]$Hashes,
    [Parameter(Mandatory)][AllowEmptyCollection()][Collections.Generic.List[IO.Stream]]$Streams
)
$ErrorActionPreference = 'Stop'
foreach ($name in 'windows', 'offscreen') {
    $file = Join-Path $Package "platforms/q$name.dll"
    $bytes = (Get-Item -LiteralPath $file).Length
    $hold = Open-PinnedFileHold -Path $file -ExpectedSha256 $Hashes[$name] -ExpectedBytes $bytes
    if (!$hold.ok) { throw "Qt plugin changed before publication: $($hold.reason)" }
    $Streams.Add($hold.stream)
}
