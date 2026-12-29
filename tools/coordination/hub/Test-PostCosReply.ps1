# Test-PostCosReply.ps1 - HUB-A0-ACK-PREFIX-1 r1: fixture tests for Post-CosReply.ps1. SYNTHETIC only: gh is replaced by stub-gh.ps1 (-GhExe), so nothing is ever posted to GitHub.
#   pwsh -NoProfile -File Test-PostCosReply.ps1 [-WrapperPath <Post-CosReply.ps1>] [-FixtureDir <dir>] [-StubGh <stub-gh.ps1>] [-ScanPath <cos-open-ask-scan.ps1>]
# Per case: (1) -WhatIf verdict, (2) the stubbed post path (a gh call iff the case is OK), (3) COS_REPLY_WARN iff expected,
# (4) the wrapper's COS_REPLY_CLASS line (scan_answer / scan_ask) equals what the REAL cos-open-ask-scan.ps1 does with the same text as an owner comment (two -FixtureDir scan runs).
# RED check: run with -WrapperPath <proof\stub-wrapper-always-posts.ps1>; cases c, d, f (and h, i) must fail there.
param(
    # COS-READERS-ALL-ADVISORS-1 r2: every default is beside this file (the run folder that held the first fixtures and the stub is gone; the tracked ones have the same names and shapes)
    [string]$WrapperPath = (Join-Path $PSScriptRoot 'Post-CosReply.ps1'),
    [string]$FixtureDir = (Join-Path $PSScriptRoot 'cos-reply-fixtures'),
    [string]$StubGh = (Join-Path $PSScriptRoot 'cos-reply-fixtures\stub-gh.ps1'),
    [string]$ScanPath = (Join-Path $PSScriptRoot 'cos-open-ask-scan.ps1'),
    [string]$Scratch = (Join-Path ([IO.Path]::GetTempPath()) 'post-cosreply-test')
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$utf8 = [Text.UTF8Encoding]::new($false)
if (-not (Test-Path -LiteralPath $Scratch)) { New-Item -ItemType Directory -Path $Scratch -Force | Out-Null }
$ansDir = Join-Path $Scratch 'scan-answer'; $askDir = Join-Path $Scratch 'scan-ask'
foreach ($d in @($ansDir, $askDir)) { if (-not (Test-Path -LiteralPath $d)) { New-Item -ItemType Directory -Path $d -Force | Out-Null } }

# r2: the helper reads the PR's open asks before it posts; here each thread is empty (no ask with an id), so every verdict below stays what the text alone makes it
$threadDir = Join-Path $Scratch 'threads'; New-Item -ItemType Directory -Path $threadDir -Force | Out-Null
foreach ($tn in 101..112) { [IO.File]::WriteAllText((Join-Path $threadDir "$tn.comments.json"), '[]', $utf8) }

$script:pass = 0; $script:fail = 0
function Check([string]$Name, [bool]$Ok, [string]$Detail = '') {
    if ($Ok) { $script:pass++; Write-Output "PASS $Name" } else { $script:fail++; Write-Output "FAIL $Name :: $Detail" }
}

# id, fixture file, expected verdict, expect COS_REPLY_WARN, pr
$cases = @(
    @{ id = 'a'; file = 'a-ack-plan.txt';                  verdict = 'OK';      warn = $false; pr = 101 },
    @{ id = 'b'; file = 'b-distinguish.txt';               verdict = 'OK';      warn = $false; pr = 102 },
    @{ id = 'c'; file = 'c-ack-paren-696-shape.txt';       verdict = 'REFUSED'; warn = $false; pr = 103 },
    @{ id = 'd'; file = 'd-bold-prose-704-shape.txt';      verdict = 'REFUSED'; warn = $false; pr = 104 },
    @{ id = 'e'; file = 'e-leading-blank-lines.txt';       verdict = 'OK';      warn = $false; pr = 105 },
    @{ id = 'f'; file = 'f-bold-ack.txt';                  verdict = 'REFUSED'; warn = $false; pr = 106 },
    @{ id = 'g'; file = 'g-ack-with-both-words-line.txt';  verdict = 'OK';      warn = $true;  pr = 107 },
    @{ id = 'h'; file = 'h-lowercase-ack.txt';             verdict = 'REFUSED'; warn = $false; pr = 108 },
    @{ id = 'i'; file = 'i-indented-ack.txt';              verdict = 'REFUSED'; warn = $false; pr = 109 }
)

# ---------------------------------------------------------------- the real scanner's verdicts, one run per mode
# answer mode: an OPEN PR with an ACK-required ask at 00:00Z and the fixture text as an owner comment at 01:00Z -> ANSWERED iff the scan reads the text as an answer.
# ask mode:    an OPEN PR with a green header and no ask text, the fixture text as the only owner comment -> UNANSWERED (ask_src=comment) iff the scan reads the text as an ask.
foreach ($c in $cases) {
    $text = [IO.File]::ReadAllText((Join-Path $FixtureDir $c.file), [Text.Encoding]::UTF8)
    # one comment object + -AsArray = a flat one-element array (wrapping it in @() as well nests the array twice, and the scan then reads the row as comments-unparsable)
    $cm = ConvertTo-Json -InputObject ([ordered]@{ id = 1; user = [ordered]@{ login = 'layibabalola' }; created_at = '2026-10-27T01:00:00Z'; body = $text }) -AsArray -Depth 5
    $hdr = "schema: cos-feedback/v1`nproject: mlv-app`npr: $($c.pr)`nhead: 0123456789abcdef0123456789abcdef01234567`nreviewed_utc: 2026-10-27T00:00:00Z`nevent: review`n"
    [IO.File]::WriteAllText((Join-Path $ansDir "pr-$($c.pr).md"), ($hdr + "verdict: not-merge-ready`n`nCoS review. ACK required.`n"), $utf8)
    [IO.File]::WriteAllText((Join-Path $askDir "pr-$($c.pr).md"), ($hdr + "verdict: merge-when-ci-green`n`nLooks good.`n"), $utf8)
    foreach ($d in @($ansDir, $askDir)) {
        [IO.File]::WriteAllText((Join-Path $d "$($c.pr).state.txt"), "OPEN`n", $utf8)
        [IO.File]::WriteAllText((Join-Path $d "$($c.pr).comments.json"), $cm, $utf8)
    }
}
function Run-Scan([string]$Dir, [string]$Tag) {
    $of = Join-Path $Scratch "scan-$Tag.out.md"
    $o = & pwsh -NoProfile -File $ScanPath -FixtureDir $Dir -OutFile $of 2>&1
    return @($o | ForEach-Object { [string]$_ })
}
$ansRows = Run-Scan $ansDir 'answer'
$askRows = Run-Scan $askDir 'ask'
Check 'scan.answer-mode ran' (@($ansRows | Where-Object { $_ -match '^COS_OPEN_ASKS ' }).Count -eq 1) ($ansRows -join ' | ')
Check 'scan.ask-mode ran' (@($askRows | Where-Object { $_ -match '^COS_OPEN_ASKS ' }).Count -eq 1) ($askRows -join ' | ')

foreach ($c in $cases) {
    $id = $c.id; $body = Join-Path $FixtureDir $c.file
    $scanAns = [bool]@($ansRows | Where-Object { $_ -match "^ANSWERED pr=$($c.pr) " }).Count
    $scanAsk = [bool]@($askRows | Where-Object { $_ -match "^UNANSWERED pr=$($c.pr) .*ask_src=comment" }).Count

    # (1) -WhatIf: verdict token, exit code, no gh call
    $log = Join-Path $Scratch "stub-$id.log"; [IO.File]::WriteAllText($log, '', $utf8)
    $env:STUB_GH_LOG = $log
    $wi = @(& pwsh -NoProfile -File $WrapperPath -Pr $c.pr -BodyFile $body -GhExe $StubGh -AskFixtureDir $threadDir -WhatIf 2>&1 | ForEach-Object { [string]$_ }); $wiExit = $LASTEXITCODE
    $wiText = $wi -join "`n"
    if ($c.verdict -eq 'OK') {
        Check "$id.whatif-ok" ($wiExit -eq 0 -and $wiText -match "(?m)^COS_REPLY_OK pr=$($c.pr) \(whatif\)") "exit=$wiExit out=$wiText"
    } else {
        Check "$id.whatif-refused" ($wiExit -eq 2 -and $wiText -match '(?m)^COS_REPLY_REFUSED reason=') "exit=$wiExit out=$wiText"
    }
    Check "$id.whatif-no-gh-call" ((Get-Content -LiteralPath $log -Raw) -eq $null -or (Get-Content -LiteralPath $log -Raw).Trim() -eq '') 'the stub gh ran under -WhatIf'

    # (2) the real path with the stub gh: a gh call iff the case is OK
    [IO.File]::WriteAllText($log, '', $utf8)
    $po = @(& pwsh -NoProfile -File $WrapperPath -Pr $c.pr -BodyFile $body -GhExe $StubGh -AskFixtureDir $threadDir 2>&1 | ForEach-Object { [string]$_ }); $poExit = $LASTEXITCODE
    $poText = $po -join "`n"
    $calls = @(Get-Content -LiteralPath $log | Where-Object { $_ -and $_.Trim() })
    if ($c.verdict -eq 'OK') {
        Check "$id.post-ok" ($poExit -eq 0 -and $poText -match "(?m)^COS_REPLY_POSTED pr=$($c.pr) url=https://" -and $calls.Count -eq 1 -and $calls[0] -match "^pr comment $($c.pr) --repo \S+ --body-file ") "exit=$poExit calls=$($calls.Count) out=$poText"
    } else {
        Check "$id.post-refused-posts-nothing" ($poExit -eq 2 -and $calls.Count -eq 0 -and $poText -match '(?m)^COS_REPLY_REFUSED reason=') "exit=$poExit calls=$($calls.Count) out=$poText"
    }

    # (3) the warn line
    $hasWarn = ($poText -match '(?m)^COS_REPLY_WARN ')
    Check "$id.warn=$($c.warn)" ($hasWarn -eq $c.warn) "warn line present=$hasWarn"

    # (4) the wrapper's class line equals the real scanner's verdicts
    $cl = [regex]::Match($wiText, '(?m)^COS_REPLY_CLASS scan_answer=(True|False) scan_ask=(True|False)')
    if ($cl.Success) {
        Check "$id.class-parity-answer (scan=$scanAns)" (([bool]::Parse($cl.Groups[1].Value)) -eq $scanAns) "wrapper=$($cl.Groups[1].Value) scan=$scanAns"
        Check "$id.class-parity-ask (scan=$scanAsk)" (([bool]::Parse($cl.Groups[2].Value)) -eq $scanAsk) "wrapper=$($cl.Groups[2].Value) scan=$scanAsk"
    } else {
        Check "$id.class-line-present" $false "no COS_REPLY_CLASS line: $wiText"
    }
}

# ---------------------------------------------------------------- failure paths that must not post
$log = Join-Path $Scratch 'stub-edge.log'; [IO.File]::WriteAllText($log, '', $utf8); $env:STUB_GH_LOG = $log
$mx = @(& pwsh -NoProfile -File $WrapperPath -Pr 110 -BodyFile (Join-Path $Scratch 'no-such-body.txt') -GhExe $StubGh 2>&1 | ForEach-Object { [string]$_ }); $mxExit = $LASTEXITCODE
Check 'edge.missing-body-file-exit3-no-post' ($mxExit -eq 3 -and ((Get-Content -LiteralPath $log -Raw) -eq $null -or (Get-Content -LiteralPath $log -Raw).Trim() -eq '')) "exit=$mxExit out=$($mx -join ' | ')"
$emptyBody = Join-Path $Scratch 'empty-body.txt'; [IO.File]::WriteAllText($emptyBody, "`n  `n", $utf8)
$me = @(& pwsh -NoProfile -File $WrapperPath -Pr 111 -BodyFile $emptyBody -GhExe $StubGh 2>&1 | ForEach-Object { [string]$_ }); $meExit = $LASTEXITCODE
Check 'edge.blank-body-refused' ($meExit -eq 2 -and ($me -join "`n") -match '(?m)^COS_REPLY_REFUSED reason=empty-body') "exit=$meExit out=$($me -join ' | ')"
$mn = @(& pwsh -NoProfile -File $WrapperPath -Pr 112 -BodyFile (Join-Path $FixtureDir $cases[0].file) -ScanPath (Join-Path $Scratch 'no-such-scan.ps1') -GhExe $StubGh 2>&1 | ForEach-Object { [string]$_ }); $mnExit = $LASTEXITCODE
Check 'edge.classifier-unavailable-fails-closed-no-post' ($mnExit -eq 3 -and ((Get-Content -LiteralPath $log -Raw) -eq $null -or (Get-Content -LiteralPath $log -Raw).Trim() -eq '')) "exit=$mnExit out=$($mn -join ' | ')"

Remove-Item Env:\STUB_GH_LOG -ErrorAction SilentlyContinue
Write-Output "POST_COS_REPLY_TEST total=$($script:pass + $script:fail) pass=$($script:pass) fail=$($script:fail) wrapper=$WrapperPath"
if ($script:fail -gt 0) { exit 1 }
exit 0
