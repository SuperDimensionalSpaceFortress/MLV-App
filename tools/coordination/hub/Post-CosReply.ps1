# Post-CosReply.ps1 - HUB-A0-ACK-PREFIX-1 r1: the only way a hub process posts a reply to a Chief-of-Staff ask.
#   pwsh -NoProfile -File Post-CosReply.ps1 -Pr <int> -BodyFile <path> [-Repo SuperDimensionalSpaceFortress/MLV-App] [-WhatIf]
# Why: the CoS duty (CLAUDE.md, Standing October 15) is a reply that STARTS `ACK:` or `DISTINGUISH:`. The hub posts as the same GitHub account Dot / CoS uses,
# so cos-open-ask-scan.ps1 tells a reply from an ask by its text alone. Two hand-posted replies broke that: #696 `ACK (plan update; ...)` (no colon: not an answer, Dot's ask stayed UNANSWERED) and
# #704 (bold prose, then `DISTINGUISH on authorship. ACK on the remedy.`: the scan read the reply itself as a new ask).
# Rule enforced: the first non-blank line of the body begins, at column 0, with exactly `ACK:` or `DISTINGUISH:` (case-sensitive; no markdown, quote, bullet or indent in front).
#   Anything else: `COS_REPLY_REFUSED reason=<...>` on stdout, exit 2, nothing posted.
# ONE copy of the scan's rules: the ask test (function HasAskText) and the answer pattern (the `^\s*(ACK|DISTINGUISH):` literal) are read out of cos-open-ask-scan.ps1 with the PowerShell parser at run time,
#   not copied, so a future change to the scan changes this wrapper with it (Test-PostCosReply.ps1 also compares both against a real scan run). A scan that cannot be read or parsed is a failure (exit 3), never a post.
# Output lines (stdout): COS_REPLY_CLASS scan_answer=<True|False> scan_ask=<True|False> (how the scan would read this text as an owner comment), then one of
#   COS_REPLY_REFUSED reason=<token> [first=<text>]   exit 2
#   COS_REPLY_WARN reason=body-holds-ask-pattern line=<n>   (a later line matches the scan's ask test; allowed, because a body that starts ACK: / DISTINGUISH: is never an ask to the scan)
#   COS_REPLY_OK pr=<N> (whatif)   exit 0, -WhatIf
#   COS_REPLY_POSTED pr=<N> url=<url>   exit 0
#   COS_REPLY_ERROR reason=<token>   exit 3 (bad input or scan unreadable) / 4 (gh failed)
# -GhExe is a test seam (a .ps1 is run through pwsh -NoProfile -File). ASCII only, PowerShell 7.
param(
    [Parameter(Mandatory = $true)][int]$Pr,
    [Parameter(Mandatory = $true)][string]$BodyFile,
    [string]$Repo = 'SuperDimensionalSpaceFortress/MLV-App',
    [string]$ScanPath = (Join-Path $PSScriptRoot 'cos-open-ask-scan.ps1'),
    [string]$GhExe = 'gh',
    [int]$GhTimeoutSec = 120,
    [switch]$WhatIf
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Fail([string]$Line, [int]$Code) { Write-Output $Line; exit $Code }
function Ascii([string]$S, [int]$Max = 60) {
    $t = ($S -replace '[^\x20-\x7E]', '?')
    if ($t.Length -gt $Max) { $t = $t.Substring(0, $Max) + '...' }
    return $t
}

if ($Pr -le 0) { Fail 'COS_REPLY_ERROR reason=bad-pr' 3 }
if ($Repo -notmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') { Fail 'COS_REPLY_ERROR reason=bad-repo' 3 }
if (-not (Test-Path -LiteralPath $BodyFile -PathType Leaf)) { Fail "COS_REPLY_ERROR reason=body-file-missing path=$(Ascii $BodyFile 120)" 3 }

# ---------------------------------------------------------------- the scan's own rules, read from its source
$askFn = $null; $answerPattern = $null
try {
    $tok = $null; $perr = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($ScanPath, [ref]$tok, [ref]$perr)
    if ($perr -and $perr.Count -gt 0) { throw "scan has $($perr.Count) parse error(s)" }
    $fnAst = $ast.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'HasAskText' }, $true)
    if ($null -eq $fnAst) { throw 'function HasAskText not found' }
    . ([scriptblock]::Create($fnAst.Extent.Text))
    $askFn = $true
    $lits = @($ast.FindAll({ param($n) $n -is [Management.Automation.Language.StringConstantExpressionAst] -and $n.Value -match '^\^\\s\*\(ACK\|DISTINGUISH\):' }, $true) | ForEach-Object { [string]$_.Value } | Select-Object -Unique)
    if ($lits.Count -ne 1) { throw "expected exactly one distinct answer pattern literal, found $($lits.Count)" }
    $answerPattern = $lits[0]
} catch {
    Fail "COS_REPLY_ERROR reason=scan-classifier-unavailable detail=$(Ascii ([string]$_.Exception.Message) 120)" 3
}

$body = [IO.File]::ReadAllText($BodyFile, [Text.Encoding]::UTF8)
$lines = @($body -split "\r?\n")
$firstIdx = -1
for ($i = 0; $i -lt $lines.Count; $i++) { if ($lines[$i].Trim() -ne '') { $firstIdx = $i; break } }

# how the scan reads this text as an OWNER comment (cos-open-ask-scan.ps1: an answer is [regex]::Match on the pattern, case-sensitive; an ask is a body that does NOT match it case-insensitively and holds HasAskText)
$scanAnswer = [regex]::Match($body, $answerPattern).Success
$scanAsk = ($body -notmatch $answerPattern) -and (HasAskText $body)
Write-Output "COS_REPLY_CLASS scan_answer=$scanAnswer scan_ask=$scanAsk"

if ($firstIdx -lt 0) { Fail 'COS_REPLY_REFUSED reason=empty-body' 2 }
$first = $lines[$firstIdx]
if (-not ($first.StartsWith('ACK:', [StringComparison]::Ordinal) -or $first.StartsWith('DISTINGUISH:', [StringComparison]::Ordinal))) {
    Fail "COS_REPLY_REFUSED reason=first-line-not-ack-or-distinguish-prefix first=$(Ascii $first)" 2
}
if (-not $scanAnswer) { Fail "COS_REPLY_REFUSED reason=scan-would-not-read-as-answer first=$(Ascii $first)" 2 }

# a later line that matches the scan's ask test: harmless today (the scan never reads an ACK:/DISTINGUISH: owner comment as an ask) but it would matter on a rule change
# @(...) keeps a one-line remainder an array: under StrictMode a lone string has no .Count
$rest = @(if ($firstIdx + 1 -lt $lines.Count) { $lines[($firstIdx + 1)..($lines.Count - 1)] })
for ($j = 0; $j -lt $rest.Count; $j++) {
    if (HasAskText ([string]$rest[$j])) { Write-Output "COS_REPLY_WARN reason=body-holds-ask-pattern line=$($firstIdx + 2 + $j)"; break }
}

if ($WhatIf) { Write-Output "COS_REPLY_OK pr=$Pr (whatif)"; exit 0 }

# ---------------------------------------------------------------- post
$ghArgs = @('pr', 'comment', [string]$Pr, '--repo', $Repo, '--body-file', $BodyFile)
$exe = $GhExe
if ($GhExe -like '*.ps1') { $exe = 'pwsh'; $ghArgs = @('-NoProfile', '-File', $GhExe) + $ghArgs }
$psi = [Diagnostics.ProcessStartInfo]::new($exe)
foreach ($a in $ghArgs) { $psi.ArgumentList.Add($a) }
$psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false
$psi.StandardOutputEncoding = [Text.Encoding]::UTF8; $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
$proc = $null
try { $proc = [Diagnostics.Process]::Start($psi) } catch { Fail "COS_REPLY_ERROR reason=gh-not-started detail=$(Ascii ([string]$_.Exception.Message) 120)" 4 }
$so = $proc.StandardOutput.ReadToEndAsync(); $se = $proc.StandardError.ReadToEndAsync()
if (-not $proc.WaitForExit($GhTimeoutSec * 1000)) {
    try { $proc.Kill($true) } catch {}
    Fail "COS_REPLY_ERROR reason=gh-timeout seconds=$GhTimeoutSec" 4
}
$proc.WaitForExit()
if ($proc.ExitCode -ne 0) { Fail "COS_REPLY_ERROR reason=gh-failed exit=$($proc.ExitCode) detail=$(Ascii (([string]$se.Result) -replace '\s+', ' ') 160)" 4 }
$url = @(([string]$so.Result) -split "\r?\n" | Where-Object { $_ -match '^https://\S+' } | Select-Object -Last 1)
$urlText = if ($url.Count -gt 0) { [string]$url[0] } else { 'unknown' }
Write-Output "COS_REPLY_POSTED pr=$Pr url=$urlText"
exit 0
