# LOOK-REGRADE-CAPTURE-BOUND-STATE-1 r2: the evidence-bearing verdict on ONE capture receipt, for look-flavor-diff.py regrade.
# It runs the dual-venue validator every receipt reader uses (Test-DvReceiptValid, as New-VenueFlavorPair.ps1 does) on the exact bytes
# it reads, and prints ONE JSON line: the sha256 of those bytes, the validator's status, reasons and leg type, and the evidence directory
# it re-derived. It writes nothing and decides nothing: the caller compares the sha256 with its pin and accepts only status ADVISORY
# (a production receipt whose every claim re-derives; VENUE_ANCHOR_ABSENT is the standing reason no production receipt is VERIFIED).
# Any failure prints {"status":"ERROR",...} and exits 0, so the caller always gets one typed line.
param([Parameter(Mandatory)][string]$ReceiptPath, [Parameter(Mandatory)][string]$RepoRoot)
$ErrorActionPreference = 'Stop'
try {
    Import-Module (Join-Path $RepoRoot 'tools/profiling/dual-venue/DualVenueRunner.psm1') -Force -DisableNameChecking
    $bytes = [IO.File]::ReadAllBytes($ReceiptPath)
    $sha = ([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData($bytes)) -replace '-', '').ToLowerInvariant()
    $text = [Text.Encoding]::UTF8.GetString($bytes).TrimStart([char]0xFEFF)
    $receipt = $text | ConvertFrom-Json -ErrorAction Stop
    $v = Test-DvReceiptValid -Receipt $receipt -RepoRoot $RepoRoot -ReceiptText $text
    [pscustomobject]@{
        sha256 = $sha; status = [string]$v.status; legType = [string]$v.legType; evidenceDir = [string]$v.evidenceDir
        reasons = @(@($v.reasons) | ForEach-Object { [string]$_ })
    } | ConvertTo-Json -Compress -Depth 4
}
catch {
    [pscustomobject]@{ sha256 = $null; status = 'ERROR'; legType = $null; evidenceDir = $null; reasons = @("$($_.Exception.GetType().Name): $($_.Exception.Message)") } |
        ConvertTo-Json -Compress -Depth 4
}
exit 0
