# Post-CosReply.ps1 - HUB-A0-ACK-PREFIX-1 r1: the only way a hub process posts a reply to a Chief-of-Staff ask.
#   pwsh -NoProfile -File Post-CosReply.ps1 -Pr <int> -BodyFile <path> [-AskId <id>[,<id>]] [-Repo SuperDimensionalSpaceFortress/MLV-App] [-WhatIf]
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
# WHICH ASK (COS-READERS-ALL-ADVISORS-1 r2): -AskId <comment id>[,<id>...] names the asks this reply answers (issue comment, submitted review or inline review comment). The open asks come from the scan itself
#   (`cos-open-ask-scan.ps1 -AsksOfPr <Pr>`, the same rules and the same open-ask list), and the scan also says which of them the finished text would close, so nothing here repeats its rules.
#   With -AskId the reply gets one last line `Answers: <link> [<link> ...]`, the form the scan reads. Before anything is posted:
#     COS_REPLY_REFUSED reason=bad-ask-id | ask-not-open id=<id> open=<ids>   an id that is no open ask of this PR (answered, on another PR, no ask, mistyped)
#     COS_REPLY_REFUSED reason=ask-id-needed open=<ids>                       more than one ask is open and no -AskId is given
#     COS_REPLY_REFUSED reason=reply-closes-other-asks closes=<ids> want=<ids>   the text itself names another ask, or names something that is none, so it would not close exactly what it should
#     COS_REPLY_ERROR reason=open-asks-unreadable                             exit 3: the open asks could not be read, nothing is posted
#   Exactly one open ask and no -AskId: posted as before, unchanged. No open ask with an id (an ask in a bus file has none): posted as before, with the line COS_REPLY_ASKS open=0.
# -AskFixtureDir (the thread is read from <dir>\<Pr>.comments.json and <Pr>.reviews.json) and -AskListFile are test seams.
# -GhExe is a test seam (a .ps1 is run through pwsh -NoProfile -File). ASCII only, PowerShell 7.
param(
    [Parameter(Mandatory = $true)][int]$Pr,
    [Parameter(Mandatory = $true)][string]$BodyFile,
    [string]$Repo = 'SuperDimensionalSpaceFortress/MLV-App',
    [string]$ScanPath = (Join-Path $PSScriptRoot 'cos-open-ask-scan.ps1'),
    [string]$GhExe = 'gh',
    [int]$GhTimeoutSec = 120,
    [string[]]$AskId = @(),
    [string]$AskFixtureDir = '',
    [string]$AskListFile = '',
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

# ---------------------------------------------------------------- which ask (COS-READERS-ALL-ADVISORS-1 r2)
$ids = @($AskId | ForEach-Object { ([string]$_) -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne '' } | Select-Object -Unique)
$badIds = @($ids | Where-Object { $_ -cnotmatch '\A[1-9][0-9]{0,19}\z' })
if ($badIds.Count -gt 0) { Fail "COS_REPLY_REFUSED reason=bad-ask-id id=$(Ascii $badIds[0])" 2 }
# The scan's open asks of this PR; with -ReplyFile it also says which of them that text would close.
function Get-OpenAsksOfPr([string]$ReplyFile) {
    $a = @('-NoProfile', '-NonInteractive', '-File', $ScanPath, '-AsksOfPr', [string]$Pr, '-Repo', $Repo, '-ReplyFile', $ReplyFile)
    if ($AskFixtureDir) { $a += @('-FixtureDir', $AskFixtureDir) } elseif ($GhExe -ne 'gh') { $a += @('-GhExe', $GhExe) }
    if ($AskListFile) { $a += @('-AskListFile', $AskListFile) }
    $o = @(& pwsh @a 2>&1 | ForEach-Object { [string]$_ }); $code = $LASTEXITCODE
    $head = @($o | Where-Object { $_ -match "^ASKS_OF_PR pr=$Pr open=\d+$" })
    $rows = @($o | ForEach-Object { $m = [regex]::Match($_, "^OPEN_ASK pr=$Pr kind=(?:comment|review) id=(\d+) ask_utc=\S+ url=(https://\S+) closes=(yes|no)$"); if ($m.Success) { [pscustomobject]@{ id = $m.Groups[1].Value; url = $m.Groups[2].Value; closes = ($m.Groups[3].Value -ceq 'yes') } } })
    if ($code -ne 0 -or $head.Count -ne 1 -or $head[0] -cne "ASKS_OF_PR pr=$Pr open=$($rows.Count)") { return @{ err = "COS_REPLY_ERROR reason=open-asks-unreadable exit=$code detail=$(Ascii (($o -join ' ') -replace '\s+', ' ') 160)"; rows = @() } }
    return @{ err = ''; rows = $rows }
}
$now0 = Get-OpenAsksOfPr $BodyFile
if ($now0.err) { Fail $now0.err 3 }
$openRows = @($now0.rows)
$openIds = @($openRows | ForEach-Object { $_.id })
$postFile = $BodyFile; $tmpBody = ''
if ($ids.Count -eq 0) {
    if ($openRows.Count -gt 1) { Fail "COS_REPLY_REFUSED reason=ask-id-needed open=$($openIds -join ',')" 2 }
    if ($openRows.Count -eq 0) { Write-Output 'COS_REPLY_ASKS open=0' }
    elseif (-not $openRows[0].closes) { Fail "COS_REPLY_REFUSED reason=reply-closes-other-asks closes= want=$($openIds -join ',')" 2 }   # it links something that is not the ask: name the ask with -AskId
} else {
    foreach ($i in $ids) { if ($openIds -cnotcontains $i) { Fail "COS_REPLY_REFUSED reason=ask-not-open id=$i open=$($openIds -join ',')" 2 } }
    $links = @($openRows | Where-Object { $ids -ccontains $_.id } | ForEach-Object { $_.url })
    $tmpBody = Join-Path ([IO.Path]::GetTempPath()) "cos-reply-$Pr-$([guid]::NewGuid().ToString('N')).md"
    [IO.File]::WriteAllText($tmpBody, ($body.TrimEnd() + "`n`nAnswers: " + ($links -join ' ') + "`n"), [Text.UTF8Encoding]::new($false))
    $postFile = $tmpBody
}
function Remove-TmpBody { if ($tmpBody) { try { [IO.File]::Delete($tmpBody) } catch { } } }
if ($ids.Count -gt 0) {
    $after = Get-OpenAsksOfPr $postFile
    if ($after.err) { Remove-TmpBody; Fail $after.err 3 }
    $closes = @($after.rows | Where-Object { $_.closes } | ForEach-Object { $_.id } | Sort-Object); $want = @($ids | Sort-Object)
    if (($closes -join ',') -cne ($want -join ',')) { Remove-TmpBody; Fail "COS_REPLY_REFUSED reason=reply-closes-other-asks closes=$($closes -join ',') want=$($want -join ',')" 2 }
}

if ($WhatIf) { Remove-TmpBody; Write-Output "COS_REPLY_OK pr=$Pr (whatif)"; exit 0 }

# ---------------------------------------------------------------- post
$ghArgs = @('pr', 'comment', [string]$Pr, '--repo', $Repo, '--body-file', $postFile)
$exe = $GhExe
if ($GhExe -like '*.ps1') { $exe = 'pwsh'; $ghArgs = @('-NoProfile', '-File', $GhExe) + $ghArgs }
$psi = [Diagnostics.ProcessStartInfo]::new($exe)
foreach ($a in $ghArgs) { $psi.ArgumentList.Add($a) }
$psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false
$psi.StandardOutputEncoding = [Text.Encoding]::UTF8; $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
$proc = $null
try { $proc = [Diagnostics.Process]::Start($psi) } catch { Remove-TmpBody; Fail "COS_REPLY_ERROR reason=gh-not-started detail=$(Ascii ([string]$_.Exception.Message) 120)" 4 }
$so = $proc.StandardOutput.ReadToEndAsync(); $se = $proc.StandardError.ReadToEndAsync()
if (-not $proc.WaitForExit($GhTimeoutSec * 1000)) {
    try { $proc.Kill($true) } catch {}
    Remove-TmpBody
    Fail "COS_REPLY_ERROR reason=gh-timeout seconds=$GhTimeoutSec" 4
}
$proc.WaitForExit()
Remove-TmpBody
if ($proc.ExitCode -ne 0) { Fail "COS_REPLY_ERROR reason=gh-failed exit=$($proc.ExitCode) detail=$(Ascii (([string]$se.Result) -replace '\s+', ' ') 160)" 4 }
$url = @(([string]$so.Result) -split "\r?\n" | Where-Object { $_ -match '^https://\S+' } | Select-Object -Last 1)
$urlText = if ($url.Count -gt 0) { [string]$url[0] } else { 'unknown' }
Write-Output "COS_REPLY_POSTED pr=$Pr url=$urlText"
exit 0
