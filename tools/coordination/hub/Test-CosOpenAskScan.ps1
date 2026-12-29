# Test-CosOpenAskScan.ps1 - fixture-driven tests for cos-open-ask-scan.ps1 (COS-OPEN-ASK-SCAN-1). SYNTHETIC fixtures only:
# nothing here reads the doctrine bus. Prints one PASS/FAIL line per assertion and a final `TESTS passed=<n> failed=<n>`; exit 0 only
# when every assertion held (and the script exists: an absent script is RED, not a skip).
#   pwsh -NoProfile -File Test-CosOpenAskScan.ps1 [-ScriptPath <path>]   (RED proof: point -ScriptPath at a path that does not exist)
param(
    [Alias('Script')]
    [string]$ScriptPath = (Join-Path $PSScriptRoot 'cos-open-ask-scan.ps1'),
    [string]$WorkRoot = (Join-Path ([IO.Path]::GetTempPath()) ("cos-scan-test-" + [guid]::NewGuid().ToString('N').Substring(0, 8)))
)
$ErrorActionPreference = 'Continue'
$pass = 0; $fail = 0
function Check([string]$Name, [bool]$Ok, [string]$Detail = '') {
    if ($Ok) { $script:pass++; Write-Output "PASS $Name" } else { $script:fail++; Write-Output "FAIL $Name :: $Detail" }
}
# CheckRed: a row that only the r2 scanner passes (MERGE-GATE-TIP-LEGS-1 r2). Run with -ScriptPath <the r1 scanner backup> to see them fail: `RED_ROWS failed` must then equal `total`.
$redTotal = 0; $redFail = 0
function CheckRed([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:redTotal++
    if ($Ok) { $script:pass++; Write-Output "PASS [RED] $Name" } else { $script:fail++; $script:redFail++; Write-Output "FAIL [RED] $Name :: $Detail" }
}
# CheckR3: a row that only the r3 scanner passes (MERGE-GATE-TIP-LEGS-1 r3). Run with -ScriptPath <backup-pre-r3\cos-open-ask-scan.ps1> to see them fail: `R3_ROWS failed` must then equal `total`.
$r3Total = 0; $r3Fail = 0
function CheckR3([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:r3Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [R3] $Name" } else { $script:fail++; $script:r3Fail++; Write-Output "FAIL [R3] $Name :: $Detail" }
}
# CheckR1 (COS-SCAN-LATEST-ASK-1 r1): a row that only the r1 scanner passes. Run with -ScriptPath <backup-pre-r1 copy> to see them fail: `R1_ROWS failed` must then equal `total`.
# -Shape a|b|c|d groups the rows of one defect shape; the final `SHAPES green=<n>/4` counts shapes whose every row passed.
$r1Total = 0; $r1Fail = 0; $shapeRows = @{ a = 0; b = 0; c = 0; d = 0 }; $shapeFail = @{ a = 0; b = 0; c = 0; d = 0 }
function CheckR1([string]$Name, [bool]$Ok, [string]$Detail = '', [string]$Shape = '') {
    $script:r1Total++
    if ($Shape) { $script:shapeRows[$Shape]++ }
    if ($Ok) { $script:pass++; Write-Output "PASS [R1] $Name" } else { $script:fail++; $script:r1Fail++; if ($Shape) { $script:shapeFail[$Shape]++ }; Write-Output "FAIL [R1] $Name :: $Detail" }
}
# CheckU1 (COS-SCAN-UNDATED-ASK-1 r1b): a row that only the scanner with the bus-commit-latest candidate passes. Run with -ScriptPath <backup\cos-open-ask-scan.ps1> to see them fail: `U1_ROWS failed` must then equal the rows that assert the new behaviour.
$u1Total = 0; $u1Fail = 0
function CheckU1([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:u1Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [U1] $Name" } else { $script:fail++; $script:u1Fail++; Write-Output "FAIL [U1] $Name :: $Detail" }
}
# CheckV1 (COS-SCAN-EDITED-COMMENT-ASK-1 r1): a row that only the scanner dating comment asks by updated_at passes. Run with -ScriptPath <backup\cos-open-ask-scan.ps1> to see them fail: `V1_ROWS failed` must then equal `total`.
$v1Total = 0; $v1Fail = 0
function CheckV1([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:v1Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [V1] $Name" } else { $script:fail++; $script:v1Fail++; Write-Output "FAIL [V1] $Name :: $Detail" }
}
$Script = $ScriptPath
if (-not (Test-Path -LiteralPath $Script)) {
    # RED: every case below needs the script, so each one is reported as a failed assertion instead of a harness error.
    Write-Output "FAIL script-present :: $Script does not exist"
    foreach ($case in @('unanswered-not-merge-ready', 'answered-by-ACK', 'ack-before-reviewed', 'distinguish-answers', 'green-no-ask',
            'green-with-ask-sentence', 'closed-pr-skip', 'unparsable-header-unknown')) {
        Write-Output "FAIL $case :: scan did not run (script absent)"
    }
    Write-Output 'TESTS passed=0 failed=9'
    exit 1
}
# Every fixture lives under $WorkRoot (a fresh folder in the temp directory). A sandbox that cannot create it used to turn ~40 rows into confusing failures (sol saw 8/43 in a read-only sandbox):
# say so once, clearly, and fail instead.
try { New-Item -ItemType Directory -Path $WorkRoot -Force -ErrorAction Stop | Out-Null } catch { }
if (-not (Test-Path -LiteralPath $WorkRoot -PathType Container)) {
    Write-Output "FAIL fixture-folder-writable :: cannot create the fixture folder $WorkRoot (temp directory $([IO.Path]::GetTempPath()) is read-only here); no case can run. Run this script in a normal shell, or pass -WorkRoot <a writable folder>."
    Write-Output 'TESTS passed=0 failed=1'
    exit 1
}
$utf8 = [Text.UTF8Encoding]::new($false)
$repo = 'SuperDimensionalSpaceFortress/MLV-App'
$reviewed = '2026-10-15T08:12:00Z'

function Feedback([int]$Pr, [string]$Verdict, [string]$Body = "Review body.`n", [string]$Reviewed = $reviewed, [switch]$BadHeader) {
    $rv = if ($BadHeader) { 'sometime yesterday' } else { $Reviewed }
    return "schema: cos-feedback.v1`nproject: mlv-app`nrepo: $repo`npr: $Pr`nhead: 0123456789abcdef0123456789abcdef01234567`nreviewed_utc: $rv`nevent: pr-updated`nverdict: $Verdict`n`n# CoS feedback for PR $Pr`n`n$Body"
}
function Comment([long]$Id,[string]$Created, [string]$Body, [string]$Login = 'layibabalola') {
    return [ordered]@{ id = $Id; user = [ordered]@{ login = $Login }; created_at = $Created; body = $Body }
}
# Builds a fixture dir with one PR and runs the scanner; returns @{ exit; lines; text; outFile }
function Run-Case([string]$Name, [int]$Pr, [string]$Feedback, $Comments, [string]$State = 'OPEN', [switch]$NoPrData) {
    $dir = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $dir "pr-$Pr.md"), $Feedback, $utf8)
    if (-not $NoPrData) {
        [IO.File]::WriteAllText((Join-Path $dir "$Pr.state.txt"), $State, $utf8)
        [IO.File]::WriteAllText((Join-Path $dir "$Pr.comments.json"), (ConvertTo-Json -InputObject @($Comments) -Depth 6), $utf8)
    }
    return Run-Scan -Dir $dir -Name $Name
}
function Run-Scan([string]$Dir, [string]$Name, [string[]]$Extra = @()) {
    $of = Join-Path $WorkRoot "$Name.out.md"
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -FixtureDir $Dir -OutFile $of -Repo $repo @Extra 2>&1
    $code = $LASTEXITCODE
    return @{ exit = $code; lines = @($lines | ForEach-Object { "$_" }); text = (@($lines) -join "`n"); outFile = $of }
}
function Has([hashtable]$R, [string]$Pattern) { return [bool]($R.lines | Where-Object { $_ -match $Pattern }) }

# 1. unanswered not-merge-ready
$r = Run-Case 'c1-unanswered' 101 (Feedback 101 'not-merge-ready') @()
Check 'unanswered-not-merge-ready: line' (Has $r '^UNANSWERED pr=101 head=01234567 ask_utc=2026-10-15T08:12:00Z deadline=2026-10-16T08:12:00Z verdict=not-merge-ready( ask_src=header)?$') $r.text
Check 'unanswered-not-merge-ready: exit 10' ($r.exit -eq 10) "exit=$($r.exit)"
Check 'unanswered-not-merge-ready: final counts' (Has $r '^COS_OPEN_ASKS unanswered=1 answered=0 skipped=0 unknown=0$') $r.text

# 2. answered by ACK after reviewed_utc
$r = Run-Case 'c2-answered' 102 (Feedback 102 'not-merge-ready') @((Comment 9001 '2026-10-15T09:45:16Z' 'ACK: plan is the parity fix in r2, ETA 2026-10-16'))
Check 'answered-by-ACK: line' (Has $r '^ANSWERED pr=102 by=9001 2026-10-15T09:45:16Z author=layibabalola kind=ACK( ask_src=header)?$') $r.text
Check 'answered-by-ACK: exit 0' ($r.exit -eq 0) "exit=$($r.exit)"

# 3. ACK posted BEFORE reviewed_utc does not count
$r = Run-Case 'c3-ack-before' 103 (Feedback 103 'not-merge-ready') @((Comment 9002 '2026-10-15T08:11:59Z' 'ACK: plan'))
Check 'ack-before-reviewed: still UNANSWERED' (Has $r '^UNANSWERED pr=103 ') $r.text
Check 'ack-before-reviewed: exit 10' ($r.exit -eq 10) "exit=$($r.exit)"

# 4. DISTINGUISH answers
$r = Run-Case 'c4-distinguish' 104 (Feedback 104 'not-merge-ready') @((Comment 9003 '2026-10-15T10:00:00Z' "  `nDISTINGUISH: the ask targets a different head"))
Check 'distinguish-answers: line' (Has $r '^ANSWERED pr=104 by=9003 .* kind=DISTINGUISH( ask_src=header)?$') $r.text
Check 'distinguish-answers: exit 0' ($r.exit -eq 0) "exit=$($r.exit)"

# 5. merge-when-ci-green with no ask text = no ask (and no gh/comment data is needed)
$r = Run-Case 'c5-noask' 105 (Feedback 105 'merge-when-ci-green' "Looks good. Nothing further.`n") @() -NoPrData
Check 'green-no-ask: NOASK line' (Has $r '^NOASK pr=105 verdict=merge-when-ci-green$') $r.text
Check 'green-no-ask: exit 0' ($r.exit -eq 0) "exit=$($r.exit)"

# 6. merge-when-ci-green WITH an ACK-request sentence = ask (both observed wordings)
$r = Run-Case 'c6-green-with-ask' 106 (Feedback 106 'merge-when-ci-green' "Factory: please reply on this PR thread within 24h, starting with ACK: <plan or ETA> or DISTINGUISH: <reason>.`n") @()
Check 'green-with-ask-sentence: UNANSWERED' (Has $r '^UNANSWERED pr=106 .* verdict=merge-when-ci-green( ask_src=header)?$') $r.text
Check 'green-with-ask-sentence: exit 10' ($r.exit -eq 10) "exit=$($r.exit)"
$r = Run-Case 'c6b-green-bold' 116 (Feedback 116 'merge-when-ci-green' "**ACK required** before enqueue.`n") @()
Check 'green-with-bold-ACK-required: UNANSWERED' (Has $r '^UNANSWERED pr=116 ') $r.text
$r = Run-Case 'c6c-green-both-words' 117 (Feedback 117 'merge-when-ci-green' "Answer with ack or distinguish within a day.`n") @()
Check 'green-line-with-ACK-and-DISTINGUISH: UNANSWERED' (Has $r '^UNANSWERED pr=117 ') $r.text
$r = Run-Case 'c6d-green-word-boundary' 118 (Feedback 118 'merge-when-ci-green' "Rebuild the package and track the callback.`n") @() -NoPrData
Check 'substring-ack-in-other-words: NOASK' (Has $r '^NOASK pr=118 ') $r.text

# 7. closed / merged PR carrying an ask is scanned like an open one (MERGE-GATE-TIP-LEGS-1: it used to be SKIP, which hid post-merge asks)
$r = Run-Case 'c7-closed' 107 (Feedback 107 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @() 'CLOSED'
Check 'closed-pr unanswered: UNANSWERED row with its own state= field' (Has $r '^UNANSWERED pr=107 head=01234567 ask_utc=2026-10-15T08:12:00Z deadline=2026-10-16T08:12:00Z verdict=not-merge-ready state=CLOSED( ask_src=header)?$') $r.text
Check 'closed-pr unanswered: never a SKIP row' (-not (Has $r '^SKIP ')) $r.text
Check 'closed-pr unanswered: exit 10' ($r.exit -eq 10) "exit=$($r.exit)"
$r = Run-Case 'c7b-merged' 119 (Feedback 119 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @() 'MERGED'
Check 'merged-pr unanswered: UNANSWERED row with state=MERGED' (Has $r '^UNANSWERED pr=119 .* verdict=not-merge-ready state=MERGED( ask_src=header)?$') $r.text
Check 'merged-pr unanswered: exit 10 and counted as unanswered, not skipped' ($r.exit -eq 10 -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=0 skipped=0 unknown=0$')) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'c7c-merged-answered' 121 (Feedback 121 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @((Comment 9101 '2026-10-15T09:45:16Z' 'ACK: post-merge plan, fix card filed')) 'MERGED'
Check 'merged-pr answered: ANSWERED row with state=MERGED' (Has $r '^ANSWERED pr=121 by=9101 2026-10-15T09:45:16Z author=layibabalola kind=ACK state=MERGED( ask_src=header)?$') $r.text
Check 'merged-pr answered: exit 0' ($r.exit -eq 0) "exit=$($r.exit)"
$r = Run-Case 'c7d-merged-ack-before' 122 (Feedback 122 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @((Comment 9102 '2026-10-15T08:11:59Z' 'ACK: plan')) 'MERGED'
Check 'merged-pr ACK before reviewed_utc: still UNANSWERED' (Has $r '^UNANSWERED pr=122 .* state=MERGED( ask_src=header)?$') $r.text
$r = Run-Case 'c7e-closed-noask' 123 (Feedback 123 'merge-when-ci-green' "Fine.`n") @() 'CLOSED' -NoPrData
Check 'closed-pr with no ask: NOASK (no state read needed)' (Has $r '^NOASK pr=123 verdict=merge-when-ci-green$') $r.text
$r = Run-Case 'c7f-open-row-shape' 124 (Feedback 124 'not-merge-ready') @((Comment 9103 '2026-10-15T09:45:16Z' 'DISTINGUISH: different head')) 'OPEN'
Check 'open-pr rows carry no state= field (OPEN row shape unchanged)' ((Has $r '^ANSWERED pr=124 by=9103 2026-10-15T09:45:16Z author=layibabalola kind=DISTINGUISH( ask_src=header)?$') -and -not (Has $r 'state=')) $r.text
$r = Run-Case 'c7g-weird-state' 125 (Feedback 125 'not-merge-ready') @() 'DRAFT'
Check 'unrecognised PR state: UNKNOWN, exit 20' ((Has $r '^UNKNOWN pr=125 reason=pr-state-unrecognised state=DRAFT$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"

# 7b. MERGE-GATE-TIP-LEGS-1 r2: on a CLOSED / MERGED PR the verdict alone is not an ask; only an explicit ACK request is
$r = Run-Case 'r2a-closed-verdict-only' 130 (Feedback 130 'not-merge-ready') @() 'CLOSED'
CheckRed 'closed-pr, verdict not-merge-ready, no ACK request in the text: NOASK row with its state, exit 0' ((Has $r '^NOASK pr=130 verdict=not-merge-ready state=CLOSED$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'r2b-merged-verdict-merged' 131 (Feedback 131 'merged' "Merged at 17:51Z.`n") @() 'MERGED'
CheckRed 'merged-pr, verdict "merged": NOASK (the 14:28Z false positives on #423 #425)' ((Has $r '^NOASK pr=131 verdict=merged state=MERGED$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'r2c-merged-merge-ready' 132 (Feedback 132 'merge-ready') @() 'MERGED'
CheckRed 'merged-pr, verdict "merge-ready": NOASK (#439 #440)' (Has $r '^NOASK pr=132 verdict=merge-ready state=MERGED$') $r.text
$r = Run-Case 'r2c2-closed-info' 133 (Feedback 133 'info') @() 'CLOSED'
CheckRed 'closed-pr, verdict "info": NOASK (#445)' (Has $r '^NOASK pr=133 verdict=info state=CLOSED$') $r.text
$r = Run-Case 'r2d-merged-loose-only' 134 (Feedback 134 'merge-when-ci-green' "Answer with ack or distinguish within a day.`n") @() 'MERGED'
CheckRed 'merged-pr: a line holding ACK and DISTINGUISH but no explicit ACK request is NOASK (on an OPEN PR it still asks: row c6c)' (Has $r '^NOASK pr=134 verdict=merge-when-ci-green state=MERGED$') $r.text
$r = Run-Case 'r2e-merged-explicit-info' 135 (Feedback 135 'info' "Please note: ACK required before the next merge.`n") @() 'MERGED'
Check 'merged-pr with verdict info BUT an explicit ACK request in the text: still UNANSWERED' ((Has $r '^UNANSWERED pr=135 .* verdict=info state=MERGED( ask_src=header)?$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'r2f-open-placeholder' 136 (Feedback 136 'merge-when-ci-green' "Factory ask: Reply ACK: <owner-decision link or revert plan>.`n") @()
CheckRed 'ACK: <any placeholder> is an explicit ask, not only "ACK: <plan" (the #409 wording)' (Has $r '^UNANSWERED pr=136 ') $r.text
$r = Run-Case 'r2g-prose-colon' 137 (Feedback 137 'merge-when-ci-green' "An ACK: line was posted earlier by the hub.`n") @() -NoPrData
Check 'prose "ACK: line" with no placeholder is no ask' (Has $r '^NOASK pr=137 ') $r.text

# 7c. MERGE-GATE-TIP-LEGS-1 r2 (fable r1 MG-09): a bus file with no reviewed_utc takes its bus commit time as the ask time
function Run-Dir([string]$Name, [hashtable]$Files) {
    $dir = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    foreach ($k in $Files.Keys) { [IO.File]::WriteAllText((Join-Path $dir $k), [string]$Files[$k], $utf8) }
    return Run-Scan -Dir $dir -Name $Name
}
$noWhen = { param([int]$N) (Feedback $N 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") -replace '(?m)^reviewed_utc: .*\r?\n', '' }
$r = Run-Dir 'r2h-no-reviewed-utc' @{ 'pr-140.md' = (& $noWhen 140); '140.state.txt' = 'OPEN'; '140.comments.json' = '[]'; '140.committed.txt' = '2026-10-14T12:00:00Z' }
CheckRed 'no reviewed_utc, bus commit time known: UNANSWERED with ask_utc = the commit time and ask_src=bus-commit' ((Has $r '^UNANSWERED pr=140 head=01234567 ask_utc=2026-10-14T12:00:00Z deadline=2026-10-15T12:00:00Z verdict=not-merge-ready ask_src=bus-commit$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Dir 'r2i-no-reviewed-utc-answered' @{ 'pr-141.md' = (& $noWhen 141); '141.state.txt' = 'OPEN'; '141.committed.txt' = '2026-10-14T12:00:00Z'
    '141.comments.json' = (ConvertTo-Json -InputObject @((Comment 9201 '2026-10-14T13:00:00Z' 'ACK: plan')) -Depth 6) }
CheckRed 'no reviewed_utc: an ACK after the bus commit time answers it' ((Has $r '^ANSWERED pr=141 by=9201 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Dir 'r2j-no-reviewed-utc-early-ack' @{ 'pr-142.md' = (& $noWhen 142); '142.state.txt' = 'OPEN'; '142.committed.txt' = '2026-10-14T12:00:00Z'
    '142.comments.json' = (ConvertTo-Json -InputObject @((Comment 9202 '2026-10-14T11:00:00Z' 'ACK: plan')) -Depth 6) }
CheckRed 'no reviewed_utc: an ACK BEFORE the bus commit time does not answer it' (Has $r '^UNANSWERED pr=142 .* ask_src=bus-commit$') $r.text
$r = Run-Dir 'r2k-no-reviewed-utc-no-commit' @{ 'pr-143.md' = (& $noWhen 143); '143.state.txt' = 'OPEN'; '143.comments.json' = '[]' }
Check 'no reviewed_utc and no commit time: still UNKNOWN header-missing-reviewed_utc (r3: with header_pr=143), exit 20 (unknown is never none)' ((Has $r '^UNKNOWN pr=143 reason=header-missing-reviewed_utc header_pr=143$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = Run-Dir 'r2l-bad-reviewed-utc-with-commit' @{ 'pr-144.md' = (Feedback 144 'not-merge-ready' -BadHeader); '144.state.txt' = 'OPEN'; '144.comments.json' = '[]'; '144.committed.txt' = '2026-10-14T12:00:00Z' }
Check 'a PRESENT but unparsable reviewed_utc stays UNKNOWN (r3: with header_pr=144) even when a commit time exists' ((Has $r '^UNKNOWN pr=144 reason=header-unparsable-reviewed_utc header_pr=144$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"

# 7d. MERGE-GATE-TIP-LEGS-1 r2: the eleven bus files the hub ledger listed as UNANSWERED at 14:28:29Z (verbatim copies from the bus, cos-scan-fixtures-bus\; states as on GitHub that day).
# Eight carry no ACK request in their text and are false positives; #409 and #428 carry a real ask, #446 quotes the rule 'CoS asks for ACK: <plan or ETA>' (a text match the heuristic cannot tell from an ask).
$busFx = Join-Path $PSScriptRoot 'cos-scan-fixtures-bus'
$fpDir = Join-Path $WorkRoot 'r2-bus-fixtures'
New-Item -ItemType Directory -Path $fpDir -Force | Out-Null
$fpState = [ordered]@{ 205 = 'CLOSED'; 206 = 'CLOSED'; 409 = 'MERGED'; 413 = 'CLOSED'; 423 = 'MERGED'; 425 = 'MERGED'; 428 = 'MERGED'; 439 = 'MERGED'; 440 = 'MERGED'; 445 = 'CLOSED'; 446 = 'MERGED' }
# an [ordered] table indexes an integer key by POSITION, so rebuild it as a plain hashtable keyed by the PR number
$fpTmp = $fpState; $fpState = @{}; foreach ($ent in $fpTmp.GetEnumerator()) { $fpState[[int]$ent.Key] = $ent.Value }
$fpHave = $true
foreach ($n in @($fpState.Keys | Sort-Object)) {
    $src = Join-Path $busFx "pr-$n.md"
    if (-not (Test-Path -LiteralPath $src)) { $fpHave = $false; Check "bus fixture pr-$n.md present" $false "$src missing"; continue }
    Copy-Item -LiteralPath $src -Destination (Join-Path $fpDir "pr-$n.md") -Force
    [IO.File]::WriteAllText((Join-Path $fpDir "$n.state.txt"), $fpState[$n], $utf8)
    [IO.File]::WriteAllText((Join-Path $fpDir "$n.comments.json"), '[]', $utf8)
}
if ($fpHave) {
    $r = Run-Scan -Dir $fpDir -Name 'r2-bus'
    foreach ($n in 205, 206, 413, 423, 425, 439, 440, 445) {
        CheckRed "bus pr-$n ($($fpState[$n])): no ACK request in its text, so NOASK (was a false UNANSWERED)" (Has $r "^NOASK pr=$n verdict=\S+ state=$($fpState[$n])$") $r.text
    }
    foreach ($n in 409, 428, 446) {
        Check "bus pr-$n ($($fpState[$n])): its text carries an ACK request, so it stays UNANSWERED with state=$($fpState[$n])" (Has $r "^UNANSWERED pr=$n .* state=$($fpState[$n])( ask_src=header)?$") $r.text
    }
    CheckRed 'bus fixtures: exactly the three rows with an ACK request remain (unanswered=3), nothing UNKNOWN, exit 10' (($r.exit -eq 10) -and (Has $r '^COS_OPEN_ASKS unanswered=3 answered=0 skipped=0 unknown=0$')) "exit=$($r.exit) $($r.text)"
}

# 8. unparsable header = UNKNOWN, exit 20
$r = Run-Case 'c8-badheader' 108 (Feedback 108 'not-merge-ready' -BadHeader) @() -NoPrData
Check 'unparsable-header: UNKNOWN line (r3: carries header_pr=108)' (Has $r '^UNKNOWN pr=108 reason=header-unparsable-reviewed_utc header_pr=108$') $r.text
Check 'unparsable-header: exit 20' ($r.exit -eq 20) "exit=$($r.exit)"
Check 'unparsable-header: final unknown=1' (Has $r 'unknown=1$') $r.text
$r = Run-Case 'c8b-noheader' 120 "Just prose, no header at all.`n" @() -NoPrData
Check 'no-header: exit 20' ($r.exit -eq 20) "exit=$($r.exit)"

# 9. edge cases
$r = Run-Case 'c9-at-boundary' 109 (Feedback 109 'not-merge-ready') @((Comment 9004 $reviewed 'ACK: plan'))
Check 'comment-at-exact-reviewed_utc: does NOT count any more (sol gate key r8 SG-09: an ACK must be strictly newer than the ask, for every ask source)' (Has $r '^UNANSWERED pr=109 ') $r.text
$r = Run-Case 'c9b-one-second-after' 110 (Feedback 110 'not-merge-ready') @((Comment 9005 '2026-10-15T08:12:01Z' 'ACK: plan'))   # $reviewed + 1 s
Check 'comment one second after reviewed_utc: counts (SG-09 boundary, the strict side)' (Has $r '^ANSWERED pr=110 by=9005 ') $r.text
$r = Run-Case 'c9b-mid-sentence' 110 (Feedback 110 'not-merge-ready') @((Comment 9005 '2026-10-15T09:00:00Z' 'I will send an ACK: later'))
Check 'ACK-not-at-start-of-body: does not count' (Has $r '^UNANSWERED pr=110 ') $r.text
$r = Run-Case 'c9c-other-author' 111 (Feedback 111 'not-merge-ready') @((Comment 9006 '2026-10-15T09:00:00Z' 'ACK: plan' 'someone-else'))
Check 'r3 CONTROL (was "any-author-accepted-and-recorded" in r2): an ACK: from another account does NOT answer (owner-only, MG-R2-05)' ((Has $r '^UNANSWERED pr=111 ') -and -not (Has $r '^ANSWERED pr=111 ')) $r.text
$r = Run-Case 'c9d-gh-shape' 112 (Feedback 112 'not-merge-ready') @([ordered]@{ author = [ordered]@{ login = 'layibabalola' }; createdAt = '2026-10-15T09:00:00Z'; url = 'https://github.com/x/y/pull/112#issuecomment-777'; body = 'ACK: plan' })
Check 'gh-pr-view-comment-shape: id from url' (Has $r '^ANSWERED pr=112 by=777 ') $r.text
$r = Run-Case 'c9e-repo-mismatch' 113 ((Feedback 113 'not-merge-ready').Replace("repo: $repo", 'repo: someone/else')) @()
Check 'header-repo-mismatch: UNKNOWN' (Has $r '^UNKNOWN pr=113 reason=header-repo-mismatch ') $r.text
$r = Run-Case 'c9f-missing-prdata' 114 (Feedback 114 'not-merge-ready') @() -NoPrData
Check 'ask-without-comment-data (gh blind): UNKNOWN, never none' ((Has $r '^UNKNOWN pr=114 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"

# 10. mixed folder: UNANSWERED + ANSWERED + SKIP + NOASK + UNKNOWN -> counts and precedence
$mix = Join-Path $WorkRoot 'c10-mixed'
New-Item -ItemType Directory -Path $mix -Force | Out-Null
$set = @(
    @{ n = 201; fb = (Feedback 201 'not-merge-ready'); st = 'OPEN'; cm = @() },
    @{ n = 202; fb = (Feedback 202 'not-merge-ready'); st = 'OPEN'; cm = @((Comment 1 '2026-10-15T09:00:00Z' 'ACK: x')) },
    @{ n = 203; fb = (Feedback 203 'not-merge-ready' "Reply ACK: <plan or ETA>.`n"); st = 'MERGED'; cm = @() },
    @{ n = 204; fb = (Feedback 204 'merge-when-ci-green'); st = $null; cm = $null },
    @{ n = 205; fb = (Feedback 205 'not-merge-ready' -BadHeader); st = $null; cm = $null }
)
foreach ($s in $set) {
    [IO.File]::WriteAllText((Join-Path $mix "pr-$($s.n).md"), $s.fb, $utf8)
    if ($null -ne $s.st) {
        [IO.File]::WriteAllText((Join-Path $mix "$($s.n).state.txt"), $s.st, $utf8)
        [IO.File]::WriteAllText((Join-Path $mix "$($s.n).comments.json"), (ConvertTo-Json -InputObject @($s.cm) -Depth 6), $utf8)
    }
}
$r = Run-Scan -Dir $mix -Name 'c10-mixed'
Check 'mixed: final counts line (203 MERGED with an ask is now UNANSWERED, so unanswered=2 skipped=0)' (Has $r '^COS_OPEN_ASKS unanswered=2 answered=1 skipped=0 unknown=1$') $r.text
Check 'mixed: the MERGED PR has its own UNANSWERED row' (Has $r '^UNANSWERED pr=203 .* state=MERGED( ask_src=header)?$') $r.text
Check 'mixed: UNKNOWN beats UNANSWERED in the exit code (20)' ($r.exit -eq 20) "exit=$($r.exit)"
Check 'mixed: UNANSWERED line still printed' (Has $r '^UNANSWERED pr=201 ') $r.text
Check 'mixed: lines sorted by PR number' ((($r.lines | Where-Object { $_ -match 'pr=(\d+)' } | ForEach-Object { [int]([regex]::Match($_, 'pr=(\d+)').Groups[1].Value) }) -join ',') -eq '201,202,203,204,205') $r.text

# 11. OutFile is a self-dating markdown view
$of = $r.outFile
$md = if (Test-Path -LiteralPath $of) { [IO.File]::ReadAllText($of) } else { '' }
Check 'outfile: self-dating header' ($md -match '(?m)^generated_utc: \d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$') $md
Check 'outfile: carries the final counts line' ($md -match 'COS_OPEN_ASKS unanswered=2 answered=1 skipped=0 unknown=1') $md
Check 'outfile: records exit 20' ($md -match '(?m)^exit: 20 ') $md

# 12. empty fixture folder and missing fixture folder are UNKNOWN, never clean
$empty = Join-Path $WorkRoot 'c12-empty'
New-Item -ItemType Directory -Path $empty -Force | Out-Null
$r = Run-Scan -Dir $empty -Name 'c12-empty'
Check 'no-feedback-files: UNKNOWN exit 20' ($r.exit -eq 20 -and (Has $r 'reason=no-feedback-files')) "exit=$($r.exit) $($r.text)"
$r = Run-Scan -Dir (Join-Path $WorkRoot 'does-not-exist') -Name 'c12-missing'
Check 'fixture-dir-missing: UNKNOWN exit 20' ($r.exit -eq 20) "exit=$($r.exit) $($r.text)"

# 13. git path (no FixtureDir): throwaway bus repo, read with git show / ls-tree only
$bus = Join-Path $WorkRoot 'bus'
New-Item -ItemType Directory -Path (Join-Path $bus 'cos-feedback\mlv-app') -Force | Out-Null
& git -C $bus init -q -b master 2>&1 | Out-Null
[IO.File]::WriteAllText((Join-Path $bus 'cos-feedback\mlv-app\pr-301.md'), (Feedback 301 'merge-when-ci-green' "All good.`n"), $utf8)
& git -C $bus add cos-feedback 2>&1 | Out-Null
& git -C $bus -c user.name=t -c user.email=t@example.invalid commit -q -m 'fixture' 2>&1 | Out-Null
$of = Join-Path $WorkRoot 'c13.out.md'
# r1: the git path asks GitHub for the PR state list; the tests never do, so the r1 scanner is handed an empty list through its -PrStateFile seam (the pre-r1 scanner has no such parameter and is run without it)
$emptyList = Join-Path $WorkRoot 'pr-state-empty.json'
# r2 (HUB-TOOLS-TRACKED-1): an EMPTY list left PR 301 / 303 unnamed, so the scanner read them live with `gh pr view`. On a machine whose gh reaches GitHub they are real, merged PRs of this repo
# (state=MERGED); on a hosted runner without a usable token the read failed (UNKNOWN reason=gh-failed, exit 20) and two rows went red. The list now names both as MERGED, so the git path never calls gh.
# was: [IO.File]::WriteAllText($emptyList, '[]', $utf8)
[IO.File]::WriteAllText($emptyList, '[{"number":301,"state":"MERGED"},{"number":303,"state":"MERGED"}]', $utf8)
$gx =if (Select-String -LiteralPath $Script -Pattern 'PrStateFile' -Quiet) { @('-PrStateFile', $emptyList) } else { @() }
$lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus -Ref master -OutFile $of -Repo $repo @gx 2>&1
$code = $LASTEXITCODE
$txt = (@($lines) -join "`n")
Check 'git-path: NOASK from git show' ($txt -match '(?m)^NOASK pr=301 verdict=merge-when-ci-green state=MERGED$' <# SG-16: a MERGED NOASK row carries its state #> -and $code -eq 0) "exit=$code $txt"
Check 'git-path: SCAN line carries bus commit' ($txt -match '(?m)^SCAN bus_ref=master bus_commit=[0-9a-f]{8} ') $txt
$lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus -Ref no-such-ref -OutFile $of -Repo $repo 2>&1
$code = $LASTEXITCODE
$txt = (@($lines) -join "`n")
Check 'git-path: missing ref is UNKNOWN exit 20' ($code -eq 20 -and $txt -match 'reason=bus-ref-missing') "exit=$code $txt"
$lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot (Join-Path $WorkRoot 'no-such-bus') -Ref master -OutFile $of -Repo $repo 2>&1
Check 'git-path: missing bus clone is UNKNOWN exit 20' ($LASTEXITCODE -eq 20) "exit=$LASTEXITCODE"
# MERGE-GATE-TIP-LEGS-1 r2 (fable r1 MG-09), git path: a file with no reviewed_utc is read (its bus commit time stands in) instead of UNKNOWN header-missing-reviewed_utc
[IO.File]::WriteAllText((Join-Path $bus 'cos-feedback\mlv-app\pr-303.md'), ((Feedback 303 'merge-when-ci-green' "All good.`n") -replace '(?m)^reviewed_utc: .*\r?\n', ''), $utf8)
& git -C $bus add cos-feedback 2>&1 | Out-Null
& git -C $bus -c user.name=t -c user.email=t@example.invalid commit -q -m 'fixture no reviewed_utc' 2>&1 | Out-Null
$lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus -Ref master -OutFile $of -Repo $repo @gx 2>&1
$code = $LASTEXITCODE
$txt = (@($lines) -join "`n")
CheckRed 'git-path: a bus file with no reviewed_utc is classified (NOASK) using its bus commit time, not UNKNOWN' ($txt -match '(?m)^NOASK pr=303 verdict=merge-when-ci-green state=MERGED$' <# SG-16: a MERGED NOASK row carries its state #> -and $txt -notmatch 'header-missing-reviewed_utc' -and $code -eq 0) "exit=$code $txt"

# 14. MERGE-GATE-TIP-LEGS-1 r3 (sol r2 MG-R2-04 / MG-R2-05, fable r2 MG-R2-05 / MG-R2-06)
# 14a. header_pr is read BEFORE any other parse check and written on every UNKNOWN row whose header names a PR
$hdrRaw = { param([string]$Pr, [string]$Rev, [string]$Verdict) "schema: cos-feedback.v1`nproject: mlv-app`nrepo: $repo`npr: $Pr`nhead: 0123456789abcdef0123456789abcdef01234567`n$Rev$Verdict`n# CoS feedback`n`nReply ACK: <plan or ETA>.`n" }
$r = Run-Dir 'r3a-unparsable-misnamed' @{ 'pr-72.md' = (& $hdrRaw '437' "reviewed_utc: invalid-time`n" "event: pr-updated`nverdict: not-merge-ready`n") }
CheckR3 'MG-R2-04 sol''s repro: file pr-72.md, header pr 437, unparsable reviewed_utc: the UNKNOWN row carries header_pr=437' ((Has $r '^UNKNOWN pr=72 reason=header-unparsable-reviewed_utc header_pr=437$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = Run-Dir 'r3b-missing-verdict-misnamed' @{ 'pr-72.md' = (& $hdrRaw '437' "reviewed_utc: 2026-10-16T12:34:46Z`n" "event: pr-updated`n") }
CheckR3 'MG-R2-04 fable''s repro: file pr-72.md, header pr 437, no verdict line: header_pr=437' (Has $r '^UNKNOWN pr=72 reason=header-missing-verdict header_pr=437$') $r.text
$r = Run-Dir 'r3c-missing-reviewed-misnamed' @{ 'pr-72.md' = (& $hdrRaw '437' '' "event: pr-updated`nverdict: not-merge-ready`n") }
CheckR3 'MG-R2-04 no reviewed_utc and no commit time, header pr 437: header_pr=437' (Has $r '^UNKNOWN pr=72 reason=header-missing-reviewed_utc header_pr=437$') $r.text
$r = Run-Dir 'r3d-mismatch' @{ 'pr-72.md' = (& $hdrRaw '#437' "reviewed_utc: 2026-10-16T12:34:46Z`n" "event: pr-updated`nverdict: not-merge-ready`n"); '72.state.txt' = 'OPEN'; '72.comments.json' = '[]' }
CheckR3 'MG-R2-04 header-pr-mismatch row: header_pr is the bare number (#437 -> 437)' (Has $r '^UNKNOWN pr=72 reason=header-pr-mismatch header_pr=437$') $r.text
$r = Run-Dir 'r3e-repo-mismatch' @{ 'pr-72.md' = ((& $hdrRaw '72' "reviewed_utc: 2026-10-16T12:34:46Z`n" "event: pr-updated`nverdict: not-merge-ready`n").Replace("repo: $repo", 'repo: someone/else')); '72.state.txt' = 'OPEN'; '72.comments.json' = '[]' }
CheckR3 'MG-R2-04 header-repo-mismatch row (header pr equals the file pr, so the pr check passes and the repo check fires) also carries header_pr=72' (Has $r '^UNKNOWN pr=72 reason=header-repo-mismatch header_repo=someone/else scan_repo=\S+ header_pr=72$') $r.text
$r = Run-Dir 'r3f-no-header' @{ 'pr-72.md' = "Just prose, no header at all.`n" }
Check 'MG-R2-04 control: a file with no header has nothing to carry (no header_pr)' ((Has $r '^UNKNOWN pr=72 reason=no-header$') -and -not (Has $r 'header_pr')) $r.text
# 14b. only the owner account can answer
$r = Run-Case 'r3g-outsider-ack' 150 (Feedback 150 'not-merge-ready') @((Comment 9301 '2026-10-15T09:00:00Z' 'ACK: whatever' 'outside-contributor'))
CheckR3 'MG-R2-05 an outside contributor''s ACK: leaves the ask UNANSWERED (exit 10)' ((Has $r '^UNANSWERED pr=150 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'r3h-outsider-then-owner' 151 (Feedback 151 'not-merge-ready') @((Comment 9302 '2026-10-15T09:00:00Z' 'ACK: whatever' 'outside-contributor'), (Comment 9303 '2026-10-15T10:00:00Z' 'ACK: plan, ETA tomorrow'))
CheckR3 'MG-R2-05 an outsider''s ACK first and the owner''s ACK later: ANSWERED by the owner''s comment' ((Has $r '^ANSWERED pr=151 by=9303 2026-10-15T10:00:00Z author=layibabalola kind=ACK( ask_src=header)?$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'r3i-outsider-distinguish' 152 (Feedback 152 'not-merge-ready') @((Comment 9304 '2026-10-15T09:00:00Z' 'DISTINGUISH: not our head' 'outside-contributor'))
CheckR3 'MG-R2-05 an outside contributor''s DISTINGUISH: does not answer either' (Has $r '^UNANSWERED pr=152 ') $r.text
$r = Run-Case 'r3j-owner-param' 153 (Feedback 153 'not-merge-ready') @((Comment 9305 '2026-10-15T09:00:00Z' 'ACK: plan' 'hub-bot')) 'OPEN'
$r2 = Run-Scan -Dir (Join-Path $WorkRoot 'r3j-owner-param') -Name 'r3j2' -Extra @('-OwnerLogin', 'hub-bot')
CheckR3 'MG-R2-05 -OwnerLogin names the answering account (default layibabalola; hub-bot answers only when named)' ((Has $r '^UNANSWERED pr=153 ') -and (Has $r2 '^ANSWERED pr=153 by=9305 .* author=hub-bot ')) "$($r.text) // $($r2.text)"
$r = Run-Case 'r3k-owner-case' 154 (Feedback 154 'not-merge-ready') @((Comment 9306 '2026-10-15T09:00:00Z' 'ACK: plan' 'LayiBabalola'))
Check 'MG-R2-05 control: the owner login compares case-insensitively (GitHub logins are)' (Has $r '^ANSWERED pr=154 by=9306 ') $r.text

# 15. COS-SCAN-LATEST-ASK-1 r1: the NEWEST ask counts (stamped bus section, owner-account PR comment), a body/comment ask counts under a merge-when-ci-green header, legacy repo names are scanned
# Shape a: a later ask in the same bus file (a stamped section) beats an older ACK; shape b: so does a later owner-account PR comment
$sec463 = "## Notes`n- ACK ask posted: https://example.invalid/pull/160#issuecomment-1 (requests ACK: <plan or ETA>).`n`n## Iverson single-model verification (2026-10-16T15:49Z, head 48d3f79b)`n`nPlease derive the label from the landed outcome.`n`nACK: <plan or ETA> requested within 24h. -- Chief of Staff`n"
$r = Run-Case 'r1a1-463-shape' 160 (Feedback 160 'not-merge-ready' $sec463 '2026-10-16T12:12:00Z') @((Comment 9401 '2026-10-16T13:47:00Z' 'ACK: plan, ETA tomorrow')) 'OPEN'
CheckR1 'a1 the #463 shape (header 12:12Z, ACK 13:47Z, stamped Iverson ask 15:49Z): UNANSWERED with ask_utc = the section stamp and ask_src=section' ((Has $r '^UNANSWERED pr=160 head=01234567 ask_utc=2026-10-16T15:49:00Z deadline=2026-10-17T15:49:00Z verdict=not-merge-ready ask_src=section$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)" -Shape a
$r = Run-Case 'r1a2-463-answered-later' 161 (Feedback 161 'not-merge-ready' $sec463 '2026-10-16T12:12:00Z') @((Comment 9401 '2026-10-16T13:47:00Z' 'ACK: plan, ETA tomorrow'), (Comment 9402 '2026-10-16T16:00:00Z' 'ACK: label derivation lands in r4')) 'OPEN'
CheckR1 'a2 an ACK newer than the section ask answers it (ask_src=section on the ANSWERED row)' ((Has $r '^ANSWERED pr=161 by=9402 2026-10-16T16:00:00Z author=layibabalola kind=ACK ask_src=section$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape a
$r = Run-Case 'r1a3-stamped-no-ask' 162 (Feedback 162 'not-merge-ready' "## Update (2026-10-16T15:49Z)`n`nThanks, rebased.`n" '2026-10-16T12:12:00Z') @((Comment 9403 '2026-10-16T13:47:00Z' 'ACK: plan')) 'OPEN'
CheckR1 'a3 control: a stamped section that holds no ACK request does not move the ask time (ANSWERED, ask_src=header)' ((Has $r '^ANSWERED pr=162 by=9403 .* kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape a
$r = Run-Case 'r1a4-nested-heading' 163 (Feedback 163 'not-merge-ready' "## Round 2 (2026-10-16T15:49Z)`n`n### Detail`n`nACK: <plan or ETA> requested.`n" '2026-10-16T12:12:00Z') @((Comment 9404 '2026-10-16T13:47:00Z' 'ACK: plan')) 'OPEN'
CheckR1 'a4 the ask sits in a ### sub-section of a stamped ## section: the stamp of the enclosing section applies' (Has $r '^UNANSWERED pr=163 .* ask_utc=2026-10-16T15:49:00Z .* ask_src=section$') $r.text -Shape a
$r = Run-Case 'r1a5-merged-loose-section' 164 (Feedback 164 'merged' "Reply ACK: <plan or ETA>.`n`n## Late note (2026-10-16T15:49Z)`n`nAnswer with ack or distinguish within a day.`n" '2026-10-16T12:12:00Z') @((Comment 9405 '2026-10-16T13:47:00Z' 'ACK: plan')) 'MERGED'
CheckR1 'a5 MERGED PR: a stamped section holding only the loose "ack ... distinguish" line is not an ask (-ExplicitOnly), so the 13:47Z ACK still answers' ((Has $r '^ANSWERED pr=164 by=9405 .* kind=ACK state=MERGED ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape a
$ownAsk = 'Chief of Staff follow-up: please reply with ACK: <plan or ETA> on the new Blocker.'
$r = Run-Case 'r1b1-comment-ask' 165 (Feedback 165 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @((Comment 9411 '2026-10-15T09:00:00Z' 'ACK: plan'), (Comment 9412 '2026-10-15T10:00:00Z' $ownAsk)) 'OPEN'
CheckR1 'b1 an owner-account comment asking for an ACK at T3, after an ACK at T2: UNANSWERED, ask_utc = T3, ask_src=comment' ((Has $r '^UNANSWERED pr=165 head=01234567 ask_utc=2026-10-15T10:00:00Z deadline=2026-10-16T10:00:00Z verdict=not-merge-ready ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)" -Shape b
$r = Run-Case 'r1b2-comment-ask-answered' 166 (Feedback 166 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @((Comment 9411 '2026-10-15T09:00:00Z' 'ACK: plan'), (Comment 9412 '2026-10-15T10:00:00Z' $ownAsk), (Comment 9413 '2026-10-15T11:00:00Z' 'ACK: new Blocker fixed in r2')) 'OPEN'
CheckR1 'b2 an ACK newer than the comment ask answers it (ask_src=comment)' ((Has $r '^ANSWERED pr=166 by=9413 2026-10-15T11:00:00Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape b
$r = Run-Case 'r1b3-ack-quotes-ask' 167 (Feedback 167 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @((Comment 9421 '2026-10-15T10:00:00Z' $ownAsk), (Comment 9422 '2026-10-15T10:30:00Z' 'ACK: plan. The CoS wrote "ACK required" and "ACK: <plan or ETA>" above.')) 'OPEN'
CheckR1 'b3 an owner comment that itself starts with ACK: is never an ask even when it quotes "ACK required": it answers the T3 ask' ((Has $r '^ANSWERED pr=167 by=9422 .* kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape b
$r = Run-Case 'r1b4-outsider-ask' 168 (Feedback 168 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @((Comment 9431 '2026-10-15T09:00:00Z' 'ACK: plan'), (Comment 9432 '2026-10-15T10:00:00Z' 'ACK required before merge' 'outside-contributor')) 'OPEN'
CheckR1 'b4 an ACK request from a non-owner account is not an ask: the 09:00 ACK still answers (ask_src=header)' ((Has $r '^ANSWERED pr=168 by=9431 .* kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape b
$r = Run-Case 'r1b5-comment-ask-before-header' 169 (Feedback 169 'not-merge-ready' "Reply ACK: <plan or ETA>.`n") @((Comment 9441 '2026-10-15T07:00:00Z' $ownAsk), (Comment 9442 '2026-10-15T09:00:00Z' 'ACK: plan')) 'OPEN'
CheckR1 'b5 a comment ask OLDER than the bus header does not move the ask time (ask_src=header)' ((Has $r '^ANSWERED pr=169 by=9442 .* kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape b
# Shape c: the #466 shape - merge-when-ci-green header, but an ACK request in the body or in an owner comment, on an OPEN PR
$r = Run-Case 'r1c1-green-comment-ask' 170 (Feedback 170 'merge-when-ci-green' "Looks good.`n" '2026-10-16T16:00:00Z') @((Comment 6220773118 '2026-10-16T17:13:00Z' '**ACK required** on the two Improvements before enqueue.')) 'OPEN'
CheckR1 'c1 merge-when-ci-green header, no ask in the bus text, an owner comment at 17:13Z asks for an ACK: UNANSWERED ask_src=comment' ((Has $r '^UNANSWERED pr=170 head=01234567 ask_utc=2026-10-16T17:13:00Z deadline=2026-10-17T17:13:00Z verdict=merge-when-ci-green ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)" -Shape c
$r = Run-Case 'r1c2-green-body-ask' 171 (Feedback 171 'merge-when-ci-green' "Two Improvements. **ACK required** before enqueue.`n" '2026-10-16T16:00:00Z') @() 'OPEN'
CheckR1 'c2 merge-when-ci-green header, ACK request in the bus text, open PR: UNANSWERED ask_src=header' ((Has $r '^UNANSWERED pr=171 .* verdict=merge-when-ci-green ask_src=header$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)" -Shape c
$r = Run-Case 'r1c3-green-comment-ask-answered' 172 (Feedback 172 'merge-when-ci-green' "Looks good.`n" '2026-10-16T16:00:00Z') @((Comment 6220773118 '2026-10-16T17:13:00Z' 'ACK required on the two Improvements.'), (Comment 6220773119 '2026-10-16T17:40:00Z' 'ACK: both Improvements land in r2')) 'OPEN'
CheckR1 'c3 the same shape, answered by a newer owner ACK: ANSWERED ask_src=comment' ((Has $r '^ANSWERED pr=172 by=6220773119 2026-10-16T17:40:00Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape c
$r = Run-Case 'r1c4-green-merged-comment-ask' 173 (Feedback 173 'merge-when-ci-green' "Looks good.`n" '2026-10-16T16:00:00Z') @((Comment 6220773118 '2026-10-16T17:13:00Z' 'ACK required on the two Improvements.')) 'MERGED'
Check 'c4 control: the same comment on a MERGED PR is not read (open PRs only): NOASK, exit 0' ((Has $r '^NOASK pr=173 verdict=merge-when-ci-green state=MERGED$' <# SG-15: CLOSED / MERGED NOASK rows carry their state #>) -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'r1c5-green-no-ask-comments' 174 (Feedback 174 'merge-when-ci-green' "Looks good.`n" '2026-10-16T16:00:00Z') @((Comment 9451 '2026-10-16T17:00:00Z' 'Thanks, rebasing now.'), (Comment 9452 '2026-10-16T17:05:00Z' 'ACK required before merge' 'outside-contributor'), (Comment 9453 '2026-10-16T15:00:00Z' 'ACK required (older than the bus header)')) 'OPEN'
# SUPERSEDED (hub 2026-10-17T00:35Z, sol gate key r12 SG-13): a later green header no longer hides an older owner ask; an ask is closed only by an
# ACK / DISTINGUISH strictly newer than it (the response duty), so 9453 now reads UNANSWERED. The outside contributor's 9452 is still not an ask.
Check 'c5 (SG-13 supersedes the old green-header floor) green OPEN PR with an unanswered OWNER ask older than the header: UNANSWERED ask_src=comment, exit 10; the outsider comment is still not the ask' ((Has $r '^UNANSWERED pr=174 .* ask_utc=2026-10-16T15:00:00Z .* ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# Shape d: legacy repo name (before the org move) is the same repo
$legacy = { param([string]$Text) $Text.Replace("repo: $repo", 'repo: layibabalola/MLV-App') }
$r = Run-Case 'r1d1-legacy-merged-noask' 180 (& $legacy (Feedback 180 'merged' "Merged.`n")) @() 'MERGED'
CheckR1 'd1 header repo layibabalola/MLV-App on a MERGED PR with no explicit ask: NOASK (not UNKNOWN), exit 0, unknown=0' ((Has $r '^NOASK pr=180 verdict=merged state=MERGED$') -and $r.exit -eq 0 -and (Has $r 'unknown=0$')) "exit=$($r.exit) $($r.text)" -Shape d
$r = Run-Case 'r1d2-legacy-open-ask' 181 (& $legacy (Feedback 181 'not-merge-ready')) @() 'OPEN'
CheckR1 'd2 a legacy-repo row that carries an ask is scanned normally: UNANSWERED, exit 10' ((Has $r '^UNANSWERED pr=181 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)" -Shape d
$r = Run-Case 'r1d3-legacy-case' 182 ((Feedback 182 'merged' "Merged.`n").Replace("repo: $repo", 'repo: LayiBabalola/mlv-app')) @() 'MERGED'
CheckR1 'd3 the alias compares case-insensitively' ((Has $r '^NOASK pr=182 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)" -Shape d
$r = Run-Case 'r1d4-foreign-repo' 183 ((Feedback 183 'merged' "Merged.`n").Replace("repo: $repo", 'repo: layibabalola/other-project')) @() 'MERGED'
Check 'd4 control: a truly foreign repo header stays UNKNOWN header-repo-mismatch, exit 20' ((Has $r '^UNKNOWN pr=183 reason=header-repo-mismatch ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$dirD = Join-Path $WorkRoot 'r1d5-alias-param'
$r = Run-Case 'r1d5-alias-param' 184 (& $legacy (Feedback 184 'merged' "Merged.`n")) @() 'MERGED'
$r2 = Run-Scan -Dir $dirD -Name 'r1d5b' -Extra @('-RepoAlias', 'none/none')
$null = Run-Case 'r1d6-alias-named' 185 ((Feedback 185 'merged' "Merged.`n").Replace("repo: $repo", 'repo: someone/else')) @() 'MERGED'
$r3 = Run-Scan -Dir (Join-Path $WorkRoot 'r1d6-alias-named') -Name 'r1d6b' -Extra @('-RepoAlias', 'someone/else')
CheckR1 'd5 -RepoAlias replaces the default list: naming only none/none makes the legacy header UNKNOWN again (exit 20), and naming someone/else makes a someone/else header scan as NOASK (exit 0)' ((Has $r2 '^UNKNOWN pr=184 reason=header-repo-mismatch ') -and $r2.exit -eq 20 -and (Has $r3 '^NOASK pr=185 verdict=merged state=MERGED$') -and $r3.exit -eq 0) "r2 exit=$($r2.exit) $($r2.text) // r3 exit=$($r3.exit) $($r3.text)" -Shape d
# 16. the git path with a PR state list: a non-OPEN PR with no ask is NOASK without any per-PR GitHub call; an OPEN PR is probed for comment asks (here: no gh, so the seam lists it as OPEN and the probe would fail -> UNKNOWN)
if ($gx.Count -gt 0) {
    $stateList = Join-Path $WorkRoot 'pr-state-open-301.json'
    [IO.File]::WriteAllText($stateList, '[{"number":301,"state":"MERGED"},{"number":303,"state":"CLOSED"}]', $utf8)
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus -Ref master -OutFile $of -Repo $repo -PrStateFile $stateList 2>&1
    $code = $LASTEXITCODE; $txt = (@($lines) -join "`n")
    CheckR1 'e1 -PrStateFile seam: green PRs listed MERGED / CLOSED are NOASK with no per-PR call, exit 0' (($txt -match '(?m)^NOASK pr=301 verdict=merge-when-ci-green state=(MERGED|CLOSED)$') -and ($txt -match '(?m)^NOASK pr=303 verdict=merge-when-ci-green state=(MERGED|CLOSED)$') -and $code -eq 0) "exit=$code $txt"
    $badList = Join-Path $WorkRoot 'pr-state-bad.json'
    [IO.File]::WriteAllText($badList, 'not json', $utf8)
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus -Ref master -OutFile $of -Repo $repo -PrStateFile $badList 2>&1
    $code = $LASTEXITCODE; $txt = (@($lines) -join "`n")
    CheckR1 'e2 an unreadable PR state list is a blind scan: UNKNOWN pr=- reason=pr-state-list-failed, exit 20 (never a clean scan)' (($txt -match '(?m)^UNKNOWN pr=- reason=pr-state-list-failed') -and $code -eq 20) "exit=$code $txt"
} else {
    CheckR1 'e0 the scanner has a -PrStateFile test seam' $false 'cos-open-ask-scan.ps1 has no PrStateFile parameter'
}

# 17. COS-SCAN-UNDATED-ASK-1 r1b (sol SG-08): a follow-up ask appended WITHOUT a stamped heading is dated by the file's NEWEST bus commit (ask_src=bus-commit-latest). Fixture seam: <N>.latest-committed.txt
# (absent = the seam is not exercised, so the rows above are unchanged; present but not a time = the commit time is unreadable -> UNKNOWN; the live path reads `git log -1 --format=%cI <ref> -- <file>` and fails to UNKNOWN too).
$sg08Body = "Reply ACK: <plan or ETA>.`n`n## Follow-up`n`nA new Blocker: ACK required before enqueue.`n"
$sg08Hdr = '2026-10-16T12:00:00Z'
function Run-Latest([string]$Name, [int]$Pr, [string]$Feedback, $Comments, [string]$Latest, [string]$State = 'OPEN') {
    $files = @{ "pr-$Pr.md" = $Feedback; "$Pr.state.txt" = $State; "$Pr.comments.json" = (ConvertTo-Json -InputObject @($Comments) -Depth 6) }
    if ($Latest) { $files["$Pr.latest-committed.txt"] = $Latest }
    return Run-Dir $Name $files
}
$r = Run-Latest 'u1-sg08' 190 (Feedback 190 'not-merge-ready' $sg08Body $sg08Hdr) @((Comment 9501 '2026-10-16T13:00:00Z' 'ACK: plan, ETA tomorrow')) '2026-10-16T15:00:00Z'
CheckU1 'u1 SG-08 (header 12:00Z, owner ACK 13:00Z, newest bus commit 15:00Z carries an unstamped follow-up ask): UNANSWERED, ask_utc = the commit time, ask_src=bus-commit-latest, exit 10' ((Has $r '^UNANSWERED pr=190 head=01234567 ask_utc=2026-10-16T15:00:00Z deadline=2026-10-17T15:00:00Z verdict=not-merge-ready ask_src=bus-commit-latest$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u1b-sg08-answered-later' 195 (Feedback 195 'not-merge-ready' $sg08Body $sg08Hdr) @((Comment 9501 '2026-10-16T13:00:00Z' 'ACK: plan'), (Comment 9502 '2026-10-16T16:00:00Z' 'ACK: follow-up Blocker lands in r2')) '2026-10-16T15:00:00Z'
CheckU1 'u1b an ACK strictly newer than the newest commit answers it (ask_src=bus-commit-latest on the ANSWERED row)' ((Has $r '^ANSWERED pr=195 by=9502 2026-10-16T16:00:00Z author=layibabalola kind=ACK ask_src=bus-commit-latest$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u1c-ack-at-commit-time' 196 (Feedback 196 'not-merge-ready' $sg08Body $sg08Hdr) @((Comment 9503 '2026-10-16T15:00:00Z' 'ACK: plan')) '2026-10-16T15:00:00Z'
CheckU1 'u1c an ACK at exactly the commit time does not answer it (strictly newer, like a section / comment ask)' ((Has $r '^UNANSWERED pr=196 .* ask_src=bus-commit-latest$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u2-commit-before-ack' 191 (Feedback 191 'not-merge-ready' $sg08Body $sg08Hdr) @((Comment 9511 '2026-10-16T13:00:00Z' 'ACK: plan')) '2026-10-16T12:30:00Z'
CheckU1 'u2 newest commit 12:30Z (before the 13:00Z ACK): ANSWERED, exit 0' ((Has $r '^ANSWERED pr=191 by=9511 2026-10-16T13:00:00Z author=layibabalola kind=ACK ask_src=bus-commit-latest$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u3-no-ask-text' 192 (Feedback 192 'not-merge-ready' "Review body, nothing to answer.`n" $sg08Hdr) @((Comment 9521 '2026-10-16T13:00:00Z' 'ACK: plan')) '2026-10-16T15:00:00Z'
CheckU1 'u3 newest commit 15:00Z but the file holds no ACK request text: ANSWERED as before (ask_src=header), no new UNANSWERED' ((Has $r '^ANSWERED pr=192 by=9521 .* kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u3b-green-no-ask-text' 193 (Feedback 193 'merge-when-ci-green' "Looks good.`n" $sg08Hdr) @() '2026-10-16T15:00:00Z'
CheckU1 'u3b green header, no ACK request text, newest commit 15:00Z: NOASK, exit 0' ((Has $r '^NOASK pr=193 verdict=merge-when-ci-green$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u4-unreadable' 194 (Feedback 194 'not-merge-ready' $sg08Body $sg08Hdr) @((Comment 9531 '2026-10-16T13:00:00Z' 'ACK: plan')) 'git-log-failed'
CheckU1 'u4 newest commit time unreadable on a file that holds an ACK request: UNKNOWN reason=latest-commit-time-unreadable (with header_pr=194), exit 20, never ANSWERED' (((Has $r '^UNKNOWN pr=194 reason=latest-commit-time-unreadable header_pr=194$') -and -not (Has $r '^ANSWERED ')) -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u4b-unreadable-no-ask-text' 197 (Feedback 197 'not-merge-ready' "Review body, nothing to answer.`n" $sg08Hdr) @((Comment 9532 '2026-10-16T13:00:00Z' 'ACK: plan')) 'git-log-failed'
CheckU1 'u4b control: an unreadable commit time on a file with no ACK request text is not read at all (ANSWERED as before)' ((Has $r '^ANSWERED pr=197 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u5-section-dates-it' 198 (Feedback 198 'not-merge-ready' "## Round 2 (2026-10-16T14:00Z)`n`nACK required before enqueue.`n" $sg08Hdr) @((Comment 9541 '2026-10-16T13:00:00Z' 'ACK: plan')) '2026-10-16T14:00:00Z'
CheckU1 'u5 a stamped section already dates the ask at the commit time (14:00Z): that stamp wins (ask_src=section), no bus-commit-latest' ((Has $r '^UNANSWERED pr=198 .* ask_utc=2026-10-16T14:00:00Z .* ask_src=section$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u6-commit-older-than-header' 199 (Feedback 199 'not-merge-ready' $sg08Body $sg08Hdr) @((Comment 9551 '2026-10-16T13:00:00Z' 'ACK: plan')) '2026-10-16T11:00:00Z'
CheckU1 'u6 a commit time older than the header does not move the ask time (ask_src=header)' ((Has $r '^ANSWERED pr=199 by=9551 .* kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u7-merged-explicit' 200 (Feedback 200 'merged' $sg08Body $sg08Hdr) @((Comment 9561 '2026-10-16T13:00:00Z' 'ACK: plan')) '2026-10-16T15:00:00Z' 'MERGED'
CheckU1 'u7 MERGED PR whose file holds an explicit ACK request and a newer commit: UNANSWERED state=MERGED ask_src=bus-commit-latest' ((Has $r '^UNANSWERED pr=200 .* verdict=merged state=MERGED ask_src=bus-commit-latest$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Latest 'u8-comment-newer-than-commit' 201 (Feedback 201 'not-merge-ready' $sg08Body $sg08Hdr) @((Comment 9571 '2026-10-16T13:00:00Z' 'ACK: plan'), (Comment 9572 '2026-10-16T16:00:00Z' 'Chief of Staff follow-up: please reply with ACK: <plan or ETA> on the new Blocker.')) '2026-10-16T15:00:00Z'
CheckU1 'u8 an owner-comment ask newer than the newest commit still wins (ask_src=comment)' ((Has $r '^UNANSWERED pr=201 .* ask_utc=2026-10-16T16:00:00Z .* ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"

# 18. COS-SCAN-EDITED-COMMENT-ASK-1 r1 (sol gate key r9 SG-10): an owner comment EDITED to carry a new ACK request is dated by its edit time (updated_at), not its creation time.
# An ANSWER keeps its created time and stays strict, so editing an old ACK can never answer a newer ask. A live comments read that fails or cannot be parsed is UNKNOWN, never ANSWERED.
function CommentU([long]$Id, [string]$Created, [string]$Updated, [string]$Body, [string]$Login = 'layibabalola') {
    return [ordered]@{ id = $Id; user = [ordered]@{ login = $Login }; created_at = $Created; updated_at = $Updated; body = $Body }
}
$sg10Hdr = '2026-10-16T12:00:00Z'
$sg10Fb = "Reply ACK: <plan or ETA>.`n"
$sg10Ask = 'ACK required: new blocker in the r3 keys.'
$r = Run-Case 'v1-sg10' 210 (Feedback 210 'not-merge-ready' $sg10Fb $sg10Hdr) @((CommentU 9601 '2026-10-16T11:00:00Z' '2026-10-16T15:00:00Z' $sg10Ask), (Comment 9602 '2026-10-16T13:00:00Z' 'ACK: plan, ETA tomorrow')) 'OPEN'
CheckV1 'v1 SG-10 (owner comment created 11:00Z, edited 15:00Z to ask; bus ask 12:00Z; owner ACK 13:00Z): UNANSWERED, ask_utc = the edit time, ask_src=comment, exit 10' ((Has $r '^UNANSWERED pr=210 head=01234567 ask_utc=2026-10-16T15:00:00Z deadline=2026-10-17T15:00:00Z verdict=not-merge-ready ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'v2-edit-before-ack' 211 (Feedback 211 'not-merge-ready' $sg10Fb $sg10Hdr) @((CommentU 9611 '2026-10-16T11:00:00Z' '2026-10-16T12:30:00Z' $sg10Ask), (Comment 9612 '2026-10-16T13:00:00Z' 'ACK: plan, ETA tomorrow')) 'OPEN'
CheckV1 'v2 the same comment edited at 12:30Z (before the 13:00Z ACK): ANSWERED by the ACK, ask_src=comment, exit 0' ((Has $r '^ANSWERED pr=211 by=9612 2026-10-16T13:00:00Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'v3-edited-ack' 212 (Feedback 212 'not-merge-ready' $sg10Fb $sg10Hdr) @((CommentU 9621 '2026-10-16T13:00:00Z' '2026-10-16T16:00:00Z' 'ACK: plan, ETA tomorrow'), (Comment 9622 '2026-10-16T15:00:00Z' $sg10Ask)) 'OPEN'
CheckV1 'v3 an ACK created 13:00Z and edited 16:00Z never answers an ask made at 15:00Z (its created time is used): UNANSWERED ask_src=comment, exit 10' ((Has $r '^UNANSWERED pr=212 .* ask_utc=2026-10-16T15:00:00Z .* ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'v4-edit-equals-ack' 213 (Feedback 213 'not-merge-ready' $sg10Fb $sg10Hdr) @((CommentU 9631 '2026-10-16T11:00:00Z' '2026-10-16T13:00:00Z' $sg10Ask), (Comment 9632 '2026-10-16T13:00:00Z' 'ACK: plan')) 'OPEN'
CheckV1 'v4 an edit at exactly the ACK time: the ACK is not strictly newer, so UNANSWERED (SG-09 rule applies to the edit time too)' ((Has $r '^UNANSWERED pr=213 .* ask_utc=2026-10-16T13:00:00Z .* ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'v5-outsider-edit' 214 (Feedback 214 'not-merge-ready' $sg10Fb $sg10Hdr) @((CommentU 9641 '2026-10-16T11:00:00Z' '2026-10-16T15:00:00Z' $sg10Ask 'outside-contributor'), (Comment 9642 '2026-10-16T13:00:00Z' 'ACK: plan')) 'OPEN'
Check 'v5 control: an outside account editing its comment to ask is still not an ask (the owner ACK at 13:00Z answers, ask_src=header)' ((Has $r '^ANSWERED pr=214 by=9642 .* kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'v6-no-updated' 215 (Feedback 215 'not-merge-ready' $sg10Fb $sg10Hdr) @((Comment 9651 '2026-10-16T11:00:00Z' $sg10Ask), (Comment 9652 '2026-10-16T13:00:00Z' 'ACK: plan')) 'OPEN'
Check 'v6 control: a row with no updated_at falls back to created (ask 11:00Z is older than the 12:00Z header): ANSWERED, ask_src=header' ((Has $r '^ANSWERED pr=215 by=9652 .* kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'v7-unparsable-row' 216 (Feedback 216 'not-merge-ready' $sg10Fb $sg10Hdr) @((Comment 9661 '2026-10-16T13:00:00Z' 'ACK: plan'), [ordered]@{ id = 9662; user = [ordered]@{ login = 'layibabalola' }; created_at = '2026-10-16T11:00:00Z'; updated_at = 'not a time'; body = $sg10Ask }) 'OPEN'
CheckV1 'v7 a comment row whose updated_at cannot be parsed: UNKNOWN reason=comments-unparsable (with header_pr=216), exit 20, never ANSWERED' (((Has $r '^UNKNOWN pr=216 reason=comments-unparsable header_pr=216$') -and -not (Has $r '^ANSWERED ')) -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'v8-no-created' 217 (Feedback 217 'not-merge-ready' $sg10Fb $sg10Hdr) @((Comment 9671 '2026-10-16T13:00:00Z' 'ACK: plan'), [ordered]@{ id = 9672; user = [ordered]@{ login = 'layibabalola' }; body = $sg10Ask }) 'OPEN'
CheckV1 'v8 a comment row with no created time at all: UNKNOWN reason=comments-unparsable, exit 20 (it used to be dropped silently)' (((Has $r '^UNKNOWN pr=217 reason=comments-unparsable header_pr=217$') -and -not (Has $r '^ANSWERED ')) -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# 18b. the live path (git bus + PR state list) reads comments from the REST API; -GhDataDir is the test seam: <N>.view.json = `gh pr view --json state`, <N>.api.json = `gh api .../comments --paginate --slurp`; file text FAIL = the call failed
$liveSeam = if (Select-String -LiteralPath $Script -Pattern 'GhDataDir' -Quiet) { $true } else { $false }
$ghDir = Join-Path $WorkRoot 'gh-data'
New-Item -ItemType Directory -Path $ghDir -Force | Out-Null
$liveList = Join-Path $WorkRoot 'pr-state-live.json'
$liveNums = 310, 311, 312, 313, 314, 315
$liveItems = @($liveNums | ForEach-Object { '{"number":' + $_ + ',"state":"OPEN"}' })
[IO.File]::WriteAllText($liveList, ('[' + ($liveItems -join ',') + ']'), $utf8)
foreach ($ln in $liveNums) {
    [IO.File]::WriteAllText((Join-Path $bus "cos-feedback\mlv-app\pr-$ln.md"), (Feedback $ln 'not-merge-ready' "Review body, nothing to answer.`n" $sg10Hdr), $utf8)
    [IO.File]::WriteAllText((Join-Path $ghDir "$ln.view.json"), '{"state":"OPEN"}', $utf8)
}
# sol gate key r14 SG-15: PR 317 has a GREEN bus file and is MISSING from the state list; its comments hold an unanswered owner ask. It must be read live, not NOASK.
[IO.File]::WriteAllText((Join-Path $bus 'cos-feedback\mlv-app\pr-317.md'), (Feedback 317 'merge-when-ci-green' "Looks good. Nothing further.`n" $sg10Hdr), $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '317.view.json'), '{"state":"OPEN"}', $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '317.api.json'), '[[{"id":9717,"user":{"login":"layibabalola"},"created_at":"2026-10-16T14:00:00Z","updated_at":"2026-10-16T14:00:00Z","body":"ACK required: answer this before merge"}]]', $utf8)
# sol gate key r15 SG-16: green bus files, missing from the state list, read live as CLOSED. 318 holds an unanswered owner ask (must be UNANSWERED state=CLOSED, never NOASK);
# 319 holds no ask (NOASK, but WITH state=CLOSED so the gate can refuse a PR it is merging that this scan read as CLOSED).
[IO.File]::WriteAllText((Join-Path $bus 'cos-feedback\mlv-app\pr-318.md'), (Feedback 318 'merge-when-ci-green' "Looks good. Nothing further.`n" $sg10Hdr), $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '318.view.json'), '{"state":"CLOSED"}', $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '318.api.json'), '[[{"id":9718,"user":{"login":"layibabalola"},"created_at":"2026-10-16T14:00:00Z","updated_at":"2026-10-16T14:00:00Z","body":"ACK required: answer this before merge"}]]', $utf8)
[IO.File]::WriteAllText((Join-Path $bus 'cos-feedback\mlv-app\pr-319.md'), (Feedback 319 'merge-when-ci-green' "Looks good. Nothing further.`n" $sg10Hdr), $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '319.view.json'), '{"state":"CLOSED"}', $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '319.api.json'), '[[]]', $utf8)
& git -C $bus add cos-feedback 2>&1 | Out-Null
& git -C $bus -c user.name=t -c user.email=t@example.invalid commit -q -m 'fixture live comments' 2>&1 | Out-Null
# r1b: the r1 lines below (a nested @(, ...) wrapper and a bracket-trimming slurp) built the wrong shape; kept as comments, replaced by the two plain page lines and the "[$p1,$p2]" slurp that follow
#   $sg10Page1 = ConvertTo-Json -InputObject @(, @((CommentU 9701 ...))) -Depth 6   (old)
#   $slurp = '[' + $sg10Page1.Trim().TrimStart('[').TrimEnd(']').Trim() + ',' + ... + ']'   (old)
$sg10Page1 = ConvertTo-Json -InputObject @((CommentU 9701 '2026-10-16T11:00:00Z' '2026-10-16T15:00:00Z' $sg10Ask)) -Depth 6
$sg10Page2 = ConvertTo-Json -InputObject @((Comment 9702 '2026-10-16T13:00:00Z' 'ACK: plan, ETA tomorrow')) -Depth 6
# a slurped two-page answer (gh api --paginate --slurp): [ [ {...} ], [ {...} ] ]
$slurp = "[$sg10Page1,$sg10Page2]"
[IO.File]::WriteAllText((Join-Path $ghDir '310.api.json'), $slurp, $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '311.api.json'), 'FAIL', $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '312.api.json'), '[[{"id":1,"user":{"login":"layibabalola"},"body":"ACK: x"}]]', $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '313.api.json'), 'not json', $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '314.api.json'), '{"message":"Not Found","status":"404"}', $utf8)
[IO.File]::WriteAllText((Join-Path $ghDir '315.api.json'), '[[{"id":9711,"user":{"login":"layibabalola"},"created_at":"2026-10-16T13:00:00Z","updated_at":"2026-10-16T13:00:00Z","body":"ACK: plan"}]]', $utf8)
$ofL = Join-Path $WorkRoot 'c18-live.out.md'
if ($liveSeam) {
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus -Ref master -OutFile $ofL -Repo $repo -PrStateFile $liveList -GhDataDir $ghDir 2>&1
    $txt = (@($lines) -join "`n")
} else { $txt = 'no -GhDataDir seam' }
CheckV1 'l1 live path, two slurped REST pages (edited 11:00Z comment now asks at 15:00Z, ACK 13:00Z): UNANSWERED ask_utc = 15:00Z ask_src=comment' ($txt -match '(?m)^UNANSWERED pr=310 head=01234567 ask_utc=2026-10-16T15:00:00Z deadline=2026-10-17T15:00:00Z verdict=not-merge-ready ask_src=comment$') $txt
CheckV1 'l2 live comments read fails: UNKNOWN pr=311 reason=gh-failed, never ANSWERED' (($txt -match '(?m)^UNKNOWN pr=311 reason=gh-failed') -and $txt -notmatch '(?m)^ANSWERED pr=311 ') $txt
CheckV1 'l3 live REST row with no created_at: UNKNOWN pr=312 reason=comments-unparsable' ($txt -match '(?m)^UNKNOWN pr=312 reason=comments-unparsable header_pr=312$') $txt
CheckV1 'l4 live REST answer that is not JSON: UNKNOWN pr=313 reason=gh-json-unparsable' ($txt -match '(?m)^UNKNOWN pr=313 reason=gh-json-unparsable$') $txt
CheckV1 'l5 live REST answer that is an error object (404 Not Found), not a comment list: UNKNOWN pr=314 reason=comments-unparsable' ($txt -match '(?m)^UNKNOWN pr=314 reason=comments-unparsable header_pr=314$') $txt
CheckV1 'l6 live path, unedited ACK after the 12:00Z header: ANSWERED by the REST row' ($txt -match '(?m)^ANSWERED pr=315 by=9711 2026-10-16T13:00:00Z author=layibabalola kind=ACK ask_src=header$') $txt
CheckV1 'l7 SG-15 a green PR MISSING from the state list is read live, and its unanswered owner ask is UNANSWERED (never NOASK)' (($txt -match '(?m)^UNANSWERED pr=317 .* ask_src=comment$') -and $txt -notmatch '(?m)^NOASK pr=317 ') $txt
CheckV1 'l8 SG-16 a green PR read live as CLOSED with an unanswered explicit owner ask is UNANSWERED with state=CLOSED (never an untagged NOASK)' (($txt -match '(?m)^UNANSWERED pr=318 .* state=CLOSED ask_src=comment$') -and $txt -notmatch '(?m)^NOASK pr=318 ') $txt
CheckV1 'l9 SG-16 a green PR read live as CLOSED with no ask is NOASK and still carries state=CLOSED' ($txt -match '(?m)^NOASK pr=319 verdict=merge-when-ci-green state=CLOSED$') $txt

# 19. COS-SCAN-REVIEW-SURFACE-ASK-1 (sol gate key r10 SG-11): owner ACK requests in review bodies, inline review comments and
# review-thread replies are ask sources too (dated by their newest edit); they never answer. Fixture seam: <N>.reviews.json (REST shape,
# reviews use submitted_at; review comments use created_at/updated_at; a PENDING review has no submitted_at and is ignored).
$s1Total = 0; $s1Fail = 0
function CheckS1([string]$Name, [bool]$Ok, [string]$Detail = '') { $script:s1Total++; if (-not $Ok) { $script:s1Fail++ }; Check $Name $Ok $Detail }
function Run-CaseR([string]$Name, [int]$Pr, [string]$Feedback, $Comments, [string]$ReviewsJson) {
    $dir = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $dir "pr-$Pr.md"), $Feedback, $utf8)
    [IO.File]::WriteAllText((Join-Path $dir "$Pr.state.txt"), 'OPEN', $utf8)
    [IO.File]::WriteAllText((Join-Path $dir "$Pr.comments.json"), (ConvertTo-Json -InputObject @($Comments) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $dir "$Pr.reviews.json"), $ReviewsJson, $utf8)
    return Run-Scan -Dir $dir -Name $Name
}
$ack0900 = @((Comment 9801 '2026-10-15T09:00:00Z' 'ACK: plan'))
$r = Run-CaseR 's1-review-body-ask' 401 (Feedback 401 'not-merge-ready') $ack0900 '[{"id":71,"user":{"login":"layibabalola"},"state":"COMMENTED","submitted_at":"2026-10-15T10:00:00Z","body":"ACK required: new blocker in this review"}]'
CheckS1 's1 SG-11 an owner REVIEW BODY asking after the 09:00Z ACK: UNANSWERED ask_src=review' (Has $r '^UNANSWERED pr=401 .* ask_utc=2026-10-15T10:00:00Z .* ask_src=review$') $r.text
$r = Run-CaseR 's2-review-before-ack' 402 (Feedback 402 'not-merge-ready') $ack0900 '[{"id":72,"user":{"login":"layibabalola"},"state":"COMMENTED","submitted_at":"2026-10-15T08:30:00Z","body":"ACK required: earlier review"}]'
CheckS1 's2 an owner review asking BEFORE the 09:00Z ACK: ANSWERED' (Has $r '^ANSWERED pr=402 by=9801 ') $r.text
$r = Run-CaseR 's3-inline-edited' 403 (Feedback 403 'not-merge-ready') $ack0900 '[{"id":73,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:30:00Z","updated_at":"2026-10-15T10:30:00Z","body":"ACK required: inline review comment edited later"}]'
CheckS1 's3 SG-11 an owner INLINE review comment edited at 10:30Z to ask: UNANSWERED ask_utc = the edit time, ask_src=review' (Has $r '^UNANSWERED pr=403 .* ask_utc=2026-10-15T10:30:00Z .* ask_src=review$') $r.text
$r = Run-CaseR 's4-outsider-review' 404 (Feedback 404 'not-merge-ready') $ack0900 '[{"id":74,"user":{"login":"someone-else"},"state":"COMMENTED","submitted_at":"2026-10-15T10:00:00Z","body":"ACK required: outsider"}]'
CheckS1 's4 control: an outside account review asking is not an ask: ANSWERED' (Has $r '^ANSWERED pr=404 by=9801 ') $r.text
$r = Run-CaseR 's5-pending-review' 405 (Feedback 405 'not-merge-ready') $ack0900 '[{"id":75,"user":{"login":"layibabalola"},"state":"PENDING","body":"ACK required: draft nobody can see"}]'
CheckS1 's5 control: a PENDING (unsubmitted) owner review is ignored: ANSWERED' (Has $r '^ANSWERED pr=405 by=9801 ') $r.text
$r = Run-CaseR 's6-review-bad-time' 406 (Feedback 406 'not-merge-ready') $ack0900 '[{"id":76,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:30:00Z","updated_at":"not-a-time","body":"ACK required: x"}]'
CheckS1 's6 a review row with an unparsable updated time: UNKNOWN reason=comments-unparsable, never ANSWERED' ((Has $r '^UNKNOWN pr=406 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=406 ')) $r.text
$r = Run-CaseR 's7-review-ack-is-not-an-answer' 407 (Feedback 407 'not-merge-ready') @() '[{"id":77,"user":{"login":"layibabalola"},"state":"COMMENTED","submitted_at":"2026-10-15T10:00:00Z","body":"ACK: answering in a review"}]'
CheckS1 's7 an ACK posted as a review body does not answer (answers are issue comments only): UNANSWERED' (Has $r '^UNANSWERED pr=407 ') $r.text
# sol gate key r11 SG-12: REST gives a review no edit time, so reviews are read through GraphQL (lastEditedAt). The fixture seam accepts
# the GraphQL answer shape too: {"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":..},"nodes":[..]}}}}}.
$r = Run-CaseR 's8-graphql-edited-review' 408 (Feedback 408 'not-merge-ready') $ack0900 '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false},"nodes":[{"databaseId":78,"author":{"login":"layibabalola"},"state":"COMMENTED","submittedAt":"2026-10-15T08:30:00Z","lastEditedAt":"2026-10-15T11:00:00Z","body":"ACK required: added after the ACK by an edit"}]}}}}}'
CheckS1 's8 SG-12 an owner review SUBMITTED 08:30Z (before the 09:00Z ACK) and EDITED 11:00Z to ask: UNANSWERED ask_utc = the edit time, ask_src=review' (Has $r '^UNANSWERED pr=408 .* ask_utc=2026-10-15T11:00:00Z .* ask_src=review$') $r.text
$r = Run-CaseR 's9-graphql-unedited-review' 409 (Feedback 409 'not-merge-ready') $ack0900 '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false},"nodes":[{"databaseId":79,"author":{"login":"layibabalola"},"state":"COMMENTED","submittedAt":"2026-10-15T08:30:00Z","lastEditedAt":null,"body":"ACK required: before the ACK, never edited"}]}}}}}'
CheckS1 's9 control: an owner review submitted 08:30Z and never edited (lastEditedAt null) is answered by the 09:00Z ACK: ANSWERED' (Has $r '^ANSWERED pr=409 by=9801 ') $r.text
$r = Run-CaseR 's10-graphql-truncated' 410 (Feedback 410 'not-merge-ready') $ack0900 '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":true},"nodes":[]}}}}}'
CheckS1 's10 a GraphQL review list with more pages than one read: UNKNOWN reason=comments-unparsable, never ANSWERED' ((Has $r '^UNKNOWN pr=410 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=410 ')) $r.text
# sol gate key r12 SG-13: a GREEN header (no ask in it) must not hide an owner comment / review ask dated at or before the header time.
$r = Run-CaseR 's11-green-header-same-second-comment' 411 (Feedback 411 'merge-when-ci-green' "Looks good. Nothing further.`n") @((Comment 9811 $reviewed 'ACK required: asked in the same second as the green header')) '[]'
CheckS1 's11 SG-13 green header 08:12:00Z, owner COMMENT ask at the same second, no ACK: UNANSWERED (not NOASK)' (Has $r '^UNANSWERED pr=411 .* ask_src=comment$') $r.text
$r = Run-CaseR 's12-green-header-earlier-review' 412 (Feedback 412 'merge-when-ci-green' "Looks good. Nothing further.`n") @() '[{"id":82,"user":{"login":"layibabalola"},"state":"COMMENTED","submitted_at":"2026-10-15T08:00:00Z","body":"ACK required: review before the green header"}]'
CheckS1 's12 SG-13 green header 08:12:00Z, owner REVIEW ask at 08:00Z, no ACK: UNANSWERED ask_src=review' (Has $r '^UNANSWERED pr=412 .* ask_utc=2026-10-15T08:00:00Z .* ask_src=review$') $r.text
$r = Run-CaseR 's13-green-header-answered' 413 (Feedback 413 'merge-when-ci-green' "Looks good. Nothing further.`n") @((Comment 9813 '2026-10-15T08:00:00Z' 'ACK required: early ask'), (Comment 9814 '2026-10-15T08:05:00Z' 'ACK: plan')) '[]'
CheckS1 's13 control: green header, an owner ask at 08:00Z answered by an ACK at 08:05Z: ANSWERED' (Has $r '^ANSWERED pr=413 by=9814 ') $r.text
$r = Run-CaseR 's14-green-header-no-ask' 414 (Feedback 414 'merge-when-ci-green' "Looks good. Nothing further.`n") @((Comment 9815 '2026-10-15T08:00:00Z' 'Thanks, looks good.')) '[]'
CheckS1 's14 control: green header, an owner comment with no ask text: NOASK' (Has $r '^NOASK pr=414 ') $r.text
Write-Output "S1_ROWS total=$s1Total failed=$s1Fail"

# 20. sol gate key r16 SG-17: on the live path a review read (GraphQL reviews, REST inline comments) that exits non-zero with EMPTY stderr
# was treated as read. -GhExe runs a fake gh (.cmd): pr view -> OPEN, issue comments -> none; graphql / pulls comments per case.
$sg17Root = Join-Path $WorkRoot 'sg17'
$sg17Bus = Join-Path $sg17Root 'bus'
New-Item -ItemType Directory -Path (Join-Path $sg17Bus 'cos-feedback\mlv-app') -Force | Out-Null
& git -C $sg17Bus init -q -b master 2>&1 | Out-Null
foreach ($sn in 330, 331, 332) { [IO.File]::WriteAllText((Join-Path $sg17Bus "cos-feedback\mlv-app\pr-$sn.md"), (Feedback $sn 'merge-when-ci-green' "Looks good.`n"), $utf8) }
& git -C $sg17Bus add cos-feedback 2>&1 | Out-Null
& git -C $sg17Bus -c user.name=t -c user.email=t@example.invalid commit -q -m 'sg17 fixture' 2>&1 | Out-Null
$sg17List = Join-Path $sg17Root 'pr-state.json'
[IO.File]::WriteAllText($sg17List, '[{"number":330,"state":"OPEN"},{"number":331,"state":"OPEN"},{"number":332,"state":"OPEN"}]', $utf8)
$gqlOk = '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false},"nodes":[]}}}}}'
function Sg17Fake([string]$Name, [string]$GqlLine, [string]$PullsLine) {
    $f = Join-Path $sg17Root "$Name.cmd"
    #   was (REST pulls/comments and issue comments): $t = "@echo off`r`nif `"%~1`"==`"pr`" goto view`r`nif `"%~2`"==`"graphql`" goto gql`r`necho %~2| findstr /c:`"/pulls/`" >nul && goto pulls`r`necho [[]]`r`nexit /b 0`r`n:pulls`r`n$PullsLine`r`n:gql`r`n$GqlLine`r`n:view`r`necho {`"state`":`"OPEN`"}`r`nexit /b 0`r`n"
    # COS-SCAN-REST-BUDGET-1: the scanner's live path is GraphQL only now (comments, reviews, reviewThreads), so this fake tells the three GraphQL reads apart by their query text. The assertions of g1-g3 are unchanged:
    # $GqlLine still stands for the REVIEWS read, and $PullsLine (the inline review comments read) now stands for the reviewThreads read (it used to be REST pulls/<n>/comments; the pre-change scanner still gets that answer too).
    $cmtOk = '{"data":{"repository":{"pullRequest":{"state":"OPEN","comments":{"pageInfo":{"hasNextPage":false,"endCursor":null},"nodes":[]}}}}}'
    $thrOk = '{"data":{"repository":{"pullRequest":{"reviewThreads":{"pageInfo":{"hasNextPage":false,"endCursor":null},"nodes":[]}}}}}'
    $thrLine = if ($PullsLine -match '^exit /b [1-9]') { $PullsLine } else { "echo $thrOk`r`nexit /b 0" }
    #   was: $t = "@echo off`r`nif `"%~1`"==`"pr`" goto view`r`nif `"%~2`"==`"graphql`" goto gql0`r`necho %~2| findstr /c:`"/pulls/`" >nul && goto pulls`r`necho [[]]`r`nexit /b 0`r`n:gql0`r`necho %* | findstr /c:`"reviewThreads`" >nul && goto threads`r`necho %* | findstr /c:`"reviews(first`" >nul && goto gql`r`necho $cmtOk`r`nexit /b 0`r`n:threads`r`n$thrLine`r`n:pulls`r`n$PullsLine`r`n:gql`r`n$GqlLine`r`n:view`r`necho {`"state`":`"OPEN`"}`r`nexit /b 0`r`n"
    # COS-SCAN-CACHE-NEVER-STORES-1 r2: a comments read whose query asks for timelineItems gets the same empty connection under that name (a base scanner never asks; it gets $cmtOk as before)
    $cmtTl = $cmtOk.Replace('"comments":', '"timelineItems":')
    $t = "@echo off`r`nif `"%~1`"==`"pr`" goto view`r`nif `"%~2`"==`"graphql`" goto gql0`r`necho %~2| findstr /c:`"/pulls/`" >nul && goto pulls`r`necho [[]]`r`nexit /b 0`r`n:gql0`r`necho %* | findstr /c:`"reviewThreads`" >nul && goto threads`r`necho %* | findstr /c:`"reviews(first`" >nul && goto gql`r`necho %* | findstr /c:`"timelineItems(`" >nul && goto cmttl`r`necho $cmtOk`r`nexit /b 0`r`n:cmttl`r`necho $cmtTl`r`nexit /b 0`r`n:threads`r`n$thrLine`r`n:pulls`r`n$PullsLine`r`n:gql`r`n$GqlLine`r`n:view`r`necho {`"state`":`"OPEN`"}`r`nexit /b 0`r`n"
    [IO.File]::WriteAllText($f, $t, [Text.Encoding]::ASCII)
    return $f
}
$fakeA = Sg17Fake 'gh-graphql-silent-fail' 'exit /b 1' "echo [[]]`r`nexit /b 0"
$fakeB = Sg17Fake 'gh-pulls-silent-fail' "echo $gqlOk`r`nexit /b 0" 'exit /b 1'
$fakeC = Sg17Fake 'gh-all-ok' "echo $gqlOk`r`nexit /b 0" "echo [[]]`r`nexit /b 0"
function Sg17Run([string]$Fake, [int]$Pr) {
    $of = Join-Path $sg17Root "out-$Pr.md"
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $sg17Bus -Ref master -OutFile $of -Repo $repo -PrStateFile $sg17List -GhExe $Fake 2>&1
    return (@($lines) -join "`n")
}
$t17a = Sg17Run $fakeA 330
CheckV1 'g1 SG-17 the GraphQL reviews read fails with EMPTY stderr: UNKNOWN reason=gh-failed reviews, never NOASK' (($t17a -match '(?m)^UNKNOWN pr=330 reason=gh-failed reviews ') -and $t17a -notmatch '(?m)^NOASK pr=330 ') $t17a
$t17b = Sg17Run $fakeB 331
CheckV1 'g2 SG-17 the REST inline review-comments read fails with EMPTY stderr: UNKNOWN reason=gh-failed reviews, never NOASK' (($t17b -match '(?m)^UNKNOWN pr=331 reason=gh-failed reviews ') -and $t17b -notmatch '(?m)^NOASK pr=331 ') $t17b
$t17c = Sg17Run $fakeC 332
CheckV1 'g3 SG-17 control: every read succeeds (no ask anywhere): NOASK, so the fake gh itself works' ($t17c -match '(?m)^NOASK pr=332 verdict=merge-when-ci-green$') $t17c

# 21. COS-SCAN-REST-BUDGET-1 (2026-10-17): the live path reads GitHub through GraphQL only, refuses early below a budget floor, and reports its own API cost.
# A fake gh (a .cmd that starts fake-gh.ps1) answers from response files in $env:COS_FAKE_DIR and logs every call as one line (rate_limit | list | view | rest | comments | reviews | threads | page-thread).
# Run with -ScriptPath <the pre-change scanner> to see every B1 row fail: `B1_ROWS failed` must then equal `total`.
$b1Total = 0; $b1Fail = 0
function CheckB1([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:b1Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [B1] $Name" } else { $script:fail++; $script:b1Fail++; Write-Output "FAIL [B1] $Name :: $Detail" }
}
$b1Root = Join-Path $WorkRoot 'b1'
New-Item -ItemType Directory -Path $b1Root -Force | Out-Null
$fakePs1 = Join-Path $b1Root 'fake-gh.ps1'
$fakeSrc = @'
# fake gh for the COS-SCAN-REST-BUDGET-1 rows: answers from $env:COS_FAKE_DIR, logs one line per call to calls.log there. ASCII only.
$d = $env:COS_FAKE_DIR
$a = @($args)
function Log([string]$s) { Add-Content -LiteralPath (Join-Path $d 'calls.log') -Value $s -Encoding ascii }
# COS-SCAN-CACHE-NEVER-STORES-1 r2: a comments read whose query asks for timelineItems gets the fixture's connection under that name, as GitHub answers it ("comments" -> "timelineItems",
# "Comments" -> "TimelineItems", in text and in raw-byte fixtures alike; nothing else changes). A scanner that asks for comments (base) gets every fixture byte for byte, as before.
$script:tl = $false
function TlBytes([byte[]]$B) {
    if (-not $script:tl) { return , $B }
    $o = [Collections.Generic.List[byte]]::new($B.Length + 64); $i = 0
    $pairs = @(@([Text.Encoding]::ASCII.GetBytes('"comments":'), [Text.Encoding]::ASCII.GetBytes('"timelineItems":')), @([Text.Encoding]::ASCII.GetBytes('"Comments":'), [Text.Encoding]::ASCII.GetBytes('"TimelineItems":')))
    while ($i -lt $B.Length) {
        $hit = $null
        foreach ($pp in $pairs) { $fr = $pp[0]; if ($i + $fr.Length -le $B.Length) { $m = $true; for ($k = 0; $k -lt $fr.Length; $k++) { if ($B[$i + $k] -ne $fr[$k]) { $m = $false; break } }; if ($m) { $hit = $pp; break } } }
        if ($null -ne $hit) { $o.AddRange([byte[]]$hit[1]); $i += $hit[0].Length } else { $o.Add($B[$i]); $i++ }
    }
    return , $o.ToArray()
}
function Reply([string]$name) {
    $f = Join-Path $d $name
    if (Test-Path -LiteralPath "$f.fail") { $t = [IO.File]::ReadAllText("$f.fail"); if ($t) { [Console]::Error.WriteLine($t) }; exit 1 }
    #   was: if (Test-Path -LiteralPath "$f.bytes") { $o = [Console]::OpenStandardOutput(); $b = [IO.File]::ReadAllBytes("$f.bytes"); $o.Write($b, 0, $b.Length); $o.Flush(); exit 0 }
    if (Test-Path -LiteralPath "$f.bytes") { $o = [Console]::OpenStandardOutput(); $b = TlBytes ([IO.File]::ReadAllBytes("$f.bytes")); $o.Write($b, 0, $b.Length); $o.Flush(); exit 0 }   # COS-SCAN-ASK-EDIT-HISTORY-2 r2: raw bytes (an invalid UTF-8 byte reaches the scan as written)
    if (-not (Test-Path -LiteralPath $f)) { [Console]::Error.WriteLine("fake-gh: no fixture $name"); exit 1 }
    #   was: [Console]::Out.Write([IO.File]::ReadAllText($f)); exit 0
    $t = [IO.File]::ReadAllText($f); if ($script:tl) { $t = $t.Replace('"comments":', '"timelineItems":').Replace('"Comments":', '"TimelineItems":') }
    [Console]::Out.Write($t); exit 0
}
if ($a[0] -eq 'api' -and $a[1] -eq 'rate_limit') { Log 'rate_limit'; Reply 'rate_limit.json' }
if ($a[0] -eq 'pr' -and $a[1] -eq 'list') { Log 'list'; Reply 'list.json' }
if ($a[0] -eq 'pr' -and $a[1] -eq 'view') { Log 'view'; [Console]::Out.Write('{"state":"OPEN"}'); exit 0 }
if ($a[0] -eq 'api' -and $a[1] -eq 'graphql') {
    $q = ''; $n = ''; $c = 'first'; $id = ''
    for ($i = 2; $i -lt $a.Count; $i++) {
        if ($a[$i] -like 'query=*') { $q = $a[$i] }
        elseif ($a[$i] -like 'n=*') { $n = $a[$i].Substring(2) }
        elseif ($a[$i] -like 'c=*') { $c = $a[$i].Substring(2) }
        elseif ($a[$i] -like 'id=*') { $id = $a[$i].Substring(3) }
    }
    if ($q -like '*userContentEdits*') { $kind = 'edits'; $key = $id }   # COS-SCAN-ASK-EDIT-HISTORY-1: one comment's edit history (node id)
    elseif ($q -like '*node(id*') { $kind = 'page-thread'; $key = $id }
    elseif ($q -like '*reviewThreads*') { $kind = 'threads'; $key = $n }
    elseif ($q -like '*reviews(first*') { $kind = 'reviews'; $key = $n }
    else { $kind = 'comments'; $key = $n }
    $script:tl = ($kind -ceq 'comments' -and $q.Contains('timelineItems('))   # COS-SCAN-CACHE-NEVER-STORES-1 r2: see TlBytes / Reply
    Log "$kind $key $c"
    $kEsc = $key -creplace '([A-Z])', '^$1'; if (Test-Path -LiteralPath (Join-Path $d "$kind.$kEsc.$c.json")) { Reply "$kind.$kEsc.$c.json" }   # r2: a case-exact fixture name (^ before each capital) for keys that differ only in case
    Reply "$kind.$key.$c.json"
}
Log ('rest ' + ($a -join ' '))
[Console]::Out.Write('[[]]'); exit 0
'@
[IO.File]::WriteAllText($fakePs1, $fakeSrc, [Text.Encoding]::ASCII)
$fakeCmd = Join-Path $b1Root 'fake-gh.cmd'
[IO.File]::WriteAllText($fakeCmd, "@echo off`r`npwsh -NoProfile -NonInteractive -File `"$fakePs1`" %*`r`nexit /b %errorlevel%`r`n", [Text.Encoding]::ASCII)
function GN([long]$Id, [string]$Created, [string]$Body, [string]$Login = 'layibabalola', [string]$Edited = '') {
    return [ordered]@{ databaseId = $Id; author = [ordered]@{ login = $Login }; createdAt = $Created; lastEditedAt = $(if ($Edited) { $Edited } else { $null }); body = $Body }
}
function GRev([long]$Id, [string]$Submitted, [string]$Body, [string]$Login = 'layibabalola') {
    return [ordered]@{ databaseId = $Id; author = [ordered]@{ login = $Login }; state = 'COMMENTED'; submittedAt = $Submitted; lastEditedAt = $null; body = $Body }
}
function GPage($Nodes, [bool]$Next = $false, $End = $null) { return [ordered]@{ pageInfo = [ordered]@{ hasNextPage = $Next; endCursor = $End }; nodes = @($Nodes) } }
function GThread([string]$Id, $Nodes, [bool]$Next = $false, $End = $null) { return [ordered]@{ id = $Id; comments = (GPage $Nodes $Next $End) } }
function GConn([string]$Field, $Nodes, [bool]$Next = $false, $End = $null, [string]$State = '', [switch]$RawNodes) {
    $prn = [ordered]@{}
    if ($State) { $prn.state = $State }
    $prn[$Field] = (GPage $Nodes $Next $End)
    return (ConvertTo-Json -InputObject ([ordered]@{ data = [ordered]@{ repository = [ordered]@{ pullRequest = $prn } } }) -Depth 12 -Compress)
}
function GNodePage($Nodes, [bool]$Next = $false, $End = $null) {
    return (ConvertTo-Json -InputObject ([ordered]@{ data = [ordered]@{ node = [ordered]@{ comments = (GPage $Nodes $Next $End) } } }) -Depth 12 -Compress)
}
# (not FW: that is an alias of Format-Wide and beats a function of the same name)
#   was: function PutFx([string]$Dir, [string]$Name, [string]$Text) { [IO.File]::WriteAllText((Join-Path $Dir $Name), $Text, $utf8) }
# COS-SCAN-ASK-EDIT-HISTORY-2 r2 fix 1 (adversary e7c12180 A3): the live edits query selects the node id and GitHub always answers it, so an EditsJson answer for edits.<node id>.first.json gets
# "id":"<node id>" as its first node field, as GitHub would send it. A row that needs an answer WITHOUT the id writes text that does not start with {"data":{"node":{"databaseId" (a leading space).
function PutFx([string]$Dir, [string]$Name, [string]$Text) {
    $pm = [regex]::Match($Name, '\Aedits\.([A-Za-z0-9_^-]+)\.first\.json\z')
    if ($pm.Success -and $Text.StartsWith('{"data":{"node":{"databaseId"', [StringComparison]::Ordinal)) { $Text = '{"data":{"node":{"id":"' + ($pm.Groups[1].Value -replace '\^', '') + '",' + $Text.Substring('{"data":{"node":{'.Length) }
    [IO.File]::WriteAllText((Join-Path $Dir $Name), $Text, $utf8)
}
function FakeStd([string]$Dir, [int]$N, $Comments = @(), $Reviews = @(), $Threads = @(), [string]$State = 'OPEN') {
    PutFx $Dir "comments.$N.first.json" (GConn 'comments' $Comments $false $null $State)
    PutFx $Dir "reviews.$N.first.json" (GConn 'reviews' $Reviews)
    PutFx $Dir "threads.$N.first.json" (GConn 'reviewThreads' $Threads)
}
function FakeRate([string]$Dir, [long]$Core, [long]$Gql) {
    PutFx $Dir 'rate_limit.json' ('{"resources":{"core":{"limit":5000,"remaining":' + $Core + ',"reset":0},"graphql":{"limit":5000,"remaining":' + $Gql + ',"reset":0}}}')
}
function New-FakeDir([string]$Name) { $d = Join-Path $b1Root "fake-$Name"; New-Item -ItemType Directory -Path $d -Force | Out-Null; return $d }
# One throwaway bus (git) holding a pr-<N>.md per PR (verdict not-merge-ready, header time 08:12Z; $BodyFor[<N>] replaces the body), the scanner run through the fake gh with every PR listed OPEN.
function Run-Live([string]$Name, [int[]]$Prs, [string]$FakeDir, [string[]]$Extra = @(), [hashtable]$BodyFor = @{}, [hashtable]$StateFor = @{}, [int[]]$ThreadOnly = @()) {   # $ThreadOnly (COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1): PR numbers listed OPEN in the PR-state list with NO bus file
    $dir = Join-Path $b1Root $Name
    $bus2 = Join-Path $dir 'bus'
    New-Item -ItemType Directory -Path (Join-Path $bus2 'cos-feedback\mlv-app') -Force | Out-Null
    & git -C $bus2 init -q -b master 2>&1 | Out-Null
    foreach ($p in $Prs) {
        $bd = if ($BodyFor.ContainsKey($p)) { [string]$BodyFor[$p] } else { "Review body.`n" }
        [IO.File]::WriteAllText((Join-Path $bus2 "cos-feedback\mlv-app\pr-$p.md"), (Feedback $p 'not-merge-ready' $bd), $utf8)
    }
    & git -C $bus2 add cos-feedback 2>&1 | Out-Null
    & git -C $bus2 -c user.name=t -c user.email=t@example.invalid commit -q -m 'b1 fixture' 2>&1 | Out-Null
    $list = Join-Path $dir 'list.json'
    [IO.File]::WriteAllText($list, ('[' + ((@($Prs) + @($ThreadOnly) | ForEach-Object { '{"number":' + $_ + ',"state":"' + $(if ($StateFor.ContainsKey($_)) { $StateFor[$_] } else { 'OPEN' }) + '"}' }) -join ',') + ']'), $utf8)
    $env:COS_FAKE_DIR = $FakeDir
    $of = Join-Path $dir 'out.md'
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus2 -Ref master -OutFile $of -Repo $repo -PrStateFile $list -GhExe $fakeCmd @Extra 2>&1
    $code = $LASTEXITCODE
    $env:COS_FAKE_DIR = ''
    $lf = Join-Path $FakeDir 'calls.log'
    $log = @(if (Test-Path -LiteralPath $lf) { Get-Content -LiteralPath $lf })   # @(if ...) keeps a one-line log an array (an if-expression result would unroll to a string)
    return @{ exit = $code; lines = @($lines | ForEach-Object { "$_" }); text = (@($lines) -join "`n"); log = $log }
}
$ack0900b = GN 9701 '2026-10-15T09:00:00Z' 'ACK: plan'

# 21a. (i) the GraphQL budget is below the floor: refuse before any per-PR call
$fd = New-FakeDir 'a-floor'; FakeRate $fd 4000 7; FakeStd $fd 501 @($ack0900b)
$r = Run-Live 'b1a-floor' @(501) $fd
CheckB1 'i1 GraphQL remaining 7 < floor 100: scan-level UNKNOWN pr=- reason=rate-limit with the numbers, exit 20' ((Has $r '^UNKNOWN pr=- reason=rate-limit graphql_remaining=7 floor=100 rest_core_remaining=4000$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
CheckB1 'i2 the PR that needed a live read is UNKNOWN reason=rate-limit (with header_pr), never ANSWERED / UNANSWERED / NOASK' ((Has $r '^UNKNOWN pr=501 reason=rate-limit header_pr=501$') -and -not (Has $r '^(ANSWERED|UNANSWERED|NOASK) ')) $r.text
CheckB1 'i3 NO per-PR call was made: the only gh call is rate_limit' (($r.log.Count -eq 1) -and $r.log[0] -eq 'rate_limit') ($r.log -join ' | ')
CheckB1 'i4 the SCAN header carries the budget and the cost (0 GraphQL calls, 1 rate_limit call)' (Has $r '^SCAN bus_ref=master bus_commit=[0-9a-f]{8} committed=\S+ at=\S+;rest_core=4000/5000;graphql=7/5000;floor=100;calls_rest_core=0;calls_graphql=0;calls_by_kind=list:0,comments:0,reviews:0,threads:0,pages:0;calls_rate_limit=1 files=1$') $r.text
CheckB1 'i5 the footer counts the scan-level row and the PR row (unknown=2)' (Has $r '^COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=2$') $r.text
# 21b. REST core exhausted (the 2026-10-17 03:38Z incident), GraphQL healthy: the scan works and makes no REST call
$fd = New-FakeDir 'b-restzero'; FakeRate $fd 0 5000; FakeStd $fd 502 @((GN 9702 '2026-10-15T09:00:00Z' 'ACK: plan'))
$r = Run-Live 'b1b-restzero' @(502) $fd
CheckB1 'j1 REST core 0/5000, GraphQL 5000/5000: the scan still answers (ANSWERED by the GraphQL comment id), exit 0' ((Has $r '^ANSWERED pr=502 by=9702 2026-10-15T09:00:00Z author=layibabalola kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
CheckB1 'j2 zero REST and zero gh pr view calls: the log is rate_limit, comments, reviews, threads' (($r.log -join ',') -eq 'rate_limit,comments 502 first,reviews 502 first,threads 502 first') ($r.log -join ' | ')
CheckB1 'j3 the header reports the budget and the scan''s own cost by kind (3 GraphQL calls)' (Has $r '^SCAN bus_ref=master bus_commit=[0-9a-f]{8} committed=\S+ at=\S+;rest_core=0/5000;graphql=5000/5000;floor=100;calls_rest_core=0;calls_graphql=3;calls_by_kind=list:0,comments:1,reviews:1,threads:1,pages:0;calls_rate_limit=1 files=1$') $r.text
$hdrLine = @($r.lines | Where-Object { $_ -match '^SCAN ' })[0]
CheckB1 'j4 merge-gate digest safety: Get-MergeGateScanDigest strips exactly \sat=\S+, and after that strip the header carries no budget or cost text (it changes every run)' (([string]$hdrLine -replace '\sat=\S+', '') -notmatch 'rest_core|graphql|calls_|floor=') $hdrLine
# 21c. -GraphqlFloor overrides the computed floor
$fd = New-FakeDir 'c-floor-high'; FakeRate $fd 5000 150; FakeStd $fd 503 @((GN 9703 '2026-10-15T09:00:00Z' 'ACK: plan'))
$r = Run-Live 'b1c-floor-high' @(503) $fd @('-GraphqlFloor', '200')
CheckB1 'k1 -GraphqlFloor 200 with 150 left: refused (floor=200 in the row), exit 20, only rate_limit called' ((Has $r '^UNKNOWN pr=- reason=rate-limit graphql_remaining=150 floor=200 ') -and $r.exit -eq 20 -and $r.log.Count -eq 1) "exit=$($r.exit) $($r.text)"
$fd = New-FakeDir 'c-floor-low'; FakeRate $fd 5000 150; FakeStd $fd 504 @((GN 9704 '2026-10-15T09:00:00Z' 'ACK: plan'))
$r = Run-Live 'b1c-floor-low' @(504) $fd @('-GraphqlFloor', '100')
CheckB1 'k2 -GraphqlFloor 100 with 150 left: not refused, ANSWERED, exit 0' ((Has $r '^ANSWERED pr=504 by=9704 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# 21d. an unreadable rate_limit answer does not refuse (the per-PR reads still fail closed on their own)
$fd = New-FakeDir 'd-nobudget'; FakeStd $fd 505 @((GN 9705 '2026-10-15T09:00:00Z' 'ACK: plan'))
$r = Run-Live 'b1d-nobudget' @(505) $fd
CheckB1 'l1 rate_limit unreadable: the scan goes on (ANSWERED) and the header says rest_core=unknown;graphql=unknown' ((Has $r '^ANSWERED pr=505 by=9705 ') -and (Has $r ';rest_core=unknown;graphql=unknown;floor=100;') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# 21d2. the floor is sized by the PRs that need a live read, not by the bus file count (the live bus holds ~185 files, ~25 of them open PRs)
$fd = New-FakeDir 'd2-many-open'; FakeRate $fd 5000 120
$r = Run-Live 'b1d2-many-open' (601..620) $fd
CheckB1 'n1 20 open PRs need 3 x 20 + 1 = 61 calls: floor = 2 x 61 = 122 > 120 left: refused with floor=122, exit 20, only rate_limit called' ((Has $r '^UNKNOWN pr=- reason=rate-limit graphql_remaining=120 floor=122 ') -and $r.exit -eq 20 -and $r.log.Count -eq 1) "exit=$($r.exit) $($r.text)"
$fd = New-FakeDir 'd3-mostly-merged'; FakeRate $fd 5000 120
$stMerged = @{}; foreach ($mn in 631..645) { $stMerged[$mn] = 'MERGED' }
foreach ($mn in 646..650) { FakeStd $fd $mn @((GN (9000 + $mn) '2026-10-15T09:00:00Z' 'ACK: plan')) }
$r = Run-Live 'b1d3-mostly-merged' (631..650) $fd @() @{} $stMerged
CheckB1 'n2 the same 120 left, but 15 of the 20 PRs are MERGED with no explicit ask (no live read): L = 5, floor = 100, NOT refused: the 5 open PRs are ANSWERED, the 15 merged are NOASK, exit 0' (((@($r.lines | Where-Object { $_ -match '^ANSWERED pr=64[6-9]|^ANSWERED pr=650' }).Count) -eq 5) -and (@($r.lines | Where-Object { $_ -match '^NOASK pr=6(3[1-9]|4[0-5]) .* state=MERGED$' }).Count) -eq 15 -and $r.exit -eq 0 -and (Has $r ';floor=100;')) "exit=$($r.exit) $($r.text)"
CheckB1 'n3 only the 5 open PRs were read live: 15 GraphQL calls + rate_limit, no REST' (($r.log.Count -eq 16) -and (@($r.log | Where-Object { $_ -match '^(rest|view)' }).Count -eq 0)) ($r.log -join ' | ')
# 21e. (ii) truncated connections, (iii) a failed call for one PR only, and the GraphQL data mapped to the same verdicts as the REST data
$fd = New-FakeDir 'e-big'; FakeRate $fd 5000 5000
$bodyMerged = "Reply ACK: <plan or ETA>.`n"
# 511 comments say hasNextPage with no cursor (the ACK on page 1 would read ANSWERED if the truncation were ignored)
PutFx $fd 'comments.511.first.json' (GConn 'comments' @((GN 9511 '2026-10-15T09:00:00Z' 'ACK: plan')) $true $null 'OPEN')
# 512 comments paginated: page 1 holds nothing, page c1 holds the ACK
FakeStd $fd 512 @(); PutFx $fd 'comments.512.first.json' (GConn 'comments' @() $true 'c1' 'OPEN'); PutFx $fd 'comments.512.c1.json' (GConn 'comments' @((GN 9512 '2026-10-15T09:00:00Z' 'ACK: plan')) $false $null 'OPEN')
# 513 reviews: hasNextPage and the next page repeats the same cursor (no further page)
FakeStd $fd 513 @($ack0900b); PutFx $fd 'reviews.513.first.json' (GConn 'reviews' @() $true 'r1'); PutFx $fd 'reviews.513.r1.json' (GConn 'reviews' @() $true 'r1')
# 514 reviewThreads: hasNextPage and the next page cannot be read
FakeStd $fd 514 @($ack0900b); PutFx $fd 'threads.514.first.json' (GConn 'reviewThreads' @((GThread 't14' @())) $true 't1')
# 515 a thread whose comments continue on a second page that holds an owner ask
FakeStd $fd 515 @($ack0900b) @() @((GThread 't5' @((GN 9515 '2026-10-15T08:30:00Z' 'looks fine')) $true 'k1')); PutFx $fd 'page-thread.t5.k1.json' (GNodePage @((GN 9516 '2026-10-15T10:00:00Z' 'ACK required: new blocker')) $false $null)
# 516 a thread whose comments say hasNextPage with no cursor
FakeStd $fd 516 @($ack0900b) @() @((GThread 't6' @() $true $null))
# 517 the comments call fails (HTTP 502), 518 is healthy: the failure is for 517 only
FakeStd $fd 517 @($ack0900b); PutFx $fd 'comments.517.first.json.fail' 'HTTP 502: Bad Gateway'
FakeStd $fd 518 @((GN 9518 '2026-10-15T09:00:00Z' 'ACK: plan'))
# 519 the reviews call fails with EMPTY stderr
FakeStd $fd 519 @($ack0900b); PutFx $fd 'reviews.519.first.json.fail' ''
# 520 an owner comment created 08:00Z and EDITED 15:00Z to carry the ask; 521 an owner review ask at 10:00Z after the 09:00Z ACK; 522 an owner thread comment edited 10:30Z
FakeStd $fd 520 @((GN 9520 '2026-10-15T08:00:00Z' 'ACK required: new blocker' 'layibabalola' '2026-10-15T15:00:00Z'))
FakeStd $fd 521 @($ack0900b) @((GRev 9521 '2026-10-15T10:00:00Z' 'ACK required: new blocker in this review'))
FakeStd $fd 522 @($ack0900b) @() @((GThread 't22' @((GN 9522 '2026-10-15T08:30:00Z' 'ACK required: inline' 'layibabalola' '2026-10-15T10:30:00Z'))))
# 523 an outsider ACK at 09:00Z then the owner's at 10:00Z; 524 the PR is MERGED on GitHub and its bus file holds an explicit ask
FakeStd $fd 523 @((GN 9523 '2026-10-15T09:00:00Z' 'ACK: whatever' 'outside-contributor'), (GN 9524 '2026-10-15T10:00:00Z' 'ACK: plan'))
FakeStd $fd 524 @() @() @() 'MERGED'
$r = Run-Live 'b1e-big' (511..524) $fd @() @{ 524 = $bodyMerged }
CheckB1 'm1 (ii) comments connection with hasNextPage and no cursor: UNKNOWN reason=gh-truncated comments (with header_pr), never ANSWERED' ((Has $r '^UNKNOWN pr=511 reason=gh-truncated comments hasNextPage but no further page \(cursor ''''\) header_pr=511$') -and -not (Has $r '^(ANSWERED|NOASK) pr=511 ')) $r.text
CheckB1 'm2 comments paginated by endCursor: the ACK on the second page answers (ANSWERED by its databaseId)' (Has $r '^ANSWERED pr=512 by=9512 2026-10-15T09:00:00Z author=layibabalola kind=ACK ask_src=header$') $r.text
CheckB1 'm3 (ii) reviews connection whose next page repeats its cursor: UNKNOWN reason=gh-truncated reviews, never ANSWERED' ((Has $r '^UNKNOWN pr=513 reason=gh-truncated reviews reviews: hasNextPage but no further page \(cursor ''r1''\) header_pr=513$') -and -not (Has $r '^(ANSWERED|NOASK) pr=513 ')) $r.text
CheckB1 'm4 (ii) reviewThreads connection whose next page cannot be read: UNKNOWN, never ANSWERED' ((Has $r '^UNKNOWN pr=514 reason=gh-failed reviews ') -and -not (Has $r '^(ANSWERED|NOASK) pr=514 ')) $r.text
CheckB1 'm5 review-thread comments paginated through the thread node: the owner ask on page 2 makes the PR UNANSWERED ask_src=review' (Has $r '^UNANSWERED pr=515 head=01234567 ask_utc=2026-10-15T10:00:00Z deadline=2026-10-16T10:00:00Z verdict=not-merge-ready ask_src=review$') $r.text
CheckB1 'm6 (ii) thread comments with hasNextPage and no cursor: UNKNOWN reason=gh-truncated reviews, never ANSWERED' ((Has $r '^UNKNOWN pr=516 reason=gh-truncated reviews thread comments: hasNextPage but no further page \(cursor ''''\) header_pr=516$') -and -not (Has $r '^(ANSWERED|NOASK) pr=516 ')) $r.text
CheckB1 'm7 (iii) a failed GraphQL call for PR 517 (HTTP 502): UNKNOWN for 517 only' ((Has $r '^UNKNOWN pr=517 reason=gh-failed comments HTTP 502: Bad Gateway header_pr=517$') -and -not (Has $r '^(ANSWERED|NOASK|UNANSWERED) pr=517 ')) $r.text
CheckB1 'm8 (iii) the PR after it (518) is still read and ANSWERED, and the scan exits 20 because of the UNKNOWN rows' ((Has $r '^ANSWERED pr=518 by=9518 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
CheckB1 'm9 (iii) a reviews call that fails with EMPTY stderr is UNKNOWN (no-diagnostic), never NOASK' ((Has $r '^UNKNOWN pr=519 reason=gh-failed reviews reviews: no-diagnostic \(non-zero exit, empty stderr\)$') -and -not (Has $r '^(ANSWERED|NOASK) pr=519 ')) $r.text
CheckB1 'm10 an owner comment created 08:00Z and edited 15:00Z (GraphQL lastEditedAt) is an ask dated by the edit: UNANSWERED ask_src=comment' (Has $r '^UNANSWERED pr=520 .* ask_utc=2026-10-15T15:00:00Z .* ask_src=comment$') $r.text
CheckB1 'm11 an owner REVIEW body ask at 10:00Z after the 09:00Z ACK (GraphQL reviews): UNANSWERED ask_src=review' (Has $r '^UNANSWERED pr=521 .* ask_utc=2026-10-15T10:00:00Z .* ask_src=review$') $r.text
CheckB1 'm12 an owner review-thread comment edited 10:30Z (GraphQL reviewThreads): UNANSWERED ask_utc = the edit, ask_src=review' (Has $r '^UNANSWERED pr=522 .* ask_utc=2026-10-15T10:30:00Z .* ask_src=review$') $r.text
CheckB1 'm13 an outsider ACK is ignored and the owner ACK answers (author comes from author.login)' (Has $r '^ANSWERED pr=523 by=9524 2026-10-15T10:00:00Z author=layibabalola kind=ACK ask_src=header$') $r.text
CheckB1 'm14 the PR state comes from the GraphQL answer (MERGED), not from the state list (OPEN): UNANSWERED state=MERGED' (Has $r '^UNANSWERED pr=524 .* verdict=not-merge-ready state=MERGED ask_src=\S+$') $r.text
CheckB1 'm15 the footer counts every row: unanswered=5 answered=3 skipped=0 unknown=6' (Has $r '^COS_OPEN_ASKS unanswered=5 answered=3 skipped=0 unknown=6$') $r.text
#   was: CheckB1 'm16 the whole 14-PR scan made no REST and no gh pr view call' (@($r.log | Where-Object { $_ -match '^(rest|view) ' -or $_ -eq 'view' }).Count -eq 0) ($r.log -join ' | ')
#   was: CheckB1 'm17 ...' (Has $r ';calls_rest_core=0;calls_graphql=40;calls_by_kind=list:0,comments:14,reviews:12,threads:10,pages:4;calls_rate_limit=1 files=14$') $r.text
# COS-SCAN-REST-BUDGET-1 r3 (keys luna r2 + fable r2): a live read whose comments connection is EMPTY is now cross-checked ONCE against REST (`api --paginate --slurp -X GET
# repos/<repo>/issues/<N>/comments -f per_page=100`, kind rest_check, counted in calls_rest_core and as `,rest_check:<n>` in calls_by_kind). That is the ONE REST call the scan may make;
# m16 / m17 / p allow exactly it (0 of them on a pre-r3 scanner, so these rows hold on both). Test-CosScanBudget.ps1 rows e1-e13 test the check itself.
$rcRx = '^rest api --paginate --slurp -X GET repos/[^/ ]+/[^/ ]+/issues/[0-9]+/comments -f per_page=100$'
$rcN = @($r.log | Where-Object { $_ -match $rcRx }).Count
CheckB1 'm16 the whole 14-PR scan made no gh pr view call and no REST call other than the r3 comment cross-check of an empty comments connection' (@($r.log | Where-Object { ($_ -match '^(rest|view) ' -or $_ -eq 'view') -and $_ -notmatch $rcRx }).Count -eq 0) ($r.log -join ' | ')
CheckB1 'm17 the scan reports its own cost by kind: 40 GraphQL calls (comments 14, reviews 12, threads 10, follow-up pages 4), 1 rate_limit call, and the r3 REST cross-checks it made' (Has $r ";calls_rest_core=$rcN;calls_graphql=40;calls_by_kind=list:0,comments:14,reviews:12,threads:10,pages:4$(if ($rcN -gt 0) { ",rest_check:$rcN" });calls_rate_limit=1 files=14$") "rest_checks=$rcN $($r.text)"
Write-Output "B1_ROWS total=$b1Total failed=$b1Fail"

# 22. COS-HEADER-AHEAD-OF-ASK-COMMENT-1 r1: the bus header `asks: <pr url>#issuecomment-<id>` names the owner comment that IS the ask; when that comment is older than the header's reviewed_utc the ask time is the comment's created_at
# (the header is written minutes after the ask was posted, so an ACK posted in between used to read as older than the ask: false UNANSWERED on #468 r10, #465 r7, #470). CheckH1 rows pass only on the scanner with this fix: run with -ScriptPath <orig copy> and `H1_ROWS failed` must equal the rows that assert the shape.
$h1Total = 0; $h1Fail = 0
function CheckH1([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:h1Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [H1] $Name" } else { $script:fail++; $script:h1Fail++; Write-Output "FAIL [H1] $Name :: $Detail" }
}
function FeedbackAsks([int]$Pr, [string]$Reviewed, [string]$Asks) { return (Feedback $Pr 'not-merge-ready' "Review body.`n" $Reviewed).Replace("`n`n# CoS feedback", "`nasks: $Asks`n`n# CoS feedback") }
$prUrl = 'https://github.com/SuperDimensionalSpaceFortress/MLV-App/pull'
$cosAsk = 'Chief of Staff: please reply on this thread with ACK: <plan or ETA> or DISTINGUISH: <reason>.'
# a1: the #468 r10 shape: header 05:10:00Z, ask comment 6229932661 at 05:02:57Z, ACK 6229961676 at 05:05:46Z (between the two)
$r = Run-Case 'h1a-468-shape' 601 (FeedbackAsks 601 '2026-10-17T05:10:00Z' "$prUrl/601#issuecomment-6229932661") @((Comment 6229932661 '2026-10-17T05:02:57Z' $cosAsk), (Comment 6229961676 '2026-10-17T05:05:46Z' 'ACK: plan, r10 comment fix lands in r11')) 'OPEN'
CheckH1 'a1 the #468 r10 shape (header 05:10:00Z, ask comment 05:02:57Z, ACK 05:05:46Z): ANSWERED by the ACK, ask_src=header, exit 0' ((Has $r '^ANSWERED pr=601 by=6229961676 2026-10-17T05:05:46Z author=layibabalola kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# a2: the #465 r7 shape: header 05:15:00Z, ask comment 6229948336 at 05:04:23Z, ACK 6230033873 at 05:13:52Z
$r = Run-Case 'h1b-465-shape' 602 (FeedbackAsks 602 '2026-10-17T05:15:00Z' "$prUrl/602#issuecomment-6229948336") @((Comment 6229948336 '2026-10-17T05:04:23Z' $cosAsk), (Comment 6230033873 '2026-10-17T05:13:52Z' 'ACK: plan, r7 evidence in r8')) 'OPEN'
CheckH1 'a2 the #465 r7 shape (header 05:15:00Z, ask comment 05:04:23Z, ACK 05:13:52Z): ANSWERED, exit 0' ((Has $r '^ANSWERED pr=602 by=6230033873 2026-10-17T05:13:52Z author=layibabalola kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# a3: the #470 shape: header 07:46:00Z, ask comment 6231352195 at 07:45:02Z, ACK 6231359227 at 07:45:52Z (8 s before the header)
$r = Run-Case 'h1c-470-shape' 603 (FeedbackAsks 603 '2026-10-17T07:46:00Z' "$prUrl/603#issuecomment-6231352195") @((Comment 6231352195 '2026-10-17T07:45:02Z' $cosAsk), (Comment 6231359227 '2026-10-17T07:45:52Z' 'ACK: plan, concern channel r2')) 'OPEN'
CheckH1 'a3 the #470 shape (header 07:46:00Z, ask comment 07:45:02Z, ACK 07:45:52Z): ANSWERED, exit 0' ((Has $r '^ANSWERED pr=603 by=6231359227 2026-10-17T07:45:52Z author=layibabalola kind=ACK ask_src=header$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# a4 control: an ACK BEFORE the ask comment answers nothing; the ask time is now the comment's time (05:02:57Z), not the header's (05:10:00Z)
$r = Run-Case 'h1d-ack-before-ask' 604 (FeedbackAsks 604 '2026-10-17T05:10:00Z' "$prUrl/604#issuecomment-6229932661") @((Comment 6229900000 '2026-10-17T05:01:00Z' 'ACK: plan for the previous round'), (Comment 6229932661 '2026-10-17T05:02:57Z' $cosAsk)) 'OPEN'
Check 'a4 control: an ACK posted before the ask comment leaves it UNANSWERED (exit 10)' ((Has $r '^UNANSWERED pr=604 ') -and -not (Has $r '^ANSWERED pr=604 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
CheckH1 'a4 the ask time is min(header, ask comment) = the comment''s created_at: ask_utc=05:02:57Z, deadline +24h, ask_src=header' (Has $r '^UNANSWERED pr=604 head=01234567 ask_utc=2026-10-17T05:02:57Z deadline=2026-10-18T05:02:57Z verdict=not-merge-ready ask_src=header$') $r.text
# a5 MG-05 guard: a header dated in the FUTURE against the scan clock never moves earlier (a forged future header must not turn an ask into ANSWERED); the ask stays at the header time, so nothing posted so far answers it
$nowU = [datetime]::UtcNow; $fmtU = "yyyy-MM-dd'T'HH:mm:ss'Z'"
$futHdr = $nowU.AddHours(2).ToString($fmtU); $askAt = $nowU.AddMinutes(-90).ToString($fmtU); $ackAt = $nowU.AddMinutes(-60).ToString($fmtU)
$r = Run-Case 'h1e-future-header' 605 (FeedbackAsks 605 $futHdr "$prUrl/605#issuecomment-6300000001") @((Comment 6300000001 $askAt $cosAsk), (Comment 6300000002 $ackAt 'ACK: plan')) 'OPEN'
Check 'a5 MG-05 a header dated 2 h in the future with a resolvable ask comment and a later ACK: still UNANSWERED (exit 10), never ANSWERED' ((Has $r '^UNANSWERED pr=605 ') -and -not (Has $r '^ANSWERED pr=605 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
Check 'a5 MG-05 the future header time stays the ask time (ask_utc = the header)' (Has $r "^UNANSWERED pr=605 head=01234567 ask_utc=$futHdr ") $r.text
# a6 the ask comment must be the OWNER's: an outsider's comment named in asks: is not trusted to date the ask, so the header time stays and the ACK before the header does not answer
$r = Run-Case 'h1f-outsider-ask' 606 (FeedbackAsks 606 '2026-10-17T05:10:00Z' "$prUrl/606#issuecomment-6229932661") @((Comment 6229932661 '2026-10-17T05:02:57Z' $cosAsk 'outside-contributor'), (Comment 6229961676 '2026-10-17T05:05:46Z' 'ACK: plan')) 'OPEN'
Check 'a6 an asks: URL naming an OUTSIDER comment does not resolve: UNANSWERED at the header time 05:10:00Z (as before)' ((Has $r '^UNANSWERED pr=606 head=01234567 ask_utc=2026-10-17T05:10:00Z .* ask_src=header$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# a7 an asks: URL for ANOTHER PR does not resolve here even when the comment id exists in this PR's thread
$r = Run-Case 'h1g-other-pr-url' 607 (FeedbackAsks 607 '2026-10-17T05:10:00Z' "$prUrl/999#issuecomment-6229932661") @((Comment 6229932661 '2026-10-17T05:02:57Z' $cosAsk), (Comment 6229961676 '2026-10-17T05:05:46Z' 'ACK: plan')) 'OPEN'
Check 'a7 an asks: URL naming another PR (#999) does not resolve: UNANSWERED at the header time (as before)' ((Has $r '^UNANSWERED pr=607 head=01234567 ask_utc=2026-10-17T05:10:00Z .* ask_src=header$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# a8 `asks: none` and a comment id that is not in the thread (deleted) are unresolvable: today's behaviour
$r = Run-Case 'h1h-asks-none' 608 (FeedbackAsks 608 '2026-10-17T05:10:00Z' 'none') @((Comment 6229961676 '2026-10-17T05:05:46Z' 'ACK: plan')) 'OPEN'
Check 'a8 asks: none: UNANSWERED at the header time (as before)' ((Has $r '^UNANSWERED pr=608 head=01234567 ask_utc=2026-10-17T05:10:00Z .* ask_src=header$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'h1i-comment-gone' 609 (FeedbackAsks 609 '2026-10-17T05:10:00Z' "$prUrl/609#issuecomment-6229932661") @((Comment 6229961676 '2026-10-17T05:05:46Z' 'ACK: plan')) 'OPEN'
Check 'a8 an asks: comment id absent from the thread (deleted): UNANSWERED at the header time (as before)' ((Has $r '^UNANSWERED pr=609 head=01234567 ask_utc=2026-10-17T05:10:00Z .* ask_src=header$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# a9 an ask comment EDITED (updated_at 05:20Z) after the ACK (05:05:46Z): the min() uses created_at only, so the edit still re-opens the ask through the SG-10 loop (ask_src=comment, ask_utc = the edit)
$cEd = [ordered]@{ id = 6229932661; user = [ordered]@{ login = 'layibabalola' }; created_at = '2026-10-17T05:02:57Z'; updated_at = '2026-10-17T05:20:00Z'; body = $cosAsk }
$r = Run-Case 'h1j-edited-ask' 610 (FeedbackAsks 610 '2026-10-17T05:10:00Z' "$prUrl/610#issuecomment-6229932661") @($cEd, (Comment 6229961676 '2026-10-17T05:05:46Z' 'ACK: plan')) 'OPEN'
Check 'a9 an ask comment EDITED at 05:20Z after the ACK still re-opens the ask (SG-10 edit rule kept): UNANSWERED ask_utc=05:20:00Z ask_src=comment' ((Has $r '^UNANSWERED pr=610 head=01234567 ask_utc=2026-10-17T05:20:00Z .* ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
Write-Output "H1_ROWS total=$h1Total failed=$h1Fail"

# 23. COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2: Dot's advisory records have no `key: value` header (7 bus files were UNKNOWN reason=no-header on 2026-11-04). CheckN1 rows pass only on the scanner that reads them:
# run with -ScriptPath <pre-fix copy> and `N1_ROWS failed` must equal the rows that assert the new behaviour. Texts are trimmed copies of the real #742 / #733 records (comment ids and times as observed).
$n1Total = 0; $n1Fail = 0
function CheckN1([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:n1Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [N1] $Name" } else { $script:fail++; $script:n1Fail++; Write-Output "FAIL [N1] $Name :: $Detail" }
}
function Run-NH([string]$Name, [int]$Pr, [string]$Feedback, $Comments, [string]$Committed = '') {
    $dir = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $dir "pr-$Pr.md"), $Feedback, $utf8)
    [IO.File]::WriteAllText((Join-Path $dir "$Pr.state.txt"), 'OPEN', $utf8)
    [IO.File]::WriteAllText((Join-Path $dir "$Pr.comments.json"), (ConvertTo-Json -InputObject @($Comments) -Depth 6), $utf8)
    if ($Committed) { [IO.File]::WriteAllText((Join-Path $dir "$Pr.committed.txt"), $Committed, $utf8) }
    return Run-Scan -Dir $dir -Name $Name
}
$sha742 = '322e5672a81abf02ccf465eafa844ab8f9fe65d7'
$busB742 = "# $repo PR #742 / $sha742 / ADVISORY`n`nPrimary dot | 2026-11-04T08:42:15Z | evidence refinement 6ccf9e38-a714-4e0d-8b53-703c36b93e35`nPrior substantive head f63d8a088910a78d883d763878b1e32ad6cac6ed; successor changes test scheduling only.`n`n## Blockers`nB3, bounded end-tail selection error (pre-existing).`n"
$c742a = Comment 6626572738 '2026-11-04T08:44:35Z' "ADVISORY / #742 / $sha742 / primary dot`n`nB3 refinement: the newer end-tail case is source-supported.`n`nPlease ACK or DISTINGUISH this bounded end-tail case and provide the remedy/regression plan, including a steady control.`n"
$c742f = Comment 6626885406 '2026-11-04T09:01:36Z' "ADVISORY follow-up / #742 / $sha742 / primary dot`n`nThe 15-minute disposition target for the earlier comment has passed without a substantive response. Please ACK or DISTINGUISH the bounded end-tail sample-selection case.`n"
$c742k = Comment 6629181988 '2026-11-04T11:13:45Z' "ACK: Dot B3 refinement is accepted as a real pre-existing defect.`n`nETA: within 24 h, in #742 r9.`n"
# a. the #742 pair (asked, follow-up, then ACKed) is ANSWERED by the ACK, from the bus H1 form
$r = Run-NH 'n1a-742-answered' 742 $busB742 @($c742a, $c742f, $c742k)
CheckN1 'a #742 bus H1 form (Primary dot 08:42:15Z) + ask 08:44:35Z + follow-up 09:01:36Z + ACK 11:13:45Z: ANSWERED by the ACK, ask_src=comment' (Has $r '^ANSWERED pr=742 by=6629181988 2026-11-04T11:13:45Z author=layibabalola kind=ACK ask_src=comment$') $r.text
CheckN1 'a #742 answered: exit 0, footer unanswered=0 answered=1 skipped=0 unknown=0, no UNKNOWN row' (($r.exit -eq 0) -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=1 skipped=0 unknown=0$') -and -not (Has $r '^UNKNOWN ')) "exit=$($r.exit) $($r.text)"
# b. the same with the reply removed is UNANSWERED at the follow-up time
$r = Run-NH 'n1b-742-unanswered' 742 $busB742 @($c742a, $c742f)
CheckN1 'b #742 with the ACK removed: UNANSWERED head=322e5672 ask_utc=09:01:36Z (the follow-up) verdict=advisory ask_src=comment' (Has $r '^UNANSWERED pr=742 head=322e5672 ask_utc=2026-11-04T09:01:36Z deadline=2026-11-05T09:01:36Z verdict=advisory ask_src=comment$') $r.text
CheckN1 'b #742 unanswered: exit 10' ($r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# c. the bus record alone (no comments) is an ask from its Primary dot time
$r = Run-NH 'n1c-742-bus-only' 742 $busB742 @()
CheckN1 'c #742 bus H1 form with no comments: UNANSWERED ask_utc=08:42:15Z (the Primary dot time) ask_src=header, never UNKNOWN no-header' ((Has $r '^UNANSWERED pr=742 head=322e5672 ask_utc=2026-11-04T08:42:15Z deadline=2026-11-05T08:42:15Z verdict=advisory ask_src=header$') -and -not (Has $r 'no-header')) $r.text
# d. a follow-up that only names the disposition target (no ACK / DISTINGUISH words) is an ask: an ACK posted BEFORE it does not answer it
$cF2 = Comment 6700000002 '2026-11-04T09:01:36Z' "ADVISORY follow-up / #742 / $sha742 / primary dot`n`nThe 15-minute disposition target has passed without a substantive response.`n"
$cK2 = Comment 6700000001 '2026-11-04T09:00:00Z' "ACK: plan for the first round`n"
$r = Run-NH 'n1d-follow-up-target-only' 742 $busB742 @($cK2, $cF2)
CheckN1 'd a follow-up naming only the disposition target is an ask at its own time: UNANSWERED ask_utc=09:01:36Z ask_src=comment (the earlier ACK 09:00:00Z does not answer it)' ((Has $r '^UNANSWERED pr=742 head=322e5672 ask_utc=2026-11-04T09:01:36Z .* ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# e. #733: the bus file keeps a key:value header; only the follow-up comment shape matters (follow-up 10:02:22Z, ACK 10:15:20Z)
$sha733 = '01fa433d8ab415e9e631abb677f066aa7db9e286'
$c733f = Comment 6627993248 '2026-11-04T10:02:22Z' "ADVISORY follow-up / #733 / $sha733 / primary dot`n`nFollowing B2: the 15-minute disposition target has passed. Please ACK or DISTINGUISH those conditional source traces and give the remedy/regression plan.`n"
$c733k = Comment 6628214454 '2026-11-04T10:15:20Z' "ACK: Dot B2 is confirmed in source and becomes fix round r13.`n"
$r = Run-NH 'n1e-733-answered' 733 (Feedback 733 'not-merge-ready' "Review body.`n" '2026-11-04T09:30:00Z') @($c733f, $c733k)
CheckN1 'e #733 follow-up pair 10:02:22Z / ACK 10:15:20Z: ANSWERED by=6628214454, exit 0' ((Has $r '^ANSWERED pr=733 by=6628214454 2026-11-04T10:15:20Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-NH 'n1e2-733-unanswered' 733 (Feedback 733 'not-merge-ready' "Review body.`n" '2026-11-04T09:30:00Z') @($c733f)
CheckN1 'e #733 follow-up with the ACK removed: UNANSWERED ask_utc=10:02:22Z ask_src=comment, exit 10' ((Has $r '^UNANSWERED pr=733 head=01234567 ask_utc=2026-11-04T10:02:22Z .* ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# f. Form A bus text (no time of its own): dated from the oldest owner advisory comment, else the bus commit time, else NEEDS-READ
$busA744 = "ADVISORY / #744 / $sha742 / primary dot`n`nBounded advisory text with no header lines.`n"
$cA744 = Comment 6700000010 '2026-11-04T08:44:35Z' "ADVISORY / #744 / $sha742 / primary dot`n`nPlease ACK or DISTINGUISH this bounded case.`n"
$cK744 = Comment 6700000011 '2026-11-04T09:00:00Z' "ACK: plan accepted`n"
$r = Run-NH 'n1f-formA-comment-date' 744 $busA744 @($cA744, $cK744)
CheckN1 'f Form A bus text, dated from the oldest owner advisory comment (08:44:35Z), ACK 09:00:00Z: ANSWERED, exit 0' ((Has $r '^ANSWERED pr=744 by=6700000011 2026-11-04T09:00:00Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-NH 'n1f2-formA-commit-date' 745 $busA744.Replace('#744', '#745') @() '2026-11-04T07:30:00Z'
CheckN1 'f Form A bus text with no advisory comment: dated from the bus commit time, UNANSWERED ask_utc=07:30:00Z ask_src=bus-commit' (Has $r '^UNANSWERED pr=745 head=322e5672 ask_utc=2026-11-04T07:30:00Z .* verdict=advisory ask_src=bus-commit$') $r.text
$r = Run-NH 'n1f3-formA-undatable' 745 $busA744.Replace('#744', '#745') @()
# COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: on an OPEN PR (this fixture's state) an undatable record is an unread ask: UNANSWERED ask_utc=UNKNOWN ask_src=needs-read, exit 10, never in unknown=.
#   was: CheckN1 'f Form A bus text that cannot be dated at all: NEEDS-READ row + UNKNOWN reason=needs-read, exit 20, needs_read=1 on the SCAN header, footer unknown=1' ((Has $r '^NEEDS-READ pr=745 ref=pr-745\.md$') -and (Has $r '^UNKNOWN pr=745 reason=needs-read ref=pr-745\.md') -and $r.exit -eq 20 -and (Has $r '^SCAN .* needs_read=1 files=1$') -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=1$')) "exit=$($r.exit) $($r.text)"
CheckN1 'f Form A bus text that cannot be dated at all, OPEN PR: NEEDS-READ row + UNANSWERED head=322e5672 ask_utc=UNKNOWN deadline=UNKNOWN ref=pr-745.md ask=unread-record ask_src=needs-read, exit 10, needs_read=1 on the SCAN header, footer unanswered=1 unknown=0' ((Has $r '^NEEDS-READ pr=745 ref=pr-745\.md$') -and (Has $r '^UNANSWERED pr=745 head=322e5672 ask_utc=UNKNOWN deadline=UNKNOWN ref=pr-745\.md ask=unread-record ask_src=needs-read$') -and -not (Has $r '^UNKNOWN ') -and $r.exit -eq 10 -and (Has $r '^SCAN .* needs_read=1 files=1$') -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=0 skipped=0 unknown=0$')) "exit=$($r.exit) $($r.text)"
# g. an owner comment that opens with ADVISORY but whose header does not parse: NEEDS-READ, and the PR is never ANSWERED on its strength
$cBad = Comment 6700000020 '2026-11-04T08:30:00Z' "ADVISORY`n`ngarbled header, no PR number. Please ACK or DISTINGUISH.`n"
$cK746 = Comment 6700000021 '2026-11-04T09:00:00Z' "ACK: plan`n"
$r = Run-NH 'n1g-unparseable-comment' 746 (($busB742 -replace '#742', '#746')) @($cBad, $cK746)
CheckN1 'g unparseable ADVISORY owner comment: NEEDS-READ pr=746 ref=comment-6700000020, PR row UNKNOWN reason=needs-read (not ANSWERED), exit 20' ((Has $r '^NEEDS-READ pr=746 ref=comment-6700000020$') -and (Has $r '^UNKNOWN pr=746 reason=needs-read ref=comment-6700000020 header_pr=746$') -and -not (Has $r '^ANSWERED pr=746 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
CheckN1 'g the footer counts the row and the SCAN header carries needs_read=1: unknown=1, files=1' ((Has $r '^COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=1$') -and (Has $r '^SCAN .* needs_read=1 files=1$')) $r.text
# h. an advisory-shaped bus file no form fits (H1 names ADVISORY, the sha is not hex): NEEDS-READ pr=<n> ref=<file>, never skipped
$r = Run-NH 'n1h-unparseable-file' 747 "# $repo PR #747 / not-a-sha / ADVISORY`n`nBody.`n" @()
# COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: on an OPEN PR a record no form fits is an unread ask: UNANSWERED ... ask=unread-record ask_src=needs-read, exit 10 (CLOSED / MERGED keep UNKNOWN reason=needs-read).
#   was: CheckN1 'h unparseable advisory-shaped bus file: NEEDS-READ pr=747 ref=pr-747.md + UNKNOWN reason=needs-read, exit 20, footer unknown=1' ((Has $r '^NEEDS-READ pr=747 ref=pr-747\.md$') -and (Has $r '^UNKNOWN pr=747 reason=needs-read ref=pr-747\.md$') -and $r.exit -eq 20 -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=1$')) "exit=$($r.exit) $($r.text)"
CheckN1 'h unparseable advisory-shaped bus file, OPEN PR: NEEDS-READ pr=747 ref=pr-747.md + UNANSWERED head=unknown ask_utc=UNKNOWN deadline=UNKNOWN ref=pr-747.md ask=unread-record ask_src=needs-read, exit 10, footer unanswered=1 unknown=0' ((Has $r '^NEEDS-READ pr=747 ref=pr-747\.md$') -and (Has $r '^UNANSWERED pr=747 head=unknown ask_utc=UNKNOWN deadline=UNKNOWN ref=pr-747\.md ask=unread-record ask_src=needs-read$') -and -not (Has $r '^UNKNOWN ') -and $r.exit -eq 10 -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=0 skipped=0 unknown=0$')) "exit=$($r.exit) $($r.text)"
# i. regression: a file that is neither form keeps the old row (no NEEDS-READ), and a clean scan keeps its SCAN header byte for byte (no needs_read field)
$r = Run-NH 'n1i-plain-prose' 748 "Just some prose with no header at all.`n" @()
Check 'i a bus file that is neither advisory form: UNKNOWN pr=748 reason=no-header (unchanged), no NEEDS-READ row, exit 20' ((Has $r '^UNKNOWN pr=748 reason=no-header$') -and -not (Has $r '^NEEDS-READ ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = Run-NH 'n1j-clean-header' 742 $busB742 @($c742a, $c742f, $c742k)
Check 'j a scan with nothing to read keeps the old SCAN header shape (no needs_read field)' ((Has $r '^SCAN bus_ref=fixture:.* bus_commit=n/a committed=n/a at=\S+ files=1$') -and -not (Has $r 'needs_read')) $r.text
Write-Output "N1_ROWS total=$n1Total failed=$n1Fail"

# 24. COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1 r1: a CoS ask posted straight on an OPEN PR thread with no bus record (cos-feedback/mlv-app/pr-<n>.md) was invisible to the scan
# (#781 #785 #788 #789 on 2026-11-10; #788 G8 lapsed unanswered). CheckT1 rows pass only on the scanner that also enumerates the open PRs. Run with -ScriptPath <pre-fix copy>:
# `T1_ROWS failed` must then equal the rows that assert a thread row (the "no row" rows hold on both). Fixture seam: <FixtureDir>\open-prs.json = the open PR numbers (absent = the thread pass is off);
# a thread-only PR reads <N>.comments.json; a bus PR reuses the comments the bus pass already read.
$t1Total = 0; $t1Fail = 0
function CheckT1([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:t1Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [T1] $Name" } else { $script:fail++; $script:t1Fail++; Write-Output "FAIL [T1] $Name :: $Detail" }
}
# $Bus = @{ pr = <bus file text> } (each bus PR also gets <N>.state.txt OPEN and its comments), $Threads = @{ pr = <comments array> } (thread-only PRs, no bus file), $Open = the open PR numbers
function Run-Thread([string]$Name, [hashtable]$Bus, [hashtable]$Threads, [int[]]$Open, [hashtable]$BusComments = @{}) {
    $dir = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    foreach ($k in $Bus.Keys) {
        [IO.File]::WriteAllText((Join-Path $dir "pr-$k.md"), $Bus[$k], $utf8)
        if ($BusComments.ContainsKey($k)) {
            [IO.File]::WriteAllText((Join-Path $dir "$k.state.txt"), 'OPEN', $utf8)
            [IO.File]::WriteAllText((Join-Path $dir "$k.comments.json"), (ConvertTo-Json -InputObject @($BusComments[$k]) -Depth 6), $utf8)
        }
    }
    foreach ($k in $Threads.Keys) { [IO.File]::WriteAllText((Join-Path $dir "$k.comments.json"), (ConvertTo-Json -InputObject @($Threads[$k]) -Depth 6), $utf8) }
    [IO.File]::WriteAllText((Join-Path $dir 'open-prs.json'), (ConvertTo-Json -InputObject @($Open | ForEach-Object { [ordered]@{ number = $_ } }) -Depth 4), $utf8)
    return Run-Scan -Dir $dir -Name $Name
}
function PerPrRows([hashtable]$R) { return @($R.lines | Where-Object { $_ -match '^(UNANSWERED|ANSWERED|NOASK|UNKNOWN|SKIP) pr=\d+' }).Count }
$grokHdr = "## Grok CoS ask (same standing as Dot, per Layi 2026-10-24)`n`n**ACK REQUIRED by 9:30 PM CT Tue Nov 10 (G4, G5): reply on this thread with ``ACK:`` or ``DISTINGUISH:`` per item.**`n"
$pubVerdict = "## Adversary verdict, pass 9, head ``c1c92dd5e3eecaa87f6c345ca000d4ff6776e85c`` (published for CoS ask G1)`n`n- provider: OpenAI`n- verdict: APPROVE`n"
$pubRound = "## COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1 r4: head abcdef1234567890 (answers the CoS ask G3, ACK REQUIRED items closed)`n`nProducer round report.`n"
$sha807 = '322e5672a81abf02ccf465eafa844ab8f9fe65d7'
$busGreen800 = Feedback 800 'merge-when-ci-green' "Looks good.`n"
# a-d: one run, a bus PR with no ask (the bus holds files, as live) plus four thread-only PRs
$thr = @{
    801 = @((Comment 7001 '2026-11-10T03:25:17Z' $grokHdr))
    802 = @((Comment 7002 '2026-11-10T03:25:17Z' $grokHdr), (Comment 7003 '2026-11-10T04:10:00Z' "ACK: G4 fixed in r6, G5 added to the prompt`n"))
    803 = @((Comment 7004 '2026-11-10T09:13:39Z' $pubVerdict))
    804 = @((Comment 7005 '2026-11-10T09:20:00Z' $pubRound))
    807 = @((Comment 7007 '2026-11-10T08:00:00Z' "ADVISORY / #807 / $sha807 / primary dot`n`nB1 is a real defect.`n`nPlease ACK or DISTINGUISH this case and give the remedy plan.`n"))
    808 = @((Comment 7008 '2026-11-10T03:25:17Z' $grokHdr), (Comment 7009 '2026-11-10T04:10:00Z' "ACK: someone else says so`n" 'outsider'))
    809 = @((Comment 7010 '2026-11-10T02:00:00Z' "ACK: plan from an earlier thread`n"), (Comment 7011 '2026-11-10T03:25:17Z' $grokHdr))
}
$r = Run-Thread 't1a-thread-only' @{ 800 = $busGreen800 } $thr @(800, 801, 802, 803, 804, 807, 808, 809)
CheckT1 'a thread-only Grok ask (no bus record): UNANSWERED pr=801 ask_utc=03:25:17Z deadline=+24h ask_comment=7001 ask_src=thread' (Has $r '^UNANSWERED pr=801 head=unknown ask_utc=2026-11-10T03:25:17Z deadline=2026-11-11T03:25:17Z ask_comment=7001 ask_src=thread$') $r.text
CheckT1 'b the same ask with a later owner ACK: ANSWERED pr=802 by=7003 04:10:00Z kind=ACK ask_src=thread' (Has $r '^ANSWERED pr=802 by=7003 2026-11-10T04:10:00Z author=layibabalola kind=ACK ask_src=thread$') $r.text
CheckT1 'c an "## Adversary verdict, pass 9 ... (published for CoS ask G1)" publication comment is not an ask: no row for pr=803' (-not (Has $r '^\w+ pr=803\b')) $r.text
CheckT1 'd a producer round report "## <CARD> r4: head ..." is not an ask: no row for pr=804' (-not (Has $r '^\w+ pr=804\b')) $r.text
CheckT1 'f a Dot ADVISORY header with an ACK request on a thread-only PR: UNANSWERED pr=807 ask_utc=08:00:00Z ask_src=thread' (Has $r '^UNANSWERED pr=807 head=unknown ask_utc=2026-11-10T08:00:00Z .* ask_comment=7007 ask_src=thread$') $r.text
CheckT1 'g an ACK: from a non-owner account does not answer: UNANSWERED pr=808' (Has $r '^UNANSWERED pr=808 .* ask_src=thread$') $r.text
CheckT1 'j an ACK: posted BEFORE the ask does not answer it: UNANSWERED pr=809 ask_utc=03:25:17Z' (Has $r '^UNANSWERED pr=809 head=unknown ask_utc=2026-11-10T03:25:17Z .* ask_src=thread$') $r.text
CheckT1 'a-d the bus NOASK row keeps its shape and the footer counts unanswered=4 (801 807 808 809) answered=1 (802) skipped=0 unknown=0, exit 10' ((Has $r '^NOASK pr=800 verdict=merge-when-ci-green$') -and (Has $r '^COS_OPEN_ASKS unanswered=4 answered=1 skipped=0 unknown=0$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
CheckT1 'a-d the SCAN header files= equals the per-PR row count (merge-gate-tip-legs checks it): 1 bus + 5 thread rows' ((Has $r '^SCAN .* files=6$') -and (PerPrRows $r) -eq 6) "rows=$(PerPrRows $r) $($r.text)"
# e: a bus PR keeps its bus row. An older thread ask adds nothing; a thread ask NEWER than the bus ask adds one extra thread row.
$cE5 = @((Comment 7101 '2026-11-10T04:00:00Z' $grokHdr))
$r = Run-Thread 't1e-bus-older-thread' @{ 805 = (Feedback 805 'not-merge-ready' "Review body.`n" '2026-11-10T05:00:00Z') } @{} @(805) @{ 805 = $cE5 }
CheckT1 'e bus PR 805 (ask 05:00:00Z) with an OLDER thread ask (04:00:00Z): the bus row only, no ask_src=thread row' ((Has $r '^UNANSWERED pr=805 head=01234567 ask_utc=2026-11-10T05:00:00Z .* ask_src=header$') -and -not (Has $r 'ask_src=thread') -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=0 skipped=0 unknown=0$')) $r.text
$cE6 = @((Comment 7102 '2026-11-10T05:30:00Z' "ACK: plan for the bus ask`n"), (Comment 7103 '2026-11-10T06:00:00Z' "## Grok CoS ask (same standing as Dot, per Layi 2026-10-24)`n`nG9 needs a reply.`n"))
$r = Run-Thread 't1e2-bus-newer-thread' @{ 806 = (Feedback 806 'not-merge-ready' "Review body.`n" '2026-11-10T05:00:00Z') } @{} @(806) @{ 806 = $cE6 }
CheckT1 'e bus PR 806: the bus row stays ANSWERED by 7102, and the newer thread ask (06:00:00Z) adds UNANSWERED pr=806 ask_comment=7103 ask_src=thread' ((Has $r '^ANSWERED pr=806 by=7102 2026-11-10T05:30:00Z author=layibabalola kind=ACK ask_src=header$') -and (Has $r '^UNANSWERED pr=806 head=unknown ask_utc=2026-11-10T06:00:00Z .* ask_comment=7103 ask_src=thread$') -and (Has $r '^SCAN .* files=2$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# h: an open thread-only PR whose comments cannot be read is UNKNOWN (a blind scan is never a clean one)
$r = Run-Thread 't1h-thread-unreadable' @{ 800 = $busGreen800 } @{} @(800, 810)
CheckT1 'h an open PR with no bus record and no readable comments: UNKNOWN pr=810 reason=thread-comments-missing, exit 20, footer unknown=1' ((Has $r '^UNKNOWN pr=810 reason=thread-comments-missing$') -and $r.exit -eq 20 -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=1$') -and (Has $r '^SCAN .* files=2$')) "exit=$($r.exit) $($r.text)"
# i: a thread-only OPEN PR with no ask at all adds no row (no NOASK noise); a footer keeps exactly 4 fields
$r = Run-Thread 't1i-thread-no-ask' @{ 800 = $busGreen800 } @{ 811 = @((Comment 7201 '2026-11-10T03:00:00Z' "Status update, nothing asked.`n")) } @(800, 811)
CheckT1 'i a thread-only PR with no ask adds no row: files=1, footer 0/0/0/0, exit 0' ((Has $r '^SCAN .* files=1$') -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=0$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# l: an owner comment on a thread-only PR that opens with ADVISORY but does not parse is NEEDS-READ (same rule as a bus PR), with its UNKNOWN row so the row accounting holds
$r = Run-Thread 't1l-thread-needs-read' @{ 800 = $busGreen800 } @{ 813 = @((Comment 7301 '2026-11-10T08:30:00Z' "ADVISORY`n`ngarbled header, no PR number. Please ACK or DISTINGUISH.`n")) } @(800, 813)
CheckT1 'l an unparseable ADVISORY owner comment on a thread-only PR: NEEDS-READ pr=813 ref=comment-7301 + UNKNOWN reason=needs-read, exit 20, needs_read=1, files=2' ((Has $r '^NEEDS-READ pr=813 ref=comment-7301$') -and (Has $r '^UNKNOWN pr=813 reason=needs-read ref=comment-7301$') -and $r.exit -eq 20 -and (Has $r '^SCAN .* needs_read=1 files=2$') -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=1$')) "exit=$($r.exit) $($r.text)"
# k: no open-prs.json = the thread pass is off (every existing fixture dir): the old output shape, byte for byte
$r = Run-Case 't1k-no-open-list' 812 (Feedback 812 'not-merge-ready') @()
CheckT1 'k a fixture dir with no open-prs.json keeps the old shape (thread pass off)' ((Has $r '^UNANSWERED pr=812 ') -and (Has $r '^SCAN .* files=1$') -and -not (Has $r 'ask_src=thread')) $r.text
# m-o: the LIVE path (fake gh, GraphQL only). The fixture rows above never reach the GraphQL comments read; the first live run of the thread pass read every thread-only PR as comments-unparsable
# (the helper's rows were ordered dictionaries nested in an extra array). One bus PR (900) plus three thread-only OPEN PRs: 901 ask, 902 ask + later owner ACK, 903 no comments at all.
$fdT = New-FakeDir 't1-live-thread'; FakeRate $fdT 4000 4900
FakeStd $fdT 900 @()
FakeStd $fdT 901 @((GN 9801 '2026-11-10T03:25:17Z' $grokHdr))
FakeStd $fdT 902 @((GN 9802 '2026-11-10T03:25:17Z' $grokHdr), (GN 9803 '2026-11-10T04:10:00Z' "ACK: G4 fixed in r6, G5 added to the prompt`n"))
FakeStd $fdT 903 @()
$r = Run-Live 't1m-live-thread' @(900) $fdT @() @{} @{} @(901, 902, 903)
CheckT1 'm live thread-only PR 901 (GraphQL comments read): UNANSWERED pr=901 ask_comment=9801 ask_src=thread, not UNKNOWN comments-unparsable' ((Has $r '^UNANSWERED pr=901 head=unknown ask_utc=2026-11-10T03:25:17Z deadline=2026-11-11T03:25:17Z ask_comment=9801 ask_src=thread$') -and -not (Has $r 'comments-unparsable')) $r.text
CheckT1 'n live thread-only PR 902 with a later owner ACK: ANSWERED pr=902 by=9803 kind=ACK ask_src=thread' (Has $r '^ANSWERED pr=902 by=9803 2026-11-10T04:10:00Z author=layibabalola kind=ACK ask_src=thread$') $r.text
CheckT1 'o live thread-only PR 903 with no comments: no row at all (not UNKNOWN); footer unanswered=2 (bus 900 + 901) answered=1 unknown=0, files=3, exit 10' ((-not (Has $r '^\w+ pr=903\b')) -and (Has $r '^COS_OPEN_ASKS unanswered=2 answered=1 skipped=0 unknown=0$') -and (Has $r '^SCAN .* files=3$') -and (PerPrRows $r) -eq 3 -and $r.exit -eq 10) "exit=$($r.exit) rows=$(PerPrRows $r) $($r.text)"
#   was: CheckT1 'p live thread-only PRs cost exactly one GraphQL comments call each and no REST call' ((@($r.log | Where-Object { $_ -match '^comments 90[123] first$' }).Count -eq 3) -and (@($r.log | Where-Object { $_ -match '^rest ' }).Count -eq 0) -and (@($r.log | Where-Object { $_ -match '^(reviews|threads) 90[123]' }).Count -eq 0)) ($r.log -join ' | ')
# COS-SCAN-REST-BUDGET-1 r3: the BUS PR's live read (900) may make its one REST comment cross-check (empty comments connection); a thread-only PR (901-903) still makes none.
CheckT1 'p live thread-only PRs cost exactly one GraphQL comments call each and no REST call (the bus PR may make the r3 comment cross-check)' ((@($r.log | Where-Object { $_ -match '^comments 90[123] first$' }).Count -eq 3) -and (@($r.log | Where-Object { $_ -match '^rest ' -and $_ -notmatch '^rest api --paginate --slurp -X GET repos/[^/ ]+/[^/ ]+/issues/900/comments -f per_page=100$' }).Count -eq 0) -and (@($r.log | Where-Object { $_ -match '^(reviews|threads) 90[123]' }).Count -eq 0)) ($r.log -join ' | ')
Write-Output "T1_ROWS total=$t1Total failed=$t1Fail"

# 25. COS-SCAN-ASK-EDIT-HISTORY-1 r2: an ask comment edited AFTER the owner's ACK is still dated by its edit (SG-10) UNLESS its edit history (read once) proves every later edit
# formatting-only: equal after forgiving CRLF, line-end spaces, the length of a space run inside a line and trailing blank lines (ordinal; indentation, line breaks and blank lines inside the body,
# case, words and every markup sign count). r1's "the edit ADDED request words" rule (substring containment, markdown stripping) is gone (keys fable + sol r1).
# Three row groups. CheckE1 rows pass only on a scanner that reads the history: run with -ScriptPath <base copy> and `E1_ROWS failed` must equal `total`.
# CheckE2 rows are the r2 blockers: run with -ScriptPath <the r1 post-image> and `E2_ROWS failed` must equal `total`; each expects the BASE result (dated by the edit) unless it says otherwise.
# Guard rows (plain Check, tagged [E1-guard]) pass on base, on r1 and on r2. r1 rows whose expectation encoded the rejected rule were changed, and each says `r2:` in its name.
# Seam: <dir>\<comment id>.edits.json = the GraphQL answer of node(id){... on IssueComment{userContentEdits(first:20)}}, newest version first (the real shape, PR 470 / 789 comments, 2026-12-02).
$e1Total = 0; $e1Fail = 0
function CheckE1([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e1Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E1] $Name" } else { $script:fail++; $script:e1Fail++; Write-Output "FAIL [E1] $Name :: $Detail" }
}
$e2Total = 0; $e2Fail = 0
function CheckE2([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e2Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E2] $Name" } else { $script:fail++; $script:e2Fail++; Write-Output "FAIL [E2] $Name :: $Detail" }
}
# CheckE3 rows are the r3 blocker (keys sol r2 B2): run with -ScriptPath <the r2 post-image> and `E3_ROWS failed` must equal `total`.
$e3Total = 0; $e3Fail = 0
function CheckE3([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e3Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E3] $Name" } else { $script:fail++; $script:e3Fail++; Write-Output "FAIL [E3] $Name :: $Detail" }
}
# CheckE4 rows are the r6 blockers (keys sol + fable r5): run with -ScriptPath <the r5 post-image> and `E4_ROWS failed` must equal `total`.
$e4Total = 0; $e4Fail = 0
function CheckE4([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e4Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E4] $Name" } else { $script:fail++; $script:e4Fail++; Write-Output "FAIL [E4] $Name :: $Detail" }
}
# the row of a PR whose verdict hangs on an unreadable history
function HasUnk($R, [int]$P, [string]$Id) { return ((Has $R "^UNKNOWN pr=$P reason=edit-history-unreadable comment=$Id why=[^ ].* header_pr=$P$") -and -not (Has $R "^(ANSWERED|UNANSWERED|NOASK) pr=$P ")) }
function IsUnk($R, [int]$P, [string]$Id) { return ((HasUnk $R $P $Id) -and (Has $R '^COS_OPEN_ASKS unanswered=0 answered=\d+ skipped=0 unknown=1$') -and $R.exit -eq 20) }
# $Versions: oldest first, each @(<editedAt>, <body>). -BodyOverride: the node body when it is not the newest version's text. -Drop: hashtable of version index -> 'null-diff' | 'deleted'.
# EditsObj returns the answer as nested ordered dictionaries so a row can break one field of the shape; EditsJson serialises it.
function EditsObj([long]$Id, [string]$Created, [string]$Edited, $Versions, [int]$Total = -1, [bool]$Next = $false, $BodyOverride = $null, [hashtable]$Drop = @{}) {
    $nodes = @()
    for ($i = $Versions.Count - 1; $i -ge 0; $i--) {
        $nd = [ordered]@{ editedAt = $Versions[$i][0]; deletedAt = $null; diff = $Versions[$i][1] }
        if ($Drop.ContainsKey($i) -and $Drop[$i] -eq 'null-diff') { $nd.diff = $null }
        if ($Drop.ContainsKey($i) -and $Drop[$i] -eq 'deleted') { $nd.deletedAt = $Edited }
        $nodes += $nd
    }
    if ($Total -lt 0) { $Total = $nodes.Count }
    $b = if ($null -ne $BodyOverride) { [string]$BodyOverride } else { [string]$Versions[$Versions.Count - 1][1] }
    return ([ordered]@{ data = [ordered]@{ node = [ordered]@{ databaseId = $Id; createdAt = $Created; lastEditedAt = $Edited; body = $b; userContentEdits = [ordered]@{ totalCount = $Total; pageInfo = [ordered]@{ hasNextPage = $Next }; nodes = @($nodes) } } } })
}
function EditsJson([long]$Id, [string]$Created, [string]$Edited, $Versions, [int]$Total = -1, [bool]$Next = $false, $BodyOverride = $null, [hashtable]$Drop = @{}) {
    return (ConvertTo-Json -InputObject (EditsObj $Id $Created $Edited $Versions $Total $Next $BodyOverride $Drop) -Depth 10 -Compress)
}
function ObjJson($O) { return (ConvertTo-Json -InputObject $O -Depth 10 -Compress) }
function Run-CaseE([string]$Name, [int]$Pr, [string]$Feedback, $Comments, [hashtable]$Files = @{}, [string[]]$Extra = @()) {
    $dir = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $dir "pr-$Pr.md"), $Feedback, $utf8)
    [IO.File]::WriteAllText((Join-Path $dir "$Pr.state.txt"), 'OPEN', $utf8)
    [IO.File]::WriteAllText((Join-Path $dir "$Pr.comments.json"), (ConvertTo-Json -InputObject @($Comments) -Depth 6), $utf8)
    foreach ($k in $Files.Keys) { [IO.File]::WriteAllText((Join-Path $dir $k), [string]$Files[$k], $utf8) }
    return Run-Scan -Dir $dir -Name $Name -Extra $Extra
}
$eHdr = '2026-10-16T12:00:00Z'; $eFb = "Reply ACK: <plan or ETA>.`n"
$eC = '2026-10-16T13:00:00Z'; $eAck = '2026-10-16T14:00:00Z'; $eEd = '2026-10-16T15:00:00Z'; $eMid = '2026-10-16T14:30:00Z'
$eV0 = "ACK required: new blocker in the r3 keys.`nDetails: the r3 key run reads the wrong head.`n"
# whitespace only: CRLF, spaces at a line end, a longer space run and a tab between two words, trailing blank lines (r2: the ONLY kind of edit that keeps the created time)
#   was (r2..r2 pkg-r2-3): $eWs = "ACK required:  new blocker in the r3 keys.   `r`nDetails: the r3 key run`treads the wrong head.`n`n`n"
# COS-SCAN-ASK-EDIT-HISTORY-2 r3: only CRLF <-> LF is formatting-only now (adversary e4b4624d A2; the space / tab / blank-line forgiveness is re-filed as card -3), so $eWs is a CRLF-only edit.
$eWs = "ACK required: new blocker in the r3 keys.`r`nDetails: the r3 key run reads the wrong head.`r`n"
$eWsOld = "ACK required:  new blocker in the r3 keys.   `r`nDetails: the r3 key run`treads the wrong head.`n`n`n"   # r3: the retired r2 whitespace-only edit (now dates the ask: row p1c)
$eFmt = "**ACK required**: new blocker in the ``r3`` keys.`n`nDetails:  the r3 key run reads the wrong head.`n"      # markdown (bold, code span) and a blank line: NOT formatting-only in r2
# one bus PR: owner ask comment 9901 (created 13:00Z, edited 15:00Z to $Cur), owner ACK 9902 at 14:00Z; $Hist = the 9901.edits.json text (absent when $null)
function Run-E([string]$Name, [int]$Pr, [string]$Cur, $Hist, [string[]]$Extra = @(), [string]$Edited = $eEd, [string]$AckAt = $eAck, [switch]$NoAck) {
    $cs = @((CommentU 9901 $eC $Edited $Cur))
    if (-not $NoAck) { $cs += (Comment 9902 $AckAt 'ACK: plan, the r3 blocker is fixed in r4') }
    $fx = @{}; if ($null -ne $Hist) { $fx['9901.edits.json'] = [string]$Hist }
    return Run-CaseE $Name $Pr (Feedback $Pr 'not-merge-ready' $eFb $eHdr) $cs $fx $Extra
}
# a two-version history for comment 9901 (13:00Z -> 15:00Z)
function H2([string]$Old, [string]$New) { return (EditsJson 9901 $eC $eEd @(@($eC, $Old), @($eEd, $New))) }
$okHist = H2 $eV0 $eWs
$ansRx = { param([int]$P) "^ANSWERED pr=$P by=9902 2026-10-16T14:00:00Z author=layibabalola kind=ACK ask_src=comment$" }
$openRx = { param([int]$P, [string]$At = '2026-10-16T15:00:00Z') "^UNANSWERED pr=$P head=01234567 ask_utc=$At deadline=\S+ verdict=not-merge-ready ask_src=comment$" }
function IsOpen($R, [int]$P, [string]$At = '2026-10-16T15:00:00Z') { return ((Has $R (& $openRx $P $At)) -and -not (Has $R "^ANSWERED pr=$P ") -and $R.exit -eq 10) }
function IsAns($R, [int]$P) { return ((Has $R (& $ansRx $P)) -and $R.exit -eq 0) }

# (a) whitespace-only edits after the ACK keep the ask answered
$r = Run-E 'e1a-whitespace-only' 1001 $eWs $okHist
CheckE1 'a1 r2: ACK 14:00Z, then a whitespace-only edit at 15:00Z (CRLF, line-end spaces, a longer space run, a tab between words, trailing blank lines): ANSWERED by the ACK (was a false UNANSWERED dated 15:00Z), exit 0' (IsAns $r 1001) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e1a1m-markdown-only' 1006 $eFmt (H2 $eV0 $eFmt)
CheckE2 'a1m r2 (was r1 a1): a markdown-only edit (bold, code span, an added blank line) is NOT provably formatting-only: UNANSWERED ask_utc=15:00:00Z, exit 10 (base result)' (IsOpen $r 1006) "exit=$($r.exit) $($r.text)"
$eTypo = "ACK required: new blocker in the r3 keys.`nDetails: the r3 key run reads the stale head.`n"
$r = Run-E 'e1a2-prose-edit' 1002 $eTypo (H2 $eV0 $eTypo)
CheckE2 'a2 r2 (r1 asserted ANSWERED; keys fable B3): an edit that changes prose outside the request line (wrong -> stale head) dates the ask: UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1002) "exit=$($r.exit) $($r.text)"
$eOne = "ACK required: new blocker in the r3 keys and the r4 notes.`n"; $eFlow = "- ACK required: new blocker in the r3 keys`n  and the r4 notes.`n"
$r = Run-E 'e1a3-reflow' 1003 $eFlow (EditsJson 9901 $eC $eEd @(@($eC, $eOne), @($eEd, $eFlow)))
CheckE2 'a3 r2 (r1 asserted ANSWERED): a reflow that adds a list marker and a line break is not provably formatting-only: UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1003) "exit=$($r.exit) $($r.text)"
$eWs2 = $eV0 -replace "keys\.`n", "keys.`r`n"   # r3: a CRLF-only edit (was: 'the wrong' -> 'the  wrong', no longer formatting-only)
$r = Run-E 'e1a4-three-versions' 1004 $eWs (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eMid, $eWs2), @($eEd, $eWs)))
CheckE1 'a4 r2: two whitespace-only edits (14:30Z, 15:00Z) after the ACK: ANSWERED, exit 0' (IsAns $r 1004) "exit=$($r.exit) $($r.text)"
$eAdd2 = $eV0 + "Second blocker: reply ACK: <plan or ETA> for the r4 keys too.`n"
$eAdd2Ws = $eAdd2 -replace "`n", "`r`n"   # r3: a CRLF-only edit (was: three spaces after 'Second blocker:')
$r = Run-E 'e1a5-added-then-whitespace' 1005 $eAdd2Ws (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eMid, $eAdd2), @($eEd, $eAdd2Ws)))
CheckE1 'a5 r2: a request ADDED at 14:30Z, then a whitespace-only edit at 15:00Z: UNANSWERED dated by the adding edit (ask_utc=14:30:00Z), not the whitespace one, exit 10' (IsOpen $r 1005 '2026-10-16T14:30:00Z') "exit=$($r.exit) $($r.text)"
$r = Run-E 'e1a6-same-instant-ws' 1007 $eWs (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs2), @($eEd, $eWs)))
CheckE1 'a6 two whitespace-only versions with the SAME editedAt (15:00Z): ANSWERED, exit 0' (IsAns $r 1007) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e1a7-same-instant-change' 1008 $eWs (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eTypo), @($eEd, $eWs)))
CheckE2 'a7 a prose change and a whitespace edit with the SAME editedAt (15:00Z): UNANSWERED ask_utc=15:00:00Z, exit 10 (r1: ANSWERED, the prose change added no request words)' (IsOpen $r 1008) "exit=$($r.exit) $($r.text)"
# (b) an edit that adds or changes a request after the ACK re-opens it, dated by that edit
$r = Run-E 'e1b1-adds-ack-request' 1011 $eAdd2 (H2 $eV0 $eAdd2)
Check '[E1-guard] b1 the edit at 15:00Z adds a new ACK: <plan or ETA> request: UNANSWERED ask_utc=15:00:00Z ask_src=comment, exit 10' (IsOpen $r 1011) "exit=$($r.exit) $($r.text)"
$eG3 = "ACK required on G3 (the r3 keys).`n"; $eG4 = "ACK required on G4 (the r3 keys).`n"
$r = Run-E 'e1b2-request-changed' 1012 $eG4 (H2 $eG3 $eG4)
Check '[E1-guard] b2 the edit rewrites the request line (G3 -> G4): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1012) "exit=$($r.exit) $($r.text)"
$eNo = "Status: rebased on master.`n"; $eNowAsk = "Status: rebased on master.`nACK required before merge.`n"
$r = Run-E 'e1b3-becomes-ask' 1013 $eNowAsk (H2 $eNo $eNowAsk)
Check '[E1-guard] b3 a comment that was no ask until the 15:00Z edit: UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1013) "exit=$($r.exit) $($r.text)"
$eBare = "Please reply ACK required on G3 before merge.`n"; $eFollow = "ADVISORY follow-up / #1014 / 0123456789abcdef / primary dot`n`nPlease reply ACK required on G3 before merge.`n"
$r = Run-E 'e1b4-advisory-line-added' 1014 $eFollow (H2 $eBare $eFollow)
Check '[E1-guard] b4 an edit that adds an ADVISORY follow-up opening line: UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1014) "exit=$($r.exit) $($r.text)"
$eG12 = 'Blockers: ACK required on G12'; $eG1 = 'Blockers: ACK required on G1'
$r = Run-E 'e2b5-substring-reword' 1015 $eG1 (H2 $eG12 $eG1)
CheckE2 'b5 keys fable B1: the request reworded to a SUBSTRING of the old text (G12 -> G1): UNANSWERED ask_utc=15:00:00Z, exit 10 (r1: ANSWERED by the 14:00Z ACK)' (IsOpen $r 1015) "exit=$($r.exit) $($r.text)"
$eNoAck = "No ACK required on G1.`n"; $eYesAck = "ACK required on G1.`n"
$r = Run-E 'e2b6-negation-removed' 1016 $eYesAck (H2 $eNoAck $eYesAck)
CheckE2 'b6 keys fable B1: "No ACK required on G1." -> "ACK required on G1." (the new text is a substring of the old): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1016) "exit=$($r.exit) $($r.text)"
$eStruck = "ACK required on G1.`n~~ACK required on G2.~~`n"; $eTwo = "ACK required on G1.`nACK required on G2.`n"
$r = Run-E 'e2b7-unstrike' 1017 $eTwo (H2 $eStruck $eTwo)
CheckE2 'b7 keys fable B2: a withdrawn (~~struck~~) request un-struck: UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1017) "exit=$($r.exit) $($r.text)"
$eHidden = "ACK required on G1.`n<!-- ACK required on G2. -->`n"
$r = Run-E 'e2b8-unhide-html-comment' 1018 $eTwo (H2 $eHidden $eTwo)
CheckE2 'b8 keys fable B2: a request un-hidden from an HTML comment: UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1018) "exit=$($r.exit) $($r.text)"
$eList1 = "ACK required on:`n- G1`n"; $eList2 = "ACK required on:`n- G1`n- G2`n"
$r = Run-E 'e2b9-new-list-item' 1019 $eList2 (H2 $eList1 $eList2)
CheckE2 'b9 keys fable B3: a new item (- G2) under an unchanged `ACK required on:` line, no request words in it: UNANSWERED ask_utc=15:00:00Z, exit 10 (base result; r1: ANSWERED)' (IsOpen $r 1019) "exit=$($r.exit) $($r.text)"
$eKeyOld = "ACK required: inspect config ``safe_mode``.`n"; $eKeyNew = "ACK required: inspect config ``safemode``.`n"
$r = Run-E 'e2b10-identifier-changed' 1020 $eKeyNew (H2 $eKeyOld $eKeyNew)
CheckE2 'b10 keys sol B1: the request moved to a different configuration key (safe_mode -> safemode): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1020) "exit=$($r.exit) $($r.text)"
# (w) whitespace that is NOT forgiven: inside the body, a blank line or an indent alone can hide or show text in Markdown (r2 is stricter than "collapse every whitespace run" here)
$eDefHidden = "Status note.`n`n[ACK required on G2]: #g2`n"; $eDefShown = "Status note.`n[ACK required on G2]: #g2`n"
$r = Run-E 'e2w4-linkdef-unhidden' 1061 $eDefShown (H2 $eDefHidden $eDefShown)
CheckE2 'w4 removing ONE blank line turns a hidden link reference definition ([ACK required on G2]: #g2, renders nothing) into visible paragraph text: not formatting-only, UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1061) "exit=$($r.exit) $($r.text)"
$eDefTop = "[ACK required on G2]: #g2`n"; $eDefCode = "    [ACK required on G2]: #g2`n"
$r = Run-E 'e2w5-indent-unhidden' 1062 $eDefCode (H2 $eDefTop $eDefCode)
CheckE2 'w5 a 4-space indent turns the same hidden definition into a visible code block: not formatting-only, UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1062) "exit=$($r.exit) $($r.text)"
$eG1G2 = "ACK required on G1.`nACK required on G2.`n"
$r = Run-E 'e1w6-remove-then-readd' 1063 $eG1G2 (EditsJson 9901 $eC $eEd @(@($eC, $eG1G2), @($eMid, "ACK required on G1.`n"), @($eEd, $eG1G2)))
Check '[E1-guard] w6 G2 removed at 14:30Z and re-added at 15:00Z: UNANSWERED ask_utc=15:00:00Z (the re-adding edit), exit 10' (IsOpen $r 1063) "exit=$($r.exit) $($r.text)"
# (m) r3 (keys sol r2 B2, fable r2 hardening 1): the spaces after a blockquote or list marker are NOT forgiven. Like the line-start indent of w5, their width alone turns a hidden link reference
# definition or HTML comment inside a container into a visible indented code block. CheckE3 rows: run with -ScriptPath <the r2 post-image> and `E3_ROWS failed` must equal `total`.
$r = Run-E 'e3m1-quote-linkdef-code' 1301 "ACK required on G1.`n`n>     [ACK required on G2]: #g2`n" (H2 "ACK required on G1.`n`n> [ACK required on G2]: #g2`n" "ACK required on G1.`n`n>     [ACK required on G2]: #g2`n")
CheckE3 'm1 keys sol r2 B2 (PR 1301 shape): "> [ACK required on G2]: #g2" (hidden) -> ">     [..]: #g2" (a visible code block in the quote): UNANSWERED ask_utc=15:00:00Z, exit 10 (r2: ANSWERED by 9902)' (IsOpen $r 1301) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e3m2-list-linkdef-code' 1302 "ACK required on G1.`n-     [ACK required on G2]: #g2`n" (H2 "ACK required on G1.`n- [ACK required on G2]: #g2`n" "ACK required on G1.`n-     [ACK required on G2]: #g2`n")
CheckE3 'm2 keys fable r2 hardening 1: "- [ACK required on G2]: #g2" (hidden) -> "-     [..]: #g2" (a visible code block in the list item): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1302) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e3m3-ordered-comment-code' 1303 "ACK required on G1.`n1.     <!-- ACK required on G2. -->`n" (H2 "ACK required on G1.`n1. <!-- ACK required on G2. -->`n" "ACK required on G1.`n1.     <!-- ACK required on G2. -->`n")
CheckE3 'm3 keys fable r2 hardening 1 (HTML comment): "1. <!-- ACK required on G2. -->" (hidden) -> "1.     <!-- .. -->" (the comment shown as code): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1303) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e3m4-nested-quote-list' 1304 "ACK required on G1.`n`n> -     [ACK required on G2]: #g2`n" (H2 "ACK required on G1.`n`n> - [ACK required on G2]: #g2`n" "ACK required on G1.`n`n> -     [ACK required on G2]: #g2`n")
CheckE3 'm4 nested containers: "> - [..]: #g2" -> "> -     [..]: #g2" (the width after the INNER marker): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1304) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e3m5-tab-after-quote' 1305 "ACK required on G1.`n`n>`t`t[ACK required on G2]: #g2`n" (H2 "ACK required on G1.`n`n>`t[ACK required on G2]: #g2`n" "ACK required on G1.`n`n>`t`t[ACK required on G2]: #g2`n")
CheckE3 'm5 tabs after a quote marker: ">\t[..]: #g2" -> ">\t\t[..]: #g2" (a tab run after a marker is not collapsed either): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1305) "exit=$($r.exit) $($r.text)"
# m6 / m7 (CheckE1, green on r2 and r3): whitespace AFTER the container prefix (between words of a list or quote line) is still forgiven, and a '-' or digits that are not a marker stay ordinary text
$r = Run-E 'e3m6-list-inner-ws' 1306 "ACK required on:`n- G1  needs   a plan.`n> Quote  text.`n" (H2 "ACK required on:`n- G1 needs a plan.`n> Quote text.`n" "ACK required on:`n- G1  needs   a plan.`n> Quote  text.`n")
CheckE1 'm6 r3 of card -2 (the forgiveness is retired, card -3): wider space runs BETWEEN words of a list item and a quote line now date the ask: UNANSWERED ask_utc=15:00:00Z, exit 10 (was ANSWERED)' (IsOpen $r 1306) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e3m7-not-a-marker' 1307 "ACK required:`n-flag  value and 2026.Q4  plan.`n" (H2 "ACK required:`n-flag value and 2026.Q4 plan.`n" "ACK required:`n-flag  value and 2026.Q4  plan.`n")
CheckE1 'm7 r3 of card -2 (the forgiveness is retired, card -3): inner space runs after "-flag" and "2026.Q4" now date the ask: UNANSWERED ask_utc=15:00:00Z, exit 10 (was ANSWERED)' (IsOpen $r 1307) "exit=$($r.exit) $($r.text)"
# (c) r6 (key sol r5 B1, hub ruling 1): an edit history that cannot be read or trusted makes the row UNKNOWN with a stated reason, exit 20, counted in unknown= (r5 certified UNANSWERED / exit 10 / unknown=0).
# Every history below would be TRUSTED and formatting-only (whitespace) but for the one broken field, so a row passes only because that field is refused.
$broken = { param([scriptblock]$Mut) $o = EditsObj 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)); & $Mut $o; ObjJson $o }
$cases = [ordered]@{
    'c1-read-failed'         = 'FAIL'
    'c2-not-json'            = 'not json'
    'c3-graphql-errors'      = '{"errors":[{"message":"rate limited"}],"data":null}'
    'c4-has-next-page'       = (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)) -1 $true)
    'c5-total-over-nodes'    = (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)) 21)
    'c6-null-diff'           = (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)) -1 $false $eWs @{ 0 = 'null-diff' })
    'c7-deleted-version'     = (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)) -1 $false $null @{ 0 = 'deleted' })
    'c8-newest-not-body'     = (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eTypo)) -1 $false $eWs)   # r3: newest = a text change (was $eV0, which now equals $eWs up to CRLF)
    'c9-oldest-not-created'  = (EditsJson 9901 $eC $eEd @(@('2026-10-16T13:05:00Z', $eV0), @($eEd, $eWs)))
    'c10-edited-again'       = (EditsJson 9901 $eC '2026-10-16T15:30:00Z' @(@($eC, $eV0), @('2026-10-16T15:30:00Z', $eWs)))
    'c11-one-version'        = (EditsJson 9901 $eC $eEd @(, @($eEd, $eWs)))
    'c12-other-comment'      = (EditsJson 9999 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)))
    'c13-out-of-order'       = (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs), @('2026-10-16T14:30:00Z', $eWs)))
    'c14-no-history-node'    = '{"data":{"node":null}}'
    'c17-no-pageinfo'        = (& $broken { param($o) $o.data.node.userContentEdits.Remove('pageInfo') })
    'c18-null-totalcount'    = (& $broken { param($o) $o.data.node.userContentEdits.totalCount = $null })
    'c19-hasnext-string'     = (& $broken { param($o) $o.data.node.userContentEdits.pageInfo.hasNextPage = 'false' })
}
$pc = 1020
foreach ($k in $cases.Keys) {
    $pc++
    $r = Run-E "e1$k" $pc $eWs $cases[$k]
    CheckE4 "$k an unreadable / untrusted edit history: UNKNOWN reason=edit-history-unreadable, unknown=1, never ANSWERED or UNANSWERED, exit 20 (r5: UNANSWERED, exit 10, unknown=0)" (IsUnk $r $pc '9901') "exit=$($r.exit) $($r.text)"
}
# keys sol B2: a field that is MISSING or NULL (or of the wrong type) is an incomplete shape, never coerced to false / 0. r1 trusted each of these and answered the ask.
$shape = [ordered]@{
    'n1-hasnext-missing'   = (& $broken { param($o) $o.data.node.userContentEdits.pageInfo.Remove('hasNextPage') })
    'n2-hasnext-null'      = (& $broken { param($o) $o.data.node.userContentEdits.pageInfo.hasNextPage = $null })
    'n3-totalcount-string' = (& $broken { param($o) $o.data.node.userContentEdits.totalCount = '2' })
    'n4-deletedat-missing' = (& $broken { param($o) foreach ($v in $o.data.node.userContentEdits.nodes) { $v.Remove('deletedAt') } })
    'n5-body-case-differs' = (EditsJson 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs.ToUpperInvariant())))
}
$pc = 1070
foreach ($k in $shape.Keys) {
    $pc++
    $r = Run-E "e2$k" $pc $eWs $shape[$k]
    CheckE4 "$k an incomplete or mismatched history shape is refused, not coerced: UNKNOWN reason=edit-history-unreadable, exit 20 (r1: ANSWERED; r5: UNANSWERED)" (IsUnk $r $pc '9901') "exit=$($r.exit) $($r.text)"
}
$r = Run-E 'e1n0-shape-control' 1079 $eWs (& $broken { param($o) })
CheckE1 'n0 control for the n rows: the same history with every field present and typed is trusted: ANSWERED, exit 0' (IsAns $r 1079) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e1c15-seam-absent' 1040 $eWs $null
Check '[E1-guard] c15 the seam file is absent (the history read is not exercised; not a failed read): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1040) "exit=$($r.exit) $($r.text)"
$capOff = if (Select-String -LiteralPath $Script -Pattern 'MaxEditHistoryCalls' -Quiet) { @('-MaxEditHistoryCalls', '0') } else { @() }   # the base scanner has no such parameter (and no history read)
$capOne = if (Select-String -LiteralPath $Script -Pattern 'MaxEditHistoryCalls' -Quiet) { @('-MaxEditHistoryCalls', '1') } else { @() }
$r = Run-E 'e1c16-cap-zero' 1041 $eWs $okHist $capOff
Check '[E1-guard] c16 -MaxEditHistoryCalls 0 (off) with a whitespace-only history: UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1041) "exit=$($r.exit) $($r.text)"
# the per-scan cap with a POSITIVE value (keys fable + sol r1 hardening): eleven qualifying comments, default cap 10 -> the first ten (ascending PR) are read, the eleventh stays dated by its edit
$capDir = Join-Path $WorkRoot 'e1-cap-default'
New-Item -ItemType Directory -Path $capDir -Force | Out-Null
foreach ($i in 1..11) {
    $p = 1200 + $i; $cid = 12000 + $i
    [IO.File]::WriteAllText((Join-Path $capDir "pr-$p.md"), (Feedback $p 'not-merge-ready' $eFb $eHdr), $utf8)
    [IO.File]::WriteAllText((Join-Path $capDir "$p.state.txt"), 'OPEN', $utf8)
    [IO.File]::WriteAllText((Join-Path $capDir "$p.comments.json"), (ConvertTo-Json -InputObject @((CommentU $cid $eC $eEd $eWs), (Comment (22000 + $i) $eAck 'ACK: plan')) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $capDir "$cid.edits.json"), (EditsJson $cid $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))), $utf8)
}
$r = Run-Scan -Dir $capDir -Name 'e1-cap-default'
$capAns = @(1201..1210 | Where-Object { Has $r "^ANSWERED pr=$_ by=$(22000 + $_ - 1200) 2026-10-16T14:00:00Z " }).Count
CheckE4 'k1 default cap 10, eleven qualifying comments: PRs 1201-1210 ANSWERED, PR 1211 UNKNOWN why=cap (the 11th history was not read), exit 20 (r5: UNANSWERED)' (($capAns -eq 10) -and (HasUnk $r 1211 '12011') -and (Has $r '^UNKNOWN pr=1211 .* why=cap ') -and $r.exit -eq 20) "answered=$capAns exit=$($r.exit) $($r.text)"
# (d) an edit BEFORE the ACK (or with no ACK after the comment) needs no history: unchanged behaviour
$r = Run-E 'e1d1-edit-before-ack' 1050 $eWs 'FAIL' @() '2026-10-16T13:30:00Z'
Check '[E1-guard] d1 an edit at 13:30Z before the 14:00Z ACK: ANSWERED (unchanged; an unreadable history does not matter), exit 0' (IsAns $r 1050) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e1d2-no-ack' 1051 $eWs $okHist @() $eEd $eAck -NoAck
Check '[E1-guard] d2 no ACK at all: UNANSWERED dated by the edit (no answer to hide, so the history is not read; deadline unchanged), exit 10' (IsOpen $r 1051) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e1d3-ack-after-edit' 1052 $eWs 'FAIL' @() $eEd '2026-10-16T15:10:00Z'
Check '[E1-guard] d3 the ACK (15:10Z) is newer than the edit (15:00Z): ANSWERED (unchanged), exit 0' ((Has $r '^ANSWERED pr=1052 by=9902 2026-10-16T15:10:00Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# thread pass: a thread ask (any author) edited after the owner's ACK
function Run-ThreadE([string]$Name, [int]$Pr, $Comments, [hashtable]$Files) {
    $dir = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $dir 'pr-800.md'), $busGreen800, $utf8)
    [IO.File]::WriteAllText((Join-Path $dir "$Pr.comments.json"), (ConvertTo-Json -InputObject @($Comments) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $dir 'open-prs.json'), (ConvertTo-Json -InputObject @(@(800, $Pr) | ForEach-Object { [ordered]@{ number = $_ } }) -Depth 4), $utf8)
    foreach ($k in $Files.Keys) { [IO.File]::WriteAllText((Join-Path $dir $k), [string]$Files[$k], $utf8) }
    return Run-Scan -Dir $dir -Name $Name
}
$tC = '2026-11-10T03:00:00Z'; $tAck = '2026-11-10T04:00:00Z'; $tEd = '2026-11-10T05:00:00Z'
$tV0 = "## Grok CoS ask`n`nG9 needs a reply.`n"; $tWs = "## Grok CoS ask`r`n`r`nG9 needs a reply.`r`n"; $tAdd = "## Grok CoS ask`n`nG9 needs a reply.`n`nG10 is new: Please ACK or DISTINGUISH it.`n"   # r3: $tWs is CRLF only (was: "G9  needs a reply.  " + trailing blank lines)
$tAckC = Comment 7602 $tAck "ACK: G9 lands in r6`n"
$r = Run-ThreadE 'e1t1-thread-whitespace' 860 @((CommentU 7601 $tC $tEd $tWs 'grok-bot'), $tAckC) @{ '7601.edits.json' = (EditsJson 7601 $tC $tEd @(@($tC, $tV0), @($tEd, $tWs))) }
CheckE1 't1 r2: thread-only PR: a thread ask edited (whitespace only) after the owner ACK: ANSWERED pr=860 by=7602 ask_src=thread (was UNANSWERED dated by the edit), exit 0' ((Has $r '^ANSWERED pr=860 by=7602 2026-11-10T04:00:00Z author=layibabalola kind=ACK ask_src=thread$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-ThreadE 'e1t2-thread-adds' 861 @((CommentU 7611 $tC $tEd $tAdd 'grok-bot'), (Comment 7612 $tAck "ACK: G9 lands in r6`n")) @{ '7611.edits.json' = (EditsJson 7611 $tC $tEd @(@($tC, $tV0), @($tEd, $tAdd))) }
Check '[E1-guard] t2 thread-only PR: the edit adds a G10 request: UNANSWERED pr=861 ask_utc=05:00:00Z ask_comment=7611 ask_src=thread, exit 10' ((Has $r '^UNANSWERED pr=861 head=unknown ask_utc=2026-11-10T05:00:00Z deadline=2026-11-11T05:00:00Z ask_comment=7611 ask_src=thread$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$tAdd2 = "## Grok CoS ask`n`nG9 needs a reply.`n`nG10 needs a reply too.`n"
$r = Run-ThreadE 'e2t3-thread-adds-no-request-words' 863 @((CommentU 7631 $tC $tEd $tAdd2 'grok-bot'), (Comment 7632 $tAck "ACK: G9 lands in r6`n")) @{ '7631.edits.json' = (EditsJson 7631 $tC $tEd @(@($tC, $tV0), @($tEd, $tAdd2))) }
CheckE2 't3 keys fable B3 (the pr=861 shape): the edit adds "G10 needs a reply too." with no ACK / DISTINGUISH words: UNANSWERED pr=863 ask_utc=05:00:00Z ask_comment=7631 ask_src=thread, exit 10 (r1: ANSWERED)' ((Has $r '^UNANSWERED pr=863 head=unknown ask_utc=2026-11-10T05:00:00Z deadline=2026-11-11T05:00:00Z ask_comment=7631 ask_src=thread$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-ThreadE 'e1t4-thread-untrusted' 864 @((CommentU 7641 $tC $tEd $tWs 'grok-bot'), (Comment 7642 $tAck "ACK: G9 lands in r6`n")) @{ '7641.edits.json' = 'FAIL' }
CheckE4 't4 thread-only PR: an unreadable thread-ask history: UNKNOWN pr=864 (with header_pr=864, counted in files=2), exit 20 (r5: UNANSWERED, exit 10)' ((IsUnk $r 864 '7641') -and (Has $r '^SCAN .* files=2$') -and (PerPrRows $r) -eq 2) "exit=$($r.exit) $($r.text)"
# live path (fake gh): one GraphQL edits call per comment, counted in the header; none when it cannot change a verdict
function GNI([string]$NodeId, [long]$Id, [string]$Created, [string]$Body, [string]$Edited = '') { $o = GN $Id $Created $Body 'layibabalola' $Edited; $o2 = [ordered]@{ id = $NodeId }; foreach ($k in $o.Keys) { $o2[$k] = $o[$k] }; return $o2 }
$lC = '2026-10-15T09:00:00Z'; $lAck = '2026-10-15T09:30:00Z'; $lEd = '2026-10-15T10:00:00Z'
$fdE = New-FakeDir 'e1-live'; FakeRate $fdE 4000 4900
FakeStd $fdE 1101 @((GNI 'IC_e1101' 9911 $lC $eWs $lEd), (GN 9912 $lAck 'ACK: plan'))
PutFx $fdE 'edits.IC_e1101.first.json' (EditsJson 9911 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
FakeStd $fdE 1102 @((GN 9921 $lC $eWs 'layibabalola' $lEd), (GN 9922 $lAck 'ACK: plan'))                     # no node id
FakeStd $fdE 1103 @((GNI 'IC_e1103' 9931 $lC $eWs '2026-10-15T09:20:00Z'), (GN 9932 $lAck 'ACK: plan'))     # edit before the ACK
$r = Run-Live 'e1l-live' @(1101, 1102, 1103) $fdE
CheckE1 'l1 live: the whitespace-only edit after the ACK reads the history (GraphQL node id) and stays ANSWERED pr=1101 by=9912' (Has $r '^ANSWERED pr=1101 by=9912 2026-10-15T09:30:00Z author=layibabalola kind=ACK ask_src=comment$') $r.text
CheckE1 'l2 live: exactly ONE edits call (IC_e1101), although the bus pass and the thread pass both date that comment (cached); no REST call' ((@($r.log | Where-Object { $_ -match '^edits ' }) -join ',') -eq 'edits IC_e1101 first' -and @($r.log | Where-Object { $_ -match '^rest ' }).Count -eq 0) ($r.log -join ' | ')
CheckE1 'l3 live header: calls_graphql counts the edits call and calls_by_kind ends ,edits:1 (no edits_skipped field when nothing was skipped)' (Has $r ';calls_rest_core=0;calls_graphql=10;calls_by_kind=list:0,comments:3,reviews:3,threads:3,pages:0,edits:1;calls_rate_limit=1 ') $r.text
CheckE4 'l4 live: a comment row with no node id cannot be read: UNKNOWN pr=1102 why=no-node-id, no call, exit 20 (r5: UNANSWERED)' ((HasUnk $r 1102 '9921') -and (Has $r '^UNKNOWN pr=1102 .* why=no-node-id ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
Check '[E1-guard] l5 live: an edit before the ACK stays ANSWERED pr=1103 and reads no history' ((Has $r '^ANSWERED pr=1103 by=9932 ') -and -not ($r.log -match 'IC_e1103')) ($r.log -join ' | ')
$fdE2 = New-FakeDir 'e1-live-cap'; FakeRate $fdE2 4000 4900
FakeStd $fdE2 1104 @((GNI 'IC_e1104' 9941 $lC $eWs $lEd), (GN 9942 $lAck 'ACK: plan'))
PutFx $fdE2 'edits.IC_e1104.first.json' (EditsJson 9941 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
$r = Run-Live 'e1l-live-cap' @(1104) $fdE2 $capOff
Check '[E1-guard] l6 live -MaxEditHistoryCalls 0: no edits call, UNANSWERED pr=1104 dated by the edit, and the header keeps its old shape (no edits: field)' ((Has $r '^UNANSWERED pr=1104 head=01234567 ask_utc=2026-10-15T10:00:00Z ') -and -not ($r.log -match '^edits ') -and (Has $r 'calls_by_kind=list:0,comments:1,reviews:1,threads:1,pages:0;calls_rate_limit=1 ')) "$($r.text) || $($r.log -join ' | ')"
# live cap 1 with two qualifying comments (keys fable + sol r1 hardening): one read, the second comment fail-closed and COUNTED (edits_skipped:1)
$fdE3 = New-FakeDir 'e2-live-cap1'; FakeRate $fdE3 4000 4900
foreach ($p in 1105, 1106) {
    FakeStd $fdE3 $p @((GNI "IC_e$p" (9900 + $p) $lC $eWs $lEd), (GN (19900 + $p) $lAck 'ACK: plan'))
    PutFx $fdE3 "edits.IC_e$p.first.json" (EditsJson (9900 + $p) $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
}
$r = Run-Live 'e2l-live-cap1' @(1105, 1106) $fdE3 $capOne
CheckE2 'l7 live -MaxEditHistoryCalls 1, two qualifying comments: exactly one edits call (IC_e1105), PR 1105 ANSWERED, PR 1106 UNKNOWN why=cap (r5: UNANSWERED), header ,edits:1,edits_skipped:1' (((@($r.log | Where-Object { $_ -match '^edits ' }) -join ',') -eq 'edits IC_e1105 first') -and (Has $r '^ANSWERED pr=1105 by=21005 ') -and (HasUnk $r 1106 '11006') -and $r.exit -eq 20 -and (Has $r ',pages:0,edits:1,edits_skipped:1;calls_rate_limit=1 ')) "$($r.text) || $($r.log -join ' | ')"
# live breaker (keys fable r1 hardening): the first edits call FAILS (no fixture: gh exits 1), so the scan makes no further edits call; both comments stay dated by their edit
$fdE4 = New-FakeDir 'e2-live-breaker'; FakeRate $fdE4 4000 4900
foreach ($p in 1107, 1108) { FakeStd $fdE4 $p @((GNI "IC_e$p" (9900 + $p) $lC $eWs $lEd), (GN (19900 + $p) $lAck 'ACK: plan')) }
PutFx $fdE4 'edits.IC_e1108.first.json' (EditsJson 11008 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
$r = Run-Live 'e2l-live-breaker' @(1107, 1108) $fdE4
CheckE2 'l8 live: a FAILED edits call (IC_e1107) stops the rest: one edits call only, PR 1107 and PR 1108 both UNKNOWN, exit 20, header ,edits:1,edits_skipped:1 (r1: called again and answered 1108; r5: both UNANSWERED)' (((@($r.log | Where-Object { $_ -match '^edits ' }) -join ',') -eq 'edits IC_e1107 first') -and (HasUnk $r 1107 '11007') -and (HasUnk $r 1108 '11008') -and (Has $r '^UNKNOWN pr=1108 .* why=breaker ') -and $r.exit -eq 20 -and (Has $r ',pages:0,edits:1,edits_skipped:1;calls_rate_limit=1 ')) "$($r.text) || $($r.log -join ' | ')"
# -GhDataDir seam (keys fable r1 hardening: no row used it): <N>.view.json / <N>.api.json plus <comment id>.edits.json in the same dir
function Run-GhE([string]$Name, [int]$Pr, [string]$Hist) {
    $dir = Join-Path $WorkRoot $Name
    $bus3 = Join-Path $dir 'bus'; $gd = Join-Path $dir 'gh'
    New-Item -ItemType Directory -Path (Join-Path $bus3 'cos-feedback\mlv-app'), $gd -Force | Out-Null
    & git -C $bus3 init -q -b master 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $bus3 "cos-feedback\mlv-app\pr-$Pr.md"), (Feedback $Pr 'not-merge-ready' "Review body.`n"), $utf8)
    & git -C $bus3 add cos-feedback 2>&1 | Out-Null
    & git -C $bus3 -c user.name=t -c user.email=t@example.invalid commit -q -m 'e1 ghdata fixture' 2>&1 | Out-Null
    $list = Join-Path $dir 'list.json'
    [IO.File]::WriteAllText($list, ('[{"number":' + $Pr + ',"state":"OPEN"}]'), $utf8)
    [IO.File]::WriteAllText((Join-Path $gd "$Pr.view.json"), '{"state":"OPEN"}', $utf8)
    $rows = @([ordered]@{ id = 9951; user = [ordered]@{ login = 'layibabalola' }; created_at = $lC; updated_at = $lEd; body = $eWs }, [ordered]@{ id = 9952; user = [ordered]@{ login = 'layibabalola' }; created_at = $lAck; updated_at = $lAck; body = 'ACK: plan' })
    [IO.File]::WriteAllText((Join-Path $gd "$Pr.api.json"), (ConvertTo-Json -InputObject @(, $rows) -Depth 6 -Compress), $utf8)
    [IO.File]::WriteAllText((Join-Path $gd '9951.edits.json'), $Hist, $utf8)
    $of = Join-Path $dir 'out.md'
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus3 -Ref master -OutFile $of -Repo $repo -PrStateFile $list -GhDataDir $gd 2>&1
    $code = $LASTEXITCODE
    return @{ exit = $code; lines = @($lines | ForEach-Object { "$_" }); text = (@($lines) -join "`n"); outFile = $of }
}
$r = Run-GhE 'e1g1-ghdata' 1110 (EditsJson 9951 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
CheckE1 'g1 -GhDataDir seam: a whitespace-only history in <id>.edits.json beside <N>.api.json: ANSWERED pr=1110 by=9952, exit 0' ((Has $r '^ANSWERED pr=1110 by=9952 2026-10-15T09:30:00Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-GhE 'e1g2-ghdata-fail' 1111 'FAIL'
CheckE4 'g2 -GhDataDir seam: <id>.edits.json = FAIL: UNKNOWN pr=1111 why=read-failed, exit 20 (r5: UNANSWERED, exit 10)' ((IsUnk $r 1111 '9951') -and (Has $r '^UNKNOWN pr=1111 .* why=read-failed ')) "exit=$($r.exit) $($r.text)"
# (x) r6: what an unreadable history does and does not hide. Ask 9901 (created 13:00Z, edited 15:00Z, history FAIL), owner ACK 9902 at 14:00Z; everything else is proven.
$xAsk = CommentU 9901 $eC $eEd $eWs; $xAck = Comment 9902 $eAck 'ACK: plan'; $xFail = @{ '9901.edits.json' = 'FAIL' }
$r = Run-CaseE 'e4x1-proven-owner-ask' 1401 (Feedback 1401 'not-merge-ready' $eFb $eHdr) @($xAsk, $xAck, (Comment 9903 $eMid 'ACK required on G4.')) $xFail
CheckE4 'x1 a PROVEN owner ask at 14:30Z with no answer after it stays UNANSWERED, dated by that proven ask (14:30Z; r5: the unread edit, 15:00Z), exit 10, unknown=0' ((IsOpen $r 1401 '2026-10-16T14:30:00Z') -and (Has $r ' unknown=0$')) "exit=$($r.exit) $($r.text)"
$r = Run-CaseE 'e4x2-later-ack' 1402 (Feedback 1402 'not-merge-ready' $eFb $eHdr) @($xAsk, $xAck, (Comment 9903 '2026-10-16T16:00:00Z' 'ACK: again')) $xFail
Check '[E4-guard] x2 a second owner ACK at 16:00Z is newer than the edit: ANSWERED by 9903 whatever the history says, exit 0' ((Has $r '^ANSWERED pr=1402 by=9903 ') -and $r.exit -eq 0 -and (Has $r ' unknown=0$')) "exit=$($r.exit) $($r.text)"
$xOpen = '[{"number":1403}]'
$r = Run-CaseE 'e4x3-thread-ask-not-hidden' 1403 (Feedback 1403 'not-merge-ready' $eFb $eHdr) @($xAsk, $xAck, (Comment 9904 $eMid "## Grok CoS ask`n`nG9 needs a reply.`n" 'grok-bot')) ($xFail + @{ 'open-prs.json' = $xOpen })
CheckE4 'x3 the bus row is UNKNOWN, and a proven thread ask (bot, 14:30Z, no answer) is still printed UNANSWERED: both listed, footer unanswered=1 unknown=1, files=2, exit 20 (r6: 10)' ((Has $r '^UNKNOWN pr=1403 reason=edit-history-unreadable comment=9901 ') -and (Has $r '^UNANSWERED pr=1403 head=unknown ask_utc=2026-10-16T14:30:00Z deadline=\S+ ask_comment=9904 ask_src=thread$') -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=0 skipped=0 unknown=1$') -and (Has $r '^SCAN .* files=2$') -and (PerPrRows $r) -eq 2 -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$xBot = CommentU 9905 $eC $eEd "## Grok CoS ask`n`nG9  needs a reply.`n" 'grok-bot'
$r = Run-CaseE 'e4x4-thread-unknown-bus-answered' 1404 (Feedback 1404 'not-merge-ready' $eFb $eHdr) @($xBot, $xAck) @{ '9905.edits.json' = 'FAIL'; 'open-prs.json' = '[{"number":1404}]' }
CheckE4 'x4 bus PR: the header ask is ANSWERED, the thread ask has an unreadable history: one UNKNOWN thread row with header_pr=1404, files=2, exit 20 (r5: UNANSWERED)' ((Has $r '^ANSWERED pr=1404 by=9902 ') -and (Has $r '^UNKNOWN pr=1404 reason=edit-history-unreadable comment=9905 why=read-failed header_pr=1404$') -and -not (Has $r '^UNANSWERED ') -and (Has $r '^SCAN .* files=2$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = Run-CaseE 'e4x5-one-unknown-row' 1405 (Feedback 1405 'not-merge-ready' $eFb $eHdr) @((CommentU 9901 $eC $eEd "## CoS ask`n`nACK  required on G3.`n"), $xAck) ($xFail + @{ 'open-prs.json' = '[{"number":1405}]' })
CheckE4 'x5 one comment that is an ask in BOTH passes gives ONE UNKNOWN row, files=1, unknown=1, exit 20' ((IsUnk $r 1405 '9901') -and (Has $r '^SCAN .* files=1$') -and (PerPrRows $r) -eq 1) "exit=$($r.exit) $($r.text)"
$xMix = Join-Path $WorkRoot 'e4x6-both-kinds'; New-Item -ItemType Directory -Path $xMix -Force | Out-Null
foreach ($xp in 1406, 1407) {
    [IO.File]::WriteAllText((Join-Path $xMix "pr-$xp.md"), (Feedback $xp 'not-merge-ready' $eFb $eHdr), $utf8); [IO.File]::WriteAllText((Join-Path $xMix "$xp.state.txt"), 'OPEN', $utf8)
    [IO.File]::WriteAllText((Join-Path $xMix "$xp.comments.json"), (ConvertTo-Json -InputObject @($(if ($xp -eq 1406) { @($xAsk, $xAck) } else { @() })) -Depth 6), $utf8)
}
[IO.File]::WriteAllText((Join-Path $xMix '9901.edits.json'), 'FAIL', $utf8)
$r = Run-Scan -Dir $xMix -Name 'e4x6-both-kinds'
CheckE4 'x6 r7 hub ruling 1: one unreadable history (1406 UNKNOWN) and one open ask (1407 UNANSWERED): both listed, unanswered=1 unknown=1, exit 20 (r6: 10, which the merge gate reads as blind for every PR)' ((HasUnk $r 1406 '9901') -and (Has $r '^UNANSWERED pr=1407 ') -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=0 skipped=0 unknown=1$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# (y) r6 (key fable r5 B1): line endings and line starts
$yV0 = "ACK required on G1.`n`r [ACK required on G2]: #g2`n"; $yV1 = "ACK required on G1.`n`r     [ACK required on G2]: #g2`n"
$r = Run-E 'e4y1-lone-cr-indent' 1411 $yV1 (H2 $yV0 $yV1)
CheckE4 'y1 fable B1: after a LONE CR, 1 -> 5 spaces turns a hidden link definition into a visible code block: UNANSWERED ask_utc=15:00:00Z, exit 10 (r5: ANSWERED by 9902)' (IsOpen $r 1411) "exit=$($r.exit) $($r.text)"
$yB0 = "ACK required on G1.`n`nmore`n"; $yB1 = "ACK required on G1.`n    `nmore`n"
$r = Run-E 'e4y2-blank-line-indent' 1412 $yB1 (H2 $yB0 $yB1)
CheckE4 'y2 hub ruling 2: whitespace added at the start of a whitespace-only line is a real edit: UNANSWERED ask_utc=15:00:00Z, exit 10 (r5: ANSWERED)' (IsOpen $r 1412) "exit=$($r.exit) $($r.text)"
$yC0 = "ACK required on G1.`r`rSee G2.`n"; $yC1 = "ACK required on G1.`n`nSee G2.`n"
$r = Run-E 'e4y3-cr-to-lf' 1413 $yC1 (H2 $yC0 $yC1)
Check '[E4-guard] y3 a lone CR rewritten as LF is a real edit (only CRLF and LF are the same ending): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1413) "exit=$($r.exit) $($r.text)"
# (s) r6 (adversary pass A1 on 4bf3d3c1): the history is bound to the comment by EXACT characters. PowerShell -cne ignores a soft hyphen (U+00AD), so a history whose newest text, or whose node body, is
# not the comment's text was trusted and the 14:00Z ACK answered the ask. CheckE4: red on r5 as well.
$sBody = 'ACK required on safemode.'; $sSoft = "ACK required on safe$([char]0xAD)mode."
$r = Run-E 'e4s1-soft-hyphen-newest' 1501 $sBody (EditsJson 9901 $eC $eEd @(@($eC, $sSoft), @($eEd, $sSoft)) -1 $false $sBody)
CheckE4 's1 adversary A1: the newest version differs from the current body only by a soft hyphen: UNKNOWN why=newest-not-current, exit 20 (4bf3d3c1 and r5: ANSWERED, exit 0)' ((IsUnk $r 1501 '9901') -and (Has $r ' why=newest-not-current ')) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e4s2-soft-hyphen-node-body' 1502 $sBody (EditsJson 9901 $eC $eEd @(@($eC, $sSoft), @($eEd, $sSoft)) -1 $false $sSoft)
CheckE4 's2 adversary A1 (its line 502 variant): the node body and both versions hold the soft hyphen, the comment does not: UNKNOWN why=body-differs, exit 20 (4bf3d3c1 and r5: ANSWERED)' ((IsUnk $r 1502 '9901') -and (Has $r ' why=body-differs ')) "exit=$($r.exit) $($r.text)"
$sObj = EditsObj 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)); $sObj.data.node.databaseId = "99$([char]0xAD)01"
$r = Run-E 'e4s3-soft-hyphen-id' 1503 $eWs (ObjJson $sObj)
#   was (r1): ... UNKNOWN why=other-comment ... ((IsUnk $r 1503 '9901') -and (Has $r ' why=other-comment '))   COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary a40ab9b5 A9): a JSON STRING databaseId is a mistyped field,
#   so the answer is broken before any proof (why=read-failed, the breaker trips); the row still requires UNKNOWN, exit 20, never ANSWERED. A numeric look-alike is impossible in JSON.
CheckE4 's3 adversary A1 (its line 497 variant): a databaseId that only looks equal (99<soft hyphen>01): UNKNOWN why=read-failed (r2: a string databaseId is a broken answer; r1: why=other-comment), exit 20 (4bf3d3c1 and r5: ANSWERED)' ((IsUnk $r 1503 '9901') -and ((Has $r ' why=other-comment ') -or (Has $r ' why=read-failed '))) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e4s4-soft-hyphen-edit' 1504 $sBody (H2 $sSoft $sBody)
Check '[E4-guard] s4 an edit that removes a soft hyphen is a real edit (the step compare was exact already): UNANSWERED ask_utc=15:00:00Z, exit 10' (IsOpen $r 1504) "exit=$($r.exit) $($r.text)"
# (z) r6 (key fable r5 hardening): an ask is found through inner space runs, so a forgiven edit cannot create one
$r = Run-ThreadE 'e4z1-thread-two-spaces' 871 @((Comment 7711 $tC "Review`n`nACK  REQUIRED on G9.`n" 'grok-bot')) @{}
CheckE4 'z1 an UNEDITED thread comment with "ACK  REQUIRED" (two spaces) is an ask from 03:00Z: UNANSWERED pr=871 ask_comment=7711, exit 10 (r5: no row until the edit)' ((Has $r '^UNANSWERED pr=871 head=unknown ask_utc=2026-11-10T03:00:00Z deadline=2026-11-11T03:00:00Z ask_comment=7711 ask_src=thread$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-CaseE 'e4z2-bus-inner-run' 1421 (Feedback 1421 'merge-when-ci-green') @((Comment 9906 $eC 'Reply starting with "      ACK so we can close it.')) @{}
CheckE4 'z2 the bus pass too: an owner comment whose request has a long inner space run is an ask: UNANSWERED pr=1421 ask_src=comment, exit 10 (r5: NOASK)' ((Has $r '^UNANSWERED pr=1421 .* ask_utc=2026-10-16T13:00:00Z .* ask_src=comment$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-ThreadE 'e4z3-heading-after-cr' 872 @((Comment 7721 $tC "Review`r## Grok CoS ask`rG9 needs a reply.`r" 'grok-bot')) @{}
CheckE4 'z3 a heading after a lone CR is read as a heading: UNANSWERED pr=872 ask_comment=7721, exit 10 (r5: no row)' ((Has $r '^UNANSWERED pr=872 .* ask_comment=7721 ask_src=thread$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# (p) generated inputs against an independent oracle, on the scanner's own functions (read out of $Script with the parser; the scan itself is not run). Fixed seed.
$pNeed = @('ConvertTo-EditWsNorm', 'Test-EditFormatOnly', 'Get-AskProbes', 'Test-ThreadAsk', 'Test-ThreadAskText', 'Test-OwnerCommentAsk', 'HasAskText', 'Test-FollowUpAsk', 'Parse-AdvisoryLead', 'Test-ThreadPublication')
$pErr = $null; $pTok = $null
$pAst = [Management.Automation.Language.Parser]::ParseFile($Script, [ref]$pTok, [ref]$pErr)
$pFns = @($pAst.FindAll({ param($x) $x -is [Management.Automation.Language.FunctionDefinitionAst] -and $pNeed -contains $x.Name }, $true))
$pRx = @($pAst.FindAll({ param($x) $x -is [Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -eq '$script:EditPrefixRx' }, $true))
$pSrc = (@($pRx | ForEach-Object { $_.Extent.Text }) + @($pFns | ForEach-Object { $_.Extent.Text })) -join "`n"
$pMod = if ($pRx.Count -eq 1 -and $pFns.Count -ge 1) { New-Module -ScriptBlock ([scriptblock]::Create($pSrc + "`nExport-ModuleMember -Function *")) } else { $null }
$pCall = { param([string]$Fn, [object[]]$A) & $pMod { param($f, $a) & $f @a } $Fn $A }
# the oracle: one character at a time, no regex. Returns the lines of a text (CRLF, LF and lone CR each end one).
function Get-OracleLines([string]$T) {
    $ls = [Collections.Generic.List[string]]::new(); $cur = ''; $i = 0
    while ($i -lt $T.Length) {
        if ($T[$i] -eq "`r") { $ls.Add($cur); $cur = ''; if ($i + 1 -lt $T.Length -and $T[$i + 1] -eq "`n") { $i++ } }
        elseif ($T[$i] -eq "`n") { $ls.Add($cur); $cur = '' }
        else { $cur += $T[$i] }
        $i++
    }
    $ls.Add($cur); return , $ls
}
function Get-OracleLead([string]$L) { $k = 0; while ($k -lt $L.Length -and ($L[$k] -eq ' ' -or $L[$k] -eq "`t")) { $k++ }; return $L.Substring(0, $k) }
$rng = [Random]::new(20261203); $pEnds = @("`r`n", "`n", "`r"); $pAtoms = @(' ', '  ', "`t", 'a', 'B9', '> ', '- ', '1. ', '[x]: #g', '    ', '#', '.')
$pBad = ''; $pN = 0
if ($null -ne $pMod -and @($pFns | Where-Object { $_.Name -eq 'ConvertTo-EditWsNorm' }).Count -eq 1) {
    foreach ($case in 1..1500) {
        $txt = ''
        foreach ($li in 1..$rng.Next(2, 7)) { foreach ($ai in 1..$rng.Next(1, 6)) { $txt += $pAtoms[$rng.Next($pAtoms.Count)] }; $txt += $pEnds[$rng.Next(3)] }
        $txt += 'Z'   # a visible last line, so no trailing blank line is dropped
        $norm = [string](& $pCall 'ConvertTo-EditWsNorm' @($txt)); $pN++
        $la = Get-OracleLines $txt; $lb = Get-OracleLines $norm
        $ok = ($la.Count -eq $lb.Count)
        if ($ok) { for ($q = 0; $q -lt $la.Count; $q++) { if ((Get-OracleLead $la[$q]) -cne (Get-OracleLead $lb[$q]) -or -not [string]::Equals(($la[$q] -replace '[ \t]', ''), ($lb[$q] -replace '[ \t]', ''), [StringComparison]::Ordinal)) { $ok = $false; break } } }
        if (-not $ok) { $pBad = "case=$case in=$(ConvertTo-Json $txt) out=$(ConvertTo-Json $norm)"; break }
    }
}
CheckE4 "p1 generated (seed 20261203, 1500 texts with CRLF / LF / CR endings): the normaliser never joins two lines and keeps every line's leading whitespace (r5: joins lines at a lone CR)" ($pN -eq 1500 -and -not $pBad) "n=$pN $pBad"
$pAsks = @("ACK REQUIRED on G9.", "## Grok CoS ask", "Please ACK or DISTINGUISH this.", "## Grok G4 ask", 'Reply starting with " ACK now.', 'ACK required on G1.', 'Reply ACK: <plan or ETA>.', 'plain note, no request', 'the r3 key run reads the wrong head')
$pBad = ''; $pN = 0; $pPos = 0
if ($null -ne $pMod -and @($pFns | Where-Object { $_.Name -eq 'Test-OwnerCommentAsk' }).Count -eq 1) {
    foreach ($case in 1..1500) {
        $one = "Status note.`n" + $pAsks[$rng.Next($pAsks.Count)] + $pEnds[$rng.Next(3)] + $pAsks[$rng.Next($pAsks.Count)] + "`n"
        # the same text with every inner space run given another length (never at a line start)
        $two = ''
        #   was (r6..r2): every inner space run given another length. r3: only CRLF = LF is formatting-only, so the partner differs by line endings only (LF -> CRLF at random)
        foreach ($ch in $one.ToCharArray()) { if ($ch -eq "`n" -and -not $two.EndsWith("`r") -and $rng.Next(2) -eq 1) { $two += "`r`n" } else { $two += $ch } }
        $pN++
        if (-not (& $pCall 'Test-EditFormatOnly' @($one, $two))) { continue }
        $pPos++
        $a1 = [bool](& $pCall 'Test-ThreadAsk' @($one)); $a2 = [bool](& $pCall 'Test-ThreadAsk' @($two)); $b1 = [bool](& $pCall 'Test-OwnerCommentAsk' @($one, $false)); $b2 = [bool](& $pCall 'Test-OwnerCommentAsk' @($two, $false))
        $c1 = [bool](& $pCall 'Test-ThreadAskText' @($one))
        if ($a1 -ne $a2 -or $b1 -ne $b2 -or ($c1 -and -not $a1)) { $pBad = "case=$case thread=$a1/$a2 owner=$b1/$b2 raw=$c1 one=$(ConvertTo-Json $one) two=$(ConvertTo-Json $two)"; break }
    }
}
CheckE4 'p2 generated (1500 texts): two texts the edit test calls equal are always classified the same way by the thread and the bus ask test, and no text that was an ask before stops being one' ($pN -eq 1500 -and $pPos -gt 500 -and -not $pBad) "n=$pN equal=$pPos $pBad"
# ---- r8 (key opus r7, CHANGES_REQUESTED on patch 45e089c8). CheckE5 rows are the r8 rows: run with -ScriptPath <the r7 post-image> and `E5_ROWS failed` must equal `total`.
$e5Total = 0; $e5Fail = 0
function CheckE5([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e5Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E5] $Name" } else { $script:fail++; $script:e5Fail++; Write-Output "FAIL [E5] $Name :: $Detail" }
}
# (v) the blocker: CRLF was replaced by LF twice on each history version (Read-EditVersions, then ConvertTo-EditWsNorm), so CR CR LF (a lone CR, then CRLF: two line endings, one blank line)
# became ONE LF. Row w4 in CR CR LF: the edit that removes that blank line was judged formatting-only and answered by the older ACK.
$vHid = "Status note.`r`r`n[ACK required on G2]: #g2`n"; $vShown = "Status note.`r`n[ACK required on G2]: #g2`n"
$r = Run-E 'e5v1-crcrlf-linkdef-unhidden' 1601 $vShown (H2 $vHid $vShown)
CheckE5 'v1 opus r7 blocker (row w4 with CR CR LF): removing the blank line of a CR CR LF turns a hidden link definition into visible text: UNANSWERED ask_utc=15:00:00Z, exit 10 (r7: ANSWERED by 9902, exit 0)' (IsOpen $r 1601) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e5v2-crcrlf-newest' 1602 $vHid (H2 $vShown $vHid)
CheckE5 'v2 the same edit the other way (CR CR LF in the NEWEST version and in the comment body): a blank line added, UNANSWERED ask_utc=15:00:00Z, exit 10 (r7: ANSWERED)' (IsOpen $r 1602) "exit=$($r.exit) $($r.text)"
$vCrlf = "Status note.`r`n`r`n[ACK required on G2]: #g2`r`n"; $vLf = "Status note.`n`n[ACK required on G2]: #g2`n"
$r = Run-E 'e5v3-crlf-to-lf' 1603 $vLf (H2 $vCrlf $vLf)
Check '[E5-guard] v3 CRLF -> LF everywhere (same lines, same blank line) stays formatting-only: ANSWERED by 9902, exit 0' (IsAns $r 1603) "exit=$($r.exit) $($r.text)"
# (h) hardening 1: the bus row of an unread history names its PR for the merge gate also when the bus header has no pr: line (the thread row already wrote header_pr=<n>).
$hFb = (Feedback 1611 'not-merge-ready' $eFb $eHdr).Replace("`npr: 1611`n", "`n")
$r = Run-CaseE 'e5h1-bus-unknown-no-header-pr' 1611 $hFb @($xAsk, $xAck) $xFail
CheckE5 'h1 opus r7 hardening 1: a bus file whose header has no pr: line, ask 9901 edited after the ACK, history FAIL: the UNKNOWN row ends header_pr=1611, so the merge gate does not read it as blind for every PR, exit 20 (r7: no header_pr)' (IsUnk $r 1611 '9901') "exit=$($r.exit) $($r.text)"
# hardening 2: a GraphQL answer whose errors are all NOT_FOUND (this comment deleted or hidden between the reads) is not an outage: the breaker stays off and the next history is still read.
$hNf = '{"data":{"node":null},"errors":[{"type":"NOT_FOUND","path":["node"],"locations":[{"line":1,"column":12}],"message":"Could not resolve to a node with the global id of ''IC_x''"}]}'
$hRl = '{"data":null,"errors":[{"type":"RATE_LIMITED","message":"API rate limit exceeded for user ID 1."}]}'
function Run-HBreaker([string]$Name, [string]$FirstHist) {
    $hd = Join-Path $WorkRoot $Name; New-Item -ItemType Directory -Path $hd -Force | Out-Null
    foreach ($hp2 in 1621, 1622) {
        $hid = 9900 + 10 * ($hp2 - 1619)
        [IO.File]::WriteAllText((Join-Path $hd "pr-$hp2.md"), (Feedback $hp2 'not-merge-ready' $eFb $eHdr), $utf8); [IO.File]::WriteAllText((Join-Path $hd "$hp2.state.txt"), 'OPEN', $utf8)
        [IO.File]::WriteAllText((Join-Path $hd "$hp2.comments.json"), (ConvertTo-Json -InputObject @((CommentU $hid $eC $eEd $eWs), (Comment ($hid + 1) $eAck 'ACK: plan')) -Depth 6), $utf8)
    }
    [IO.File]::WriteAllText((Join-Path $hd '9920.edits.json'), $FirstHist, $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9930.edits.json'), (EditsJson 9930 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))), $utf8)
    return Run-Scan -Dir $hd -Name $Name
}
$r = Run-HBreaker 'e5h2-breaker-not-found' $hNf
CheckE5 'h2 opus r7 hardening 2: the first history answers NOT_FOUND for its node: PR 1621 UNKNOWN why=node-not-found, PR 1622 (readable, whitespace-only) ANSWERED by 9931, unknown=1, exit 20 (r7: PR 1622 UNKNOWN why=breaker)' ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1621 .* why=node-not-found ') -and (Has $r '^ANSWERED pr=1622 by=9931 ') -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=1 skipped=0 unknown=1$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = Run-HBreaker 'e5h3-breaker-rate-limited' $hRl
Check '[E5-guard] h3 an error of another type (RATE_LIMITED) is an outage: the breaker trips, PR 1622 UNKNOWN why=breaker, exit 20' ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = Run-HBreaker 'e5h5-breaker-fail' 'FAIL'
Check '[E5-guard] h5 an unreadable answer (FAIL) still trips the breaker: PR 1622 UNKNOWN why=breaker, exit 20' ((Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# adversary pass afee60b1 A2 (introduced, minor): only GitHub's exact NOT_FOUND shape is comment-local; a malformed answer that merely mentions NOT_FOUND still trips the breaker.
$hBadNf = [ordered]@{
    'e5h7a-errors-object'  = '{"data":{"node":null},"errors":{"type":"NOT_FOUND","path":["node"]}}'
    'e5h7b-top-array'      = '[{"data":{"node":null},"errors":[{"type":"NOT_FOUND","path":["node"]}]}]'
    'e5h7c-type-array'     = '{"data":{"node":null},"errors":[{"type":["NOT_FOUND"],"path":["node"]}]}'
    'e5h7d-no-data'        = '{"errors":[{"type":"NOT_FOUND","path":["node"]}]}'
    'e5h7e-node-not-null'  = '{"data":{"node":{"databaseId":9920}},"errors":[{"type":"NOT_FOUND","path":["node"]}]}'
    'e5h7f-other-path'     = '{"data":{"node":null},"errors":[{"type":"NOT_FOUND","path":["viewer"]}]}'
}
$hBadMiss = @(foreach ($k in $hBadNf.Keys) { $r = Run-HBreaker $k $hBadNf[$k]; if (-not ((Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and -not (Has $r ' why=node-not-found ') -and $r.exit -eq 20)) { "$k exit=$($r.exit) $($r.text)" } })
CheckE5 'h7 adversary A2: six malformed answers that mention NOT_FOUND (errors an object, a top-level array, type an array, no data, a non-null node, another path) are NOT comment-local: the breaker trips, PR 1622 why=breaker, exit 20 (afee60b1: node-not-found for the first five)' ($hBadMiss.Count -eq 0) ($hBadMiss -join ' || ')
# adversary pass afee60b1 A1 (introduced, major): only -MaxEditHistoryCalls 0 turns the reads off; a negative value was taken as "off" too and dated a whitespace-only edit (UNANSWERED, exit 10).
$r = Run-E 'e5h8-negative-cap' 1631 $eWs $okHist @('-MaxEditHistoryCalls', '-1')
CheckE5 'h8 adversary A1: -MaxEditHistoryCalls -1 is refused before any row is written: no ANSWERED / UNANSWERED row and an exit outside 0 / 10 / 20, so every reader is blind (afee60b1: UNANSWERED, exit 10)' (-not (Has $r '^(ANSWERED|UNANSWERED|NOASK|UNKNOWN) pr=1631 ') -and $r.exit -notin @(0, 10, 20)) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e5h9-zero-cap' 1632 $eWs $okHist @('-MaxEditHistoryCalls', '0')
Check '[E5-guard] h9 -MaxEditHistoryCalls 0 still turns the reads off by request: UNANSWERED dated by the edit (15:00Z), exit 10' (IsOpen $r 1632) "exit=$($r.exit) $($r.text)"
$fdE5 = New-FakeDir 'e5-live-not-found'; FakeRate $fdE5 4000 4900
foreach ($p in 1131, 1132) { FakeStd $fdE5 $p @((GNI "IC_e$p" (9900 + $p) $lC $eWs $lEd), (GN (19900 + $p) $lAck 'ACK: plan')) }
PutFx $fdE5 'edits.IC_e1131.first.json' $hNf
PutFx $fdE5 'edits.IC_e1132.first.json' (EditsJson 11032 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
$r = Run-Live 'e5l-live-not-found' @(1131, 1132) $fdE5
CheckE5 'h4 live (fake gh, exit 0): the first edits call answers NOT_FOUND: PR 1131 UNKNOWN why=node-not-found, the second history is still read (two edits calls) and PR 1132 is ANSWERED by 21032, exit 20 (r7: one call, 1132 why=breaker)' (((@($r.log | Where-Object { $_ -match '^edits ' }) -join ',') -eq 'edits IC_e1131 first,edits IC_e1132 first') -and (HasUnk $r 1131 '11031') -and (Has $r '^UNKNOWN pr=1131 .* why=node-not-found ') -and (Has $r '^ANSWERED pr=1132 by=21032 ') -and $r.exit -eq 20) "$($r.text) || $($r.log -join ' | ')"
# (q) differential (FIX-ROUND-CLASS-SWEEP-1 item 4): the scanner's history path (Read-EditVersions, then Test-EditFormatOnly) on generated version pairs against a character oracle. Fixed seed.
# Oracle: CRLF, LF and a lone CR each end ONE line; CRLF and LF are the same ending. Two versions with a different number of lines are never formatting-only; two that differ only by CRLF <-> LF always are.
$qNeed = @('ToUtc', 'Read-EditVersions', 'ConvertTo-EditWsNorm', 'Test-EditFormatOnly')
$qFns = @($pAst.FindAll({ param($x) $x -is [Management.Automation.Language.FunctionDefinitionAst] -and $qNeed -contains $x.Name }, $true))
$qSrc = "`$inv = [Globalization.CultureInfo]::InvariantCulture`n" + ((@($pRx | ForEach-Object { $_.Extent.Text }) + @($qFns | ForEach-Object { $_.Extent.Text })) -join "`n")
$qMod = if ($pRx.Count -eq 1 -and $qFns.Count -eq 4) { New-Module -ScriptBlock ([scriptblock]::Create($qSrc + "`nExport-ModuleMember -Function *")) } else { $null }
function Get-QLineCount([string]$T) { $k = 1; for ($i = 0; $i -lt $T.Length; $i++) { if ($T[$i] -eq "`n") { $k++ } elseif ($T[$i] -eq "`r") { $k++; if ($i + 1 -lt $T.Length -and $T[$i + 1] -eq "`n") { $i++ } } }; return $k }
function Get-QCanon([string]$T) { $sb = [Text.StringBuilder]::new(); for ($i = 0; $i -lt $T.Length; $i++) { if ($T[$i] -eq "`r" -and $i + 1 -lt $T.Length -and $T[$i + 1] -eq "`n") { [void]$sb.Append("`n"); $i++ } else { [void]$sb.Append($T[$i]) } }; return $sb.ToString() }
$qInv = [Globalization.CultureInfo]::InvariantCulture
$qC = @{ id = '9901'; created = [datetimeoffset]::Parse($eC, $qInv); updated = [datetimeoffset]::Parse($eEd, $qInv); body = '' }
$qRng = [Random]::new(20261204); $qEnds = @("`r`n", "`n", "`r", "`r`r`n"); $qAtoms = @('a', 'B9', ' ', '  ', '[x]: #g', '> ', '- ', '    ')
$qBad = ''; $qN = 0; $qDiff = 0; $qSame = 0
if ($null -ne $qMod) {
    foreach ($case in 1..1500) {
        $t0 = ''
        foreach ($li in 1..$qRng.Next(2, 6)) { foreach ($ai in 1..$qRng.Next(1, 4)) { $t0 += $qAtoms[$qRng.Next($qAtoms.Count)] }; $t0 += $qEnds[$qRng.Next($qEnds.Count)] }
        $t0 += 'Z'
        $pos = @(for ($i = 0; $i -lt $t0.Length; $i++) { if ($t0[$i] -eq "`r" -or $t0[$i] -eq "`n") { $i } })
        $at = $pos[$qRng.Next($pos.Count)]
        if ($qRng.Next(2) -eq 0) { $t1 = $t0.Remove($at, 1) }                                                           # one line-ending character deleted
        elseif ($t0[$at] -eq "`n" -and $at -gt 0 -and $t0[$at - 1] -eq "`r") { $t1 = $t0.Remove($at - 1, 1) }          # CRLF -> LF
        elseif ($t0[$at] -eq "`n") { $t1 = $t0.Insert($at, "`r") }                                                      # LF -> CRLF (or a lone CR before it: the oracle decides)
        else { $t1 = $t0.Remove($at, 1) }
        if ((Get-QLineCount $t0) -ne (Get-QLineCount $t1)) { $want = $false; $qDiff++ } elseif ([string]::Equals((Get-QCanon $t0), (Get-QCanon $t1), [StringComparison]::Ordinal)) { $want = $true; $qSame++ } else { continue }
        $qN++
        $node = (ConvertFrom-Json -InputObject (EditsJson 9901 $eC $eEd @(@($eC, $t0), @($eEd, $t1))) -DateKind String).data.node
        $c = $qC.Clone(); $c.body = $t1
        $h = & $qMod { param($cc, $nn) Read-EditVersions $cc $nn } $c $node
        $fo = if ($h.ok) { [bool](& $qMod { param($x, $y) Test-EditFormatOnly $x $y } $h.versions[0].body $h.versions[1].body) } else { $null }
        if ($fo -ne $want) { $qBad = "case=$case want=$want got=$fo err=$($h.err) t0=$(ConvertTo-Json $t0) t1=$(ConvertTo-Json $t1)"; break }
    }
}
CheckE5 "q1 generated (seed 20261204, 1500 version pairs with CRLF / LF / CR / CR CR LF endings): through Read-EditVersions, a change in the number of lines is never formatting-only and CRLF <-> LF always is (r7: CR CR LF collapsed)" ($null -ne $qMod -and $qN -gt 600 -and $qDiff -gt 200 -and $qSame -gt 100 -and -not $qBad) "n=$qN diff=$qDiff same=$qSame $qBad"
# ---- r8b (adversary pass 12ac4bd3 on the r8 head). CheckE6 rows are the r8b rows: run with -ScriptPath <the r8 post-image, f800b4c3> and `E6_ROWS failed` must equal `total`.
$e6Total = 0; $e6Fail = 0
function CheckE6([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e6Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E6] $Name" } else { $script:fail++; $script:e6Fail++; Write-Output "FAIL [E6] $Name :: $Detail" }
}
# What a -MaxEditHistoryCalls value did, from the rows of PR $P (ask 9901 whitespace-only edit after ACK 9902, readable history): off = reads off (UNANSWERED 15:00Z, exit 10),
# on = the history was read (ANSWERED by 9902, exit 0), refused = no row for the PR and an exit outside 0 / 10 / 20 (every reader is blind), else other.
function Get-CapOutcome($R, [int]$P) {
    if (IsOpen $R $P) { return 'off' }
    if (IsAns $R $P) { return 'on' }
    if (-not (Has $R "^(ANSWERED|UNANSWERED|NOASK|UNKNOWN) pr=$P ") -and $R.exit -notin @(0, 10, 20)) { return 'refused' }
    return "other(exit=$($R.exit))"
}
# Exact oracle, independent of the scanner's check: decimal.TryParse with NumberStyles.None accepts integral decimal digits ONLY (no sign, point, exponent, hex or white space).
function Get-CapOracle([string]$S) {
    $n = [decimal]0
    if (-not [decimal]::TryParse($S, [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$n)) { return 'refused' }
    if ($n -eq 0) { return 'off' }
    return 'on'
}
# a1 (A1, introduced, major): an [int] parameter converts before it validates. r8: -0.1 / -0.5 / 0.4 bound as 0 (reads off: UNANSWERED, exit 10); 1.5, 1e0, 0x1, ' 1', '+1' bound as 1 or 2.
$a1Miss = @(foreach ($v in @('-0.1', '-0.5', '0.4', '1.5', '1e0', '0x1', ' 1', '+1')) {
        $r = Run-E "e6a1-cap-$([array]::IndexOf(@('-0.1', '-0.5', '0.4', '1.5', '1e0', '0x1', ' 1', '+1'), $v))" 1641 $eWs $okHist @('-MaxEditHistoryCalls', $v)
        $got = Get-CapOutcome $r 1641; if ($got -cne 'refused') { "[$v] got=$got $($r.text)" } })
CheckE6 'a1 adversary 12ac4bd3 A1: -MaxEditHistoryCalls -0.1, -0.5, 0.4, 1.5, 1e0, 0x1, '' 1'', ''+1'' (pwsh -File strings) are refused before any row, exit outside 0 / 10 / 20 (r8: bound as 0 or 1 or 2)' ($a1Miss.Count -eq 0) ($a1Miss -join ' || ')
# a2 the same through pwsh -Command, where the value arrives TYPED: (-0.1) a double is refused; (5) an int and ([long]3) a long are read (ANSWERED).
$a2Dir = Join-Path $WorkRoot 'e6a1-cap-0'
function Invoke-TypedCapRun([string]$Arg, [string]$Tag) {
    $of = Join-Path $WorkRoot "e6a2-$Tag.out.md"
    $cmd = "& '$($Script -replace "'", "''")' -FixtureDir '$($a2Dir -replace "'", "''")' -OutFile '$($of -replace "'", "''")' -Repo '$repo' -MaxEditHistoryCalls $Arg"
    $lines = & pwsh -NoProfile -NonInteractive -Command $cmd 2>&1
    $code = $LASTEXITCODE
    return @{ exit = $code; lines = @($lines | ForEach-Object { "$_" }); text = (@($lines) -join "`n"); outFile = $of }
}
$a2a = Invoke-TypedCapRun '(-0.1)' 'neg-double'; $a2b = Invoke-TypedCapRun '(5)' 'int'; $a2c = Invoke-TypedCapRun '([long]3)' 'long'
CheckE6 'a2 typed values (pwsh -Command): (-0.1) refused before any row; (5) and ([long]3) read the history: ANSWERED by 9902, exit 0 (r8: (-0.1) bound as 0, UNANSWERED exit 10)' ((Get-CapOutcome $a2a 1641) -ceq 'refused' -and (Get-CapOutcome $a2b 1641) -ceq 'on' -and (Get-CapOutcome $a2c 1641) -ceq 'on') "neg=$(Get-CapOutcome $a2a 1641) $($a2a.text) || int=$(Get-CapOutcome $a2b 1641) || long=$(Get-CapOutcome $a2c 1641) $($a2c.text)"
# q2 differential (FIX-ROUND-CLASS-SWEEP-1 item 4, a number-conversion defect): generated strings (fixed seed) through the real scanner, against the decimal oracle above.
$q2Rng = [Random]::new(20261205); $q2Chars = @('0', '1', '2', '9', '-', '+', '.', 'e', ' ', 'x'); $q2Seen = @{}; $q2Bad = @(); $q2Kinds = @{ off = 0; on = 0; refused = 0 }
$q2Fixed = @('0', '00', '7', '010', '-0', '0.0', '1.0', '2.', '.5', '9e1')
$q2Gen = @(while ($q2Seen.Count -lt 14) { $s = -join (1..$q2Rng.Next(1, 5) | ForEach-Object { $q2Chars[$q2Rng.Next($q2Chars.Count)] }); if ($s.Trim() -and -not $q2Seen.ContainsKey($s) -and $q2Fixed -cnotcontains $s) { $q2Seen[$s] = 1; $s } })
$q2i = 0
foreach ($s in @($q2Fixed + $q2Gen)) {
    $q2i++
    $want = Get-CapOracle $s; $q2Kinds[$want]++
    $r = Run-E "e6q2-$q2i" 1642 $eWs $okHist @('-MaxEditHistoryCalls', $s)
    $got = Get-CapOutcome $r 1642
    if ($got -cne $want) { $q2Bad += "[$s] want=$want got=$got" }
}
CheckE6 "q2 generated (seed 20261205, $($q2Fixed.Count) fixed + $($q2Gen.Count) generated -MaxEditHistoryCalls strings) against decimal.TryParse(NumberStyles.None): digits only = read (0 = off), anything else refused (r8: rounded)" ($q2Bad.Count -eq 0 -and $q2Kinds.off -ge 2 -and $q2Kinds.on -ge 2 -and $q2Kinds.refused -ge 5) ("off=$($q2Kinds.off) on=$($q2Kinds.on) refused=$($q2Kinds.refused) " + ($q2Bad -join ' || '))
# b1 (A2, introduced, minor): a malformed edit-history answer is untrusted and the row is UNKNOWN (the verdict hangs on it), never ANSWERED. r8: a root array was unwrapped, errors:[null] / [false]
# read as "no errors", and a databaseId or a time given as a one-element array was coerced by [string], so the history was trusted (ANSWERED, unknown=0, exit 0).
function Get-BadHist([string]$Kind) {
    $o = EditsObj 9901 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))
    switch ($Kind) {
        'root-array' { return ('[' + (ObjJson $o) + ']') }
        'errors-null' { $o['errors'] = @($null); return (ObjJson $o) }
        'errors-false' { $o['errors'] = @($false); return (ObjJson $o) }
        'data-array' { $o['data'] = @($o['data']); return (ObjJson $o) }
        'id-array' { $o.data.node.databaseId = @(9901); return (ObjJson $o) }
        'created-array' { $o.data.node.createdAt = @($eC); return (ObjJson $o) }
        'edited-array' { $o.data.node.lastEditedAt = @($eEd); return (ObjJson $o) }
        'version-time-array' { $o.data.node.userContentEdits.nodes[0].editedAt = @($eEd); return (ObjJson $o) }
    }
}
$b1Kinds = @('root-array', 'errors-null', 'errors-false', 'data-array', 'id-array', 'created-array', 'edited-array', 'version-time-array')
$b1Miss = @(foreach ($k in $b1Kinds) { $r = Run-E "e6b1-$k" 1651 $eWs (Get-BadHist $k); if (-not (IsUnk $r 1651 '9901')) { "[$k] exit=$($r.exit) $($r.text)" } })
CheckE6 'b1 adversary 12ac4bd3 A2: eight malformed answers (root array, errors [null] / [false], data an array, databaseId / createdAt / lastEditedAt / a version editedAt as a one-element array) are untrusted: UNKNOWN comment=9901, unknown=1, exit 20 (r8: ANSWERED, exit 0)' ($b1Miss.Count -eq 0) ($b1Miss -join ' || ')
$r = Run-E 'e6b2-well-formed' 1652 $eWs $okHist
Check '[E6-guard] b2 the same history well formed is still trusted: ANSWERED by 9902, exit 0' (IsAns $r 1652) "exit=$($r.exit) $($r.text)"
# b3 the live path (fake gh, exit 0) parses the edits answer with the same strict parser: a root-array answer is a failed read (UNKNOWN), never unwrapped.
$fdE6 = New-FakeDir 'e6-live-root-array'; FakeRate $fdE6 4000 4900
FakeStd $fdE6 1141 @((GNI 'IC_e1141' 11041 $lC $eWs $lEd), (GN 21041 $lAck 'ACK: plan'))
PutFx $fdE6 'edits.IC_e1141.first.json' ('[' + (EditsJson 11041 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs))) + ']')
$r = Run-Live 'e6b3-live-root-array' @(1141) $fdE6
CheckE6 'b3 live (fake gh, exit 0): an edits answer that is a root array is a failed read: UNKNOWN pr=1141 comment=11041, exit 20 (r8: unwrapped, ANSWERED)' ((HasUnk $r 1141 '11041') -and $r.exit -eq 20) "$($r.text) || $($r.log -join ' | ')"
$fdE6b = New-FakeDir 'e6-live-ok'; FakeRate $fdE6b 4000 4900
FakeStd $fdE6b 1142 @((GNI 'IC_e1142' 11042 $lC $eWs $lEd), (GN 21042 $lAck 'ACK: plan'))
PutFx $fdE6b 'edits.IC_e1142.first.json' (EditsJson 11042 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
$r = Run-Live 'e6b4-live-ok' @(1142) $fdE6b
Check '[E6-guard] b4 live (fake gh): the same answer well formed is read and trusted: ANSWERED pr=1142 by=21042, exit 0' ((Has $r '^ANSWERED pr=1142 by=21042 ') -and $r.exit -eq 0) "$($r.text) || $($r.log -join ' | ')"
# ---- r8b fix iteration 2 (adversary pass 3c003dc2). CheckE7 rows: run with -ScriptPath <the 3c003dc2 post-image, 1aea5c43> and `E7_ROWS failed` must equal `total`.
$e7Total = 0; $e7Fail = 0
function CheckE7([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e7Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E7] $Name" } else { $script:fail++; $script:e7Fail++; Write-Output "FAIL [E7] $Name :: $Detail" }
}
# c1 (A1, introduced, major): ValidateScript checks each ELEMENT of a collection, so a typed @(0) / @() / @(1,2) bound (3c003dc2: rows written, an edits call made).
$c1 = @(foreach ($v in @('@(0)', '@()', '@(1,2)')) { $rr = Invoke-TypedCapRun $v "arr$([array]::IndexOf(@('@(0)', '@()', '@(1,2)'), $v))"; $g = Get-CapOutcome $rr 1641; if ($g -cne 'refused') { "[$v] got=$g $($rr.text)" } })
CheckE7 'c1 adversary 3c003dc2 A1: -MaxEditHistoryCalls @(0), @() and @(1,2) (pwsh -Command, typed arrays) are refused before any row, exit outside 0 / 10 / 20 (3c003dc2: bound)' ($c1.Count -eq 0) ($c1 -join ' || ')
# c2 (A2, introduced, major): a history whose verdict is already settled is not read, so it cannot spend the cap or trip the breaker for the next PR. Two PRs in one scan: 1661 (history FAIL)
# and 1662 (readable, whitespace-only, ANSWERED only through its history). 1661 has (a) an owner ACK 9973 at 16:00Z, after its 15:00Z edit, or (b) only a lowercase 'ack: plan' at 14:00Z (no answer).
function Run-HAnswer([string]$Name, [string]$Variant, [string[]]$Extra = @()) {
    $hd = Join-Path $WorkRoot $Name; New-Item -ItemType Directory -Path $hd -Force | Out-Null
    foreach ($hp3 in 1661, 1662) {
        [IO.File]::WriteAllText((Join-Path $hd "pr-$hp3.md"), (Feedback $hp3 'not-merge-ready' $eFb $eHdr), $utf8); [IO.File]::WriteAllText((Join-Path $hd "$hp3.state.txt"), 'OPEN', $utf8)
    }
    $first = if ($Variant -eq 'later') { @((CommentU 9971 $eC $eEd $eWs), (Comment 9972 $eAck 'ACK: plan'), (Comment 9973 '2026-10-16T16:00:00Z' 'ACK: again')) } else { @((CommentU 9971 $eC $eEd $eWs), (Comment 9972 $eAck 'ack: plan')) }
    [IO.File]::WriteAllText((Join-Path $hd '1661.comments.json'), (ConvertTo-Json -InputObject @($first) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '1662.comments.json'), (ConvertTo-Json -InputObject @((CommentU 9981 $eC $eEd $eWs), (Comment 9982 $eAck 'ACK: plan')) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9971.edits.json'), 'FAIL', $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9981.edits.json'), (EditsJson 9981 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))), $utf8)
    return Run-Scan -Dir $hd -Name $Name -Extra $Extra
}
$r = Run-HAnswer 'e7c2a-later-ack' 'later'
CheckE7 'c2a adversary A2: PR 1661 answered by an ACK after its last edit is not read: ANSWERED by 9973; PR 1662 still read: ANSWERED by 9982; unknown=0, exit 0 (3c003dc2: 1661 read FAIL, breaker, 1662 UNKNOWN why=breaker)' ((Has $r '^ANSWERED pr=1661 by=9973 ') -and (Has $r '^ANSWERED pr=1662 by=9982 ') -and (Has $r ' unknown=0$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-HAnswer 'e7c2b-later-ack-cap1' 'later' @('-MaxEditHistoryCalls', '1')
CheckE7 'c2b the same with -MaxEditHistoryCalls 1: the one read goes to PR 1662 (ANSWERED by 9982), never to the settled 1661; exit 0 (3c003dc2: 1662 UNKNOWN why=breaker)' ((Has $r '^ANSWERED pr=1661 by=9973 ') -and (Has $r '^ANSWERED pr=1662 by=9982 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-HAnswer 'e7c2c-lowercase-ack' 'lower'
CheckE7 'c2c a lowercase ack: answers nothing and causes no read: PR 1661 UNANSWERED dated by its edit (15:00Z), PR 1662 ANSWERED by 9982, exit 10 (3c003dc2: read FAIL, breaker, 1662 UNKNOWN)' ((Has $r '^UNANSWERED pr=1661 head=01234567 ask_utc=2026-10-16T15:00:00Z ') -and (Has $r '^ANSWERED pr=1662 by=9982 ') -and (Has $r ' unknown=0$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# c3 (A3, introduced, BLOCKER): whitespace inside a code span is content. `^A  B$` -> `^A B$` changes the request, so the edit dates it and the older ACK does not answer it.
$c3Old = "ACK required: match regex ``^A  B$``.`n"; $c3New = "ACK required: match regex ``^A B$``.`n"
$r = Run-E 'e7c3-code-span-space' 1671 $c3New (H2 $c3Old $c3New)
CheckE7 'c3 adversary 3c003dc2 A3: two spaces -> one inside a code span: UNANSWERED ask_utc=15:00:00Z, exit 10 (3c003dc2: ANSWERED by 9902, exit 0)' (IsOpen $r 1671) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e7c3g-prose-space' 1672 "ACK required: match the  regex.`n" (H2 "ACK required: match the regex.`n" "ACK required: match the  regex.`n")
#   was (r8b..r2): Check '[E7-guard] c3g the same space change in prose with no code is still formatting-only: ANSWERED by 9902, exit 0' (IsAns $r 1672)
Check '[E7-guard] c3g r3: the same space change in prose is no longer formatting-only (only CRLF = LF is; card -3): UNANSWERED 15:00Z, exit 10' (IsOpen $r 1672) "exit=$($r.exit) $($r.text)"
# q3 property (FIX-ROUND-CLASS-SWEEP-1 item 4): generated texts (fixed seed) that hold a code span, a backtick or tilde fence, <pre> / <code>, an indented code block or a tab-indented line,
# with a whitespace-run change INSIDE the code: never formatting-only. The same change in the same text with the code markup removed: always formatting-only (the forgiveness is kept).
$q3Bad = ''; $q3N = 0
if ($null -ne $qMod) {
    $q3Rng = [Random]::new(20261206); $q3Words = @('ACK', 'required', 'on', 'G2', 'match', 'x', 'y9')
    $q3Wrap = @(
        { param($c) "``$c``" }, { param($c) "``````n$c`n``````" }, { param($c) "~~~`n$c`n~~~" }, { param($c) "<pre>$c</pre>" }, { param($c) "<code>$c</code>" }, { param($c) "`n    $c" }, { param($c) "`n`t$c" }
    )
    foreach ($case in 1..400) {
        $pre = -join (1..$q3Rng.Next(1, 4) | ForEach-Object { $q3Words[$q3Rng.Next($q3Words.Count)] + ' ' })
        $n1 = $q3Rng.Next(1, 4); $n2 = $q3Rng.Next(1, 4); if ($n2 -eq $n1) { $n2 = $n1 + 1 }
        $c0 = 'A' + (' ' * $n1) + 'B'; $c1x = 'A' + (' ' * $n2) + 'B'
        $wi = $q3Rng.Next($q3Wrap.Count)
        $t0 = $pre + (& $q3Wrap[$wi] $c0) + "`n"; $t1 = $pre + (& $q3Wrap[$wi] $c1x) + "`n"
        $q3N++
        $fo = [bool](& $qMod { param($x, $y) Test-EditFormatOnly $x $y } $t0 $t1)
        if ($fo) { $q3Bad = "case=$case wrap=$wi code edit judged formatting-only t0=$(ConvertTo-Json $t0) t1=$(ConvertTo-Json $t1)"; break }
        $p0 = $pre + $c0 + " tail`n"; $p1 = $pre + $c1x + " tail`n"
        if ($n1 -lt 4 -and $n2 -lt 4) {
            $fp = [bool](& $qMod { param($x, $y) Test-EditFormatOnly $x $y } $p0 $p1)
            #   was (r8b..r2): if (-not $fp) { ... prose edit NOT formatting-only ... }   r3: the prose forgiveness is retired (adversary e4b4624d A2; card -3), so a prose space change dates the ask too
            if ($fp) { $q3Bad = "case=$case prose edit judged formatting-only (r3: only CRLF = LF is) p0=$(ConvertTo-Json $p0) p1=$(ConvertTo-Json $p1)"; break }
        }
    }
}
CheckE7 "q3 generated (seed 20261206, 400 cases, 7 code shapes): a whitespace change inside code is never formatting-only; r3: the same change in plain prose is not either (3c003dc2: code spans folded)" ($null -ne $qMod -and $q3N -eq 400 -and -not $q3Bad) "n=$q3N $q3Bad"
# c4 (A4, introduced, minor): a NOT_FOUND error whose path has a second element ("node", null) is not GitHub's root-node answer: the breaker trips.
$r = Run-HBreaker 'e7c4-path-suffix' '{"data":{"node":null},"errors":[{"type":"NOT_FOUND","path":["node",null]}]}'
CheckE7 'c4 adversary 3c003dc2 A4: NOT_FOUND with path ["node", null] trips the breaker: PR 1622 UNKNOWN why=breaker, exit 20 (3c003dc2: node-not-found, 1622 read)' ((Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and -not (Has $r ' why=node-not-found ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# ---- r9 (adversary pass c69ac6ab on the r8b pkg2 head). CheckE8 rows: run with -ScriptPath <the pkg2 post-image, 6fd0c413> and `E8_ROWS failed` must equal `total`.
$e8Total = 0; $e8Fail = 0
function CheckE8([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e8Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E8] $Name" } else { $script:fail++; $script:e8Fail++; Write-Output "FAIL [E8] $Name :: $Detail" }
}
# d1 (A1, introduced, major): inside an unclosed fence every line to the end of the comment is code, so a blank line at the end is content. pkg2 stripped trailing newlines in the code path too.
$d1Old = "ACK required: run this:`n~~~text`nrun`n`n"; $d1New = "ACK required: run this:`n~~~text`nrun`n"
$r = Run-E 'e8d1-unclosed-fence-eof' 1691 $d1New (H2 $d1Old $d1New)
CheckE8 'd1 adversary c69ac6ab A1: an unclosed ~~~ fence loses its trailing blank line: UNANSWERED ask_utc=15:00:00Z, exit 10 (pkg2: ANSWERED by 9902, exit 0)' (IsOpen $r 1691) "exit=$($r.exit) $($r.text)"
$d1bOld = "ACK required: run this:`n``````text`nrun`n`n`n"; $d1bNew = "ACK required: run this:`n``````text`nrun`n"
$r = Run-E 'e8d1b-unclosed-backtick-fence-eof' 1692 $d1bNew (H2 $d1bOld $d1bNew)
CheckE8 'd1b sibling: the same in an unclosed backtick fence: UNANSWERED ask_utc=15:00:00Z, exit 10 (pkg2: ANSWERED)' (IsOpen $r 1692) "exit=$($r.exit) $($r.text)"
$r = Run-E 'e8d1g-code-crlf' 1693 "ACK required: run ``x``.`r`n" (H2 "ACK required: run ``x``.`n" "ACK required: run ``x``.`r`n")
Check '[E8-guard] d1g a text with code whose only change is LF -> CRLF stays formatting-only: ANSWERED by 9902, exit 0' (IsAns $r 1693) "exit=$($r.exit) $($r.text)"
# d2 (A2, introduced, major): whitespace that is content outside code: a pointy link destination, a link title, a link reference definition, an HTML attribute value.
$d2Pairs = [ordered]@{
    'pointy-dest' = @("ACK required: see [the config](<https://example.com/A  B>).`n", "ACK required: see [the config](<https://example.com/A B>).`n")
    'link-title'  = @("ACK required: see [the config](https://example.com/c `"A  B`").`n", "ACK required: see [the config](https://example.com/c `"A B`").`n")
    'ref-def'     = @("ACK required: see [cfg].`n`n[cfg]: <https://example.com/A  B>`n", "ACK required: see [cfg].`n`n[cfg]: <https://example.com/A B>`n")
    'html-attr'   = @("ACK required: see <a title=`"A  B`">the config</a>.`n", "ACK required: see <a title=`"A B`">the config</a>.`n")
}
$d2i = 0
$d2Miss = @(foreach ($k in $d2Pairs.Keys) { $d2i++; $pp = $d2Pairs[$k]; $r = Run-E "e8d2-$k" (1700 + $d2i) $pp[1] (H2 $pp[0] $pp[1]); if (-not (IsOpen $r (1700 + $d2i))) { "[$k] exit=$($r.exit) $($r.text)" } })
CheckE8 'd2 adversary c69ac6ab A2 and siblings: two spaces -> one in a pointy link destination, a link title, a link reference definition and an HTML attribute value: UNANSWERED ask_utc=15:00:00Z, exit 10 (pkg2: ANSWERED for all four)' ($d2Miss.Count -eq 0) ($d2Miss -join ' || ')
$r = Run-E 'e8d2g-plan-template' 1709 "ACK required:  reply ACK: <plan or ETA>.`n" (H2 "ACK required: reply ACK: <plan or ETA>.`n" "ACK required:  reply ACK: <plan or ETA>.`n")
Check '[E8-guard] d2g r3: a space run in prose that quotes the <plan or ETA> template now dates the ask (card -3): UNANSWERED 15:00Z, exit 10' (IsOpen $r 1709) "exit=$($r.exit) $($r.text)"
# d3 (A3, introduced, major): only strict JSON is read. Duplicate keys (the last wins in ConvertFrom-Json), comments and case-variant names are refused.
$r = Run-HBreaker 'e8d3a-dup-type' '{"data":{"node":null},"errors":[{"type":"RATE_LIMITED","type":"NOT_FOUND","path":["node"]}]}'
$d3a = ((Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and -not (Has $r ' why=node-not-found ') -and $r.exit -eq 20)
$r = Run-HBreaker 'e8d3b-case-type' '{"data":{"node":null},"errors":[{"Type":"NOT_FOUND","path":["node"]}]}'
$d3b = ((Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and -not (Has $r ' why=node-not-found ') -and $r.exit -eq 20)
CheckE8 'd3a adversary c69ac6ab A3: NOT_FOUND with a duplicate type key (RATE_LIMITED then NOT_FOUND) or a case-variant Type key is not comment-local: PR 1622 why=breaker, exit 20 (pkg2: node-not-found, 1622 read)' ($d3a -and $d3b) "dup=$d3a case=$d3b"
$d3Hist = [ordered]@{
    'comment'   = ($okHist.Substring(0, $okHist.Length - 1) + '/*c*/}')
    'dup-body'  = ($okHist.Replace('"body":', '"body":"other text","body":'))
    'case-data' = ('{"Data":' + $okHist.Substring(8))
}
$d3i = 0
$d3Miss = @(foreach ($k in $d3Hist.Keys) { $d3i++; $r = Run-E "e8d3-$k" (1710 + $d3i) $eWs $d3Hist[$k]; if (-not (IsUnk $r (1710 + $d3i) '9901')) { "[$k] exit=$($r.exit) $($r.text)" } })
CheckE8 'd3b histories that are not strict JSON (a /* comment */, a duplicate body key, a case-variant Data key) are untrusted: UNKNOWN comment=9901, exit 20 (pkg2: ANSWERED)' ($d3Miss.Count -eq 0) ($d3Miss -join ' || ')
# d4 (A4, introduced, major): an answer with no errors whose node is null (or whose history connection is null) is a failed read: the breaker trips.
$r = Run-HBreaker 'e8d4-node-null' '{"data":{"node":null}}'
$d4a = ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20)
$d4u = (EditsObj 9920 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))); $d4u.data.node.userContentEdits = $null
$r = Run-HBreaker 'e8d4-history-null' (ObjJson $d4u)
$d4b = ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20)
CheckE8 'd4 adversary c69ac6ab A4: {"data":{"node":null}} and a node whose userContentEdits is null trip the breaker: PR 1621 UNKNOWN, PR 1622 UNKNOWN why=breaker, exit 20 (pkg2: no breaker, 1622 read)' ($d4a -and $d4b) "node-null=$d4a history-null=$d4b $($r.text)"
# d5 (A5, introduced, major): a history read for one snapshot of a comment is checked against EVERY snapshot of that comment, never reused as a proof.
$d5H = EditsJson 9901 $eC $eEd @(@($eC, "ACK required: check A.`n"), @($eEd, "ACK required: check A.`r`n"))   # r3: CRLF only (was a space run)
$r = Run-CaseE 'e8d5-two-snapshots' 1721 (Feedback 1721 'not-merge-ready' $eFb $eHdr) @((CommentU 9901 $eC $eEd "ACK required: check A.`r`n"), (CommentU 9901 $eC '2026-10-16T16:00:00Z' "ACK required: check B.`n"), (Comment 9902 $eAck 'ACK: plan')) @{ '9901.edits.json' = $d5H }
CheckE8 'd5 adversary c69ac6ab A5: two snapshots of comment 9901 (15:00Z check A, 16:00Z check B), history matching the first: the second is not proven, UNKNOWN comment=9901, exit 20 (pkg2: ANSWERED by 9902)' ((HasUnk $r 1721 '9901') -and -not (Has $r '^ANSWERED pr=1721 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# d6 (A6, introduced, major): a history is not read when a later proven ask of the same PR settles the ask time anyway. PR 1731: ask 9991 edited 15:00Z after ACK 9992 (14:00Z), and a new
# ask 9993 created 16:00Z with no answer after it (UNANSWERED at 16:00Z whatever 9991's history says). PR 1732: ask 9995 whitespace-only edit after ACK 9996, ANSWERED only through its history.
function Run-HSettled([string]$Name, [string]$FirstHist, [string[]]$Extra = @(), [switch]$Review) {
    $hd = Join-Path $WorkRoot $Name; New-Item -ItemType Directory -Path $hd -Force | Out-Null
    foreach ($hp4 in 1731, 1732) { [IO.File]::WriteAllText((Join-Path $hd "pr-$hp4.md"), (Feedback $hp4 'not-merge-ready' $eFb $eHdr), $utf8); [IO.File]::WriteAllText((Join-Path $hd "$hp4.state.txt"), 'OPEN', $utf8) }
    $c1731 = @((CommentU 9991 $eC $eEd $eWs), (Comment 9992 $eAck 'ACK: plan'))
    if ($Review) { [IO.File]::WriteAllText((Join-Path $hd '1731.reviews.json'), (ConvertTo-Json -InputObject @([ordered]@{ id = 9994; user = [ordered]@{ login = 'layibabalola' }; state = 'COMMENTED'; body = "ACK required: one more blocker.`n"; submitted_at = '2026-10-16T16:00:00Z' }) -Depth 6), $utf8) }
    else { $c1731 += (Comment 9993 '2026-10-16T16:00:00Z' "ACK required: one more blocker.`n") }
    [IO.File]::WriteAllText((Join-Path $hd '1731.comments.json'), (ConvertTo-Json -InputObject @($c1731) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '1732.comments.json'), (ConvertTo-Json -InputObject @((CommentU 9995 $eC $eEd $eWs), (Comment 9996 $eAck 'ACK: plan')) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9991.edits.json'), $FirstHist, $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9995.edits.json'), (EditsJson 9995 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))), $utf8)
    return Run-Scan -Dir $hd -Name $Name -Extra $Extra
}
$d6Ok = { param($R, $Src) return ((Has $R "^UNANSWERED pr=1731 head=01234567 ask_utc=2026-10-16T16:00:00Z .* ask_src=$Src$") -and (Has $R '^ANSWERED pr=1732 by=9996 ') -and (Has $R ' unknown=0$') -and $R.exit -eq 10) }
$r = Run-HSettled 'e8d6a-settled-cap1' (EditsJson 9991 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))) @('-MaxEditHistoryCalls', '1')
$d6a = (& $d6Ok $r 'comment'); $d6aT = $r.text
$r = Run-HSettled 'e8d6b-settled-fail' 'FAIL'
$d6b = (& $d6Ok $r 'comment'); $d6bT = $r.text
CheckE8 'd6 adversary c69ac6ab A6: PR 1731 settled by a later proven ask (16:00Z) spends no read: with cap 1 PR 1732 is still read (ANSWERED by 9996), and a FAIL history of 1731 does not trip the breaker; 1731 UNANSWERED 16:00Z, exit 10 (pkg2: 1732 UNKNOWN why=cap / breaker)' ($d6a -and $d6b) "cap1=$d6a fail=$d6b || $d6aT || $d6bT"
$r = Run-HSettled 'e8d6c-settled-by-review' 'FAIL' -Review
CheckE8 'd6c sibling: the later proven ask is an owner REVIEW (16:00Z): no read for 9991, PR 1732 ANSWERED by 9996, 1731 UNANSWERED 16:00Z ask_src=review, exit 10 (pkg2: 1732 why=breaker)' (& $d6Ok $r 'review') "exit=$($r.exit) $($r.text)"
# d6t sibling, thread pass: two thread-only PRs. 871: ask 7711 (grok-bot) edited 05:00Z after ACK 7712 (04:00Z), history FAIL, and a new ask 7713 at 06:00Z; 872: ask 7721 whitespace-only, ACK 7722.
$tdir = Join-Path $WorkRoot 'e8d6t-thread-settled'; New-Item -ItemType Directory -Path $tdir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $tdir 'pr-800.md'), $busGreen800, $utf8)
[IO.File]::WriteAllText((Join-Path $tdir '871.comments.json'), (ConvertTo-Json -InputObject @((CommentU 7711 $tC $tEd $tWs 'grok-bot'), (Comment 7712 $tAck "ACK: G9 lands in r6`n"), (Comment 7713 '2026-11-10T06:00:00Z' "## Grok CoS ask`n`nG11: Please ACK or DISTINGUISH it.`n" 'grok-bot')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $tdir '872.comments.json'), (ConvertTo-Json -InputObject @((CommentU 7721 $tC $tEd $tWs 'grok-bot'), (Comment 7722 $tAck "ACK: G9 lands in r6`n")) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $tdir 'open-prs.json'), (ConvertTo-Json -InputObject @(@(800, 871, 872) | ForEach-Object { [ordered]@{ number = $_ } }) -Depth 4), $utf8)
[IO.File]::WriteAllText((Join-Path $tdir '7711.edits.json'), 'FAIL', $utf8)
[IO.File]::WriteAllText((Join-Path $tdir '7721.edits.json'), (EditsJson 7721 $tC $tEd @(@($tC, $tV0), @($tEd, $tWs))), $utf8)
$r = Run-Scan -Dir $tdir -Name 'e8d6t-thread-settled'
CheckE8 'd6t sibling (thread pass): PR 871 settled by a later thread ask 7713 (06:00Z) does not read 7711, so PR 872 is read: UNANSWERED pr=871 ask_comment=7713, ANSWERED pr=872 by=7722, exit 10 (pkg2: 872 UNKNOWN why=breaker)' ((Has $r '^UNANSWERED pr=871 head=unknown ask_utc=2026-11-10T06:00:00Z .* ask_comment=7713 ask_src=thread$') -and (Has $r '^ANSWERED pr=872 by=7722 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-ASK-EDIT-HISTORY-2 r1: q4 property (FIX-ROUND-CLASS-SWEEP-1 item 4) for the parser class of adversary c69ac6ab A3 / A4. Test-StrictGqlJson is loaded ALONE from the
# scan's syntax tree (the function must carry everything it needs) and fed generated edit-history answers (fixed seed 20261207, 700 cases, 8 shapes drawn by the seeded generator, each at least 40 times). The oracle is the generator:
#   strict (true):     the answer as generated; the same with random JSON whitespace (space, tab, CR, LF) between tokens; the same with one unknown extra name (x_...) in a random object;
#   untrusted (false): one name repeated in a random object; a second name equal to one of them ignoring case; one known name renamed to another case (no duplicate in its object);
#                      a /* comment */ after a random '{'; a trailing comma before a random non-empty '}'.
# Objects inside arrays (userContentEdits.nodes[*]) are chosen as targets too, so the walk of the whole tree is exercised. RED: the pkg2 scan has no Test-StrictGqlJson (q4 cannot load);
# the r9 working scan (a369b48f) reads the never-assigned $script:GqlEditNames, so every case-variant rename passes.
function New-Q4Raw([string]$T) { return [pscustomobject]@{ kind = 'raw'; t = $T } }
function New-Q4Obj([object[]]$Pairs) { $l = [Collections.Generic.List[object]]::new(); foreach ($p in $Pairs) { $l.Add(@($p[0], $p[1])) }; return [pscustomobject]@{ kind = 'obj'; pairs = $l; uid = [guid]::NewGuid().ToString('N') } }
function New-Q4Arr([object[]]$Items) { $l = [Collections.Generic.List[object]]::new(); foreach ($i in $Items) { $l.Add($i) }; return [pscustomobject]@{ kind = 'arr'; items = $l } }
function Get-Q4Word([Random]$Rng) { $a = 'abcdefghijklmnopqrstuvwxyz0123456789 '; return -join (1..$Rng.Next(1, 12) | ForEach-Object { $a[$Rng.Next($a.Length)] }) }
function Get-Q4Utc([Random]$Rng) { return ('"2026-10-{0:D2}T{1:D2}:{2:D2}:00Z"' -f $Rng.Next(1, 29), $Rng.Next(0, 24), $Rng.Next(0, 60)) }
function New-Q4Answer([Random]$Rng) {
    $nodes = @(foreach ($k in 1..$Rng.Next(1, 4)) { New-Q4Obj @(@('editedAt', (New-Q4Raw (Get-Q4Utc $Rng))), @('deletedAt', (New-Q4Raw 'null')), @('diff', (New-Q4Raw ('"' + (Get-Q4Word $Rng) + '"')))) })
    $pinfo = New-Q4Obj @(, @('hasNextPage', (New-Q4Raw 'false')))
    $uce = New-Q4Obj @(@('totalCount', (New-Q4Raw ([string]$nodes.Count))), @('pageInfo', $pinfo), @('nodes', (New-Q4Arr $nodes)))
    $node = New-Q4Obj @(@('databaseId', (New-Q4Raw ([string]$Rng.Next(1000, 99999)))), @('createdAt', (New-Q4Raw (Get-Q4Utc $Rng))), @('lastEditedAt', (New-Q4Raw (Get-Q4Utc $Rng))), @('body', (New-Q4Raw ('"' + (Get-Q4Word $Rng) + '"'))), @('userContentEdits', $uce))
    return (New-Q4Obj @(, @('data', (New-Q4Obj @(, @('node', $node))))))
}
function Get-Q4Objects($N) {
    $out = [Collections.Generic.List[object]]::new(); $st = [Collections.Generic.Stack[object]]::new(); $st.Push($N)
    while ($st.Count -gt 0) { $x = $st.Pop(); if ($x.kind -eq 'obj') { $out.Add($x); foreach ($p in $x.pairs) { $st.Push($p[1]) } } elseif ($x.kind -eq 'arr') { foreach ($i in $x.items) { $st.Push($i) } } }
    return $out
}
function Format-Q4Json($N, [Random]$Rng, [bool]$Ws, $CommentAt, $TrailAt) {
    $sp = { if ($Ws) { @('', ' ', "`n", "`t", "`r`n", '  ', "`r")[$Rng.Next(7)] } else { '' } }
    if ($N.kind -eq 'raw') { return $N.t }
    if ($N.kind -eq 'arr') { return '[' + (& $sp) + ((@($N.items | ForEach-Object { (Format-Q4Json $_ $Rng $Ws $CommentAt $TrailAt) + (& $sp) })) -join (',' + (& $sp))) + ']' }
    $s = '{' + $(if ($null -ne $CommentAt -and $N.uid -ceq $CommentAt.uid) { '/*c*/' } else { '' }) + (& $sp)
    $s += (@($N.pairs | ForEach-Object { '"' + $_[0] + '"' + (& $sp) + ':' + (& $sp) + (Format-Q4Json $_[1] $Rng $Ws $CommentAt $TrailAt) + (& $sp) })) -join (',' + (& $sp))
    if ($null -ne $TrailAt -and $N.uid -ceq $TrailAt.uid) { $s += ',' }
    return $s + '}'
}
$q4Fn = @($pAst.FindAll({ param($x) $x -is [Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Test-StrictGqlJson' }, $true))
$q4Mod = if ($q4Fn.Count -eq 1) { New-Module -ScriptBlock ([scriptblock]::Create($q4Fn[0].Extent.Text + "`nExport-ModuleMember -Function *")) } else { $null }
$q4Muts = @('valid', 'ws', 'extra', 'dup', 'dupcase', 'casevar', 'comment', 'trailing')
$q4Rng = [Random]::new(20261207); $q4Bad = ''; $q4N = 0; $q4Hit = @{}
if ($null -ne $q4Mod) {
    foreach ($case in 0..699) {
        # the shape is drawn by the seeded generator (not a fixed rotation), so shape and tree vary together; the row below requires each of the 8 shapes at least 40 times in the 700 draws
        $mut = $q4Muts[$q4Rng.Next($q4Muts.Count)]
        $tree = New-Q4Answer $q4Rng; $objs = Get-Q4Objects $tree; $tgt = $objs[$q4Rng.Next($objs.Count)]
        $ws = $false; $cAt = $null; $tAt = $null; $want = $true
        switch ($mut) {
            'ws' { $ws = $true }
            'extra' { $tgt.pairs.Insert($q4Rng.Next($tgt.pairs.Count + 1), @(('x_' + ((Get-Q4Word $q4Rng) -replace '[^a-z0-9]', 'q')), (New-Q4Raw '1'))) }
            'dup' { $p = $tgt.pairs[$q4Rng.Next($tgt.pairs.Count)]; $tgt.pairs.Insert($q4Rng.Next($tgt.pairs.Count + 1), @($p[0], (New-Q4Raw '2'))); $want = $false }
            'dupcase' { $p = $tgt.pairs[$q4Rng.Next($tgt.pairs.Count)]; $tgt.pairs.Insert($q4Rng.Next($tgt.pairs.Count + 1), @($p[0].ToUpperInvariant(), (New-Q4Raw '2'))); $want = $false }
            'casevar' { $pi = $q4Rng.Next($tgt.pairs.Count); $nm = $tgt.pairs[$pi][0]; $ci = $q4Rng.Next($nm.Length); $nv = $nm.Substring(0, $ci) + $(if ([char]::IsUpper($nm[$ci])) { [char]::ToLowerInvariant($nm[$ci]) } else { [char]::ToUpperInvariant($nm[$ci]) }) + $nm.Substring($ci + 1); $tgt.pairs[$pi] = @($nv, $tgt.pairs[$pi][1]); $want = $false }
            'comment' { $cAt = $tgt; $want = $false }
            'trailing' { $tAt = $tgt; $want = $false }
        }
        $txt = Format-Q4Json $tree $q4Rng $ws $cAt $tAt
        $got = [bool](& $q4Mod { param($t) Test-StrictGqlJson $t } $txt)
        $q4N++; $q4Hit[$mut] = 1 + [int]$q4Hit[$mut]
        if ($got -ne $want) { $q4Bad = "case=$case mut=$mut want=$want got=$got json=$txt"; break }
    }
}
$q4Counts = (@($q4Muts | ForEach-Object { "$_=$([int]$q4Hit[$_])" }) -join ',')
CheckE8 "q4 generated (seed 20261207, 700 answers, 8 shapes): Test-StrictGqlJson loaded alone accepts a valid answer with or without JSON whitespace or an unknown extra name, and refuses a duplicate name, a name repeated in another case, a known name in another case, a /* comment */ and a trailing comma (pkg2: no strict parser; r9 work a369b48f: case-variant names pass)" ($null -ne $q4Mod -and $q4N -eq 700 -and -not $q4Bad -and @($q4Muts | Where-Object { [int]$q4Hit[$_] -lt 40 }).Count -eq 0) "n=$q4N $q4Counts $q4Bad"
# ---- COS-SCAN-ASK-EDIT-HISTORY-2 r1 fix iteration 1 (adversary pass 2f96a486 on the r1 pkg head). CheckE9 rows: run with -ScriptPath <the r1 pkg post-image, 00f4a6e2> and `E9_ROWS failed` must equal `total`.
$e9Total = 0; $e9Fail = 0
function CheckE9([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e9Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E9] $Name" } else { $script:fail++; $script:e9Fail++; Write-Output "FAIL [E9] $Name :: $Detail" }
}
# f1 (A1, introduced blocker): 'C:\' + two spaces + LF shows the backslash; 'C:\' + LF hides it (backslash hard break). Dropping the spaces changes the visible request.
$f1Old = "ACK required: verify path C:\  `nbefore proceeding.`n"; $f1New = "ACK required: verify path C:\`nbefore proceeding.`n"
$r = Run-E 'e9f1-backslash-break' 1801 $f1New (H2 $f1Old $f1New)
CheckE9 'f1 adversary 2f96a486 A1: two spaces after a backslash at a line end removed: UNANSWERED ask_utc=15:00:00Z, exit 10 (r1 pkg: ANSWERED by 9902, exit 0)' (IsOpen $r 1801) "exit=$($r.exit) $($r.text)"
$f1gOld = "ACK required: verify path C:\  x`nbefore proceeding.`n"; $f1gNew = "ACK required: verify path C:\ x`nbefore proceeding.`n"
$r = Run-E 'e9f1g-backslash-mid-line' 1802 $f1gNew (H2 $f1gOld $f1gNew)
Check '[E9-guard] f1g r3: a space run after a backslash in the MIDDLE of a line now dates the ask (card -3): UNANSWERED 15:00Z, exit 10' (IsOpen $r 1802) "exit=$($r.exit) $($r.text)"
# f3 (A3, introduced major): a lone surrogate escape (\uD800, \uDC00) decodes to U+FFFD in ConvertFrom-Json, so it compared equal to a real U+FFFD. Refused: UNKNOWN; and no NOT_FOUND exemption.
$f3Cur = "ACK required: check $([char]0xFFFD)."
$f3Miss = @(foreach ($lone in '\uD800', '\uDC00') {
    $h = (H2 'ACK required: check X.' 'ACK required: check Y.').Replace('check X.', "check $lone.").Replace('check Y.', 'check \uFFFD.')
    $r = Run-E "e9f3-lone-$($lone.Substring(2))" 1803 $f3Cur $h
    if (-not (IsUnk $r 1803 '9901')) { "[$lone] exit=$($r.exit) $($r.text)" }
})
CheckE9 'f3 adversary 2f96a486 A3: the oldest version holds a lone \uD800 or \uDC00 escape, body and newest hold \uFFFD: UNKNOWN comment=9901, exit 20 (r1 pkg: ANSWERED by 9902, exit 0)' ($f3Miss.Count -eq 0) ($f3Miss -join ' || ')
$r = Run-HBreaker 'e9f3b-not-found-lone-surrogate' '{"data":{"node":null},"errors":[{"type":"NOT_FOUND","path":["node"],"message":"\uD800"}]}'
CheckE9 'f3b sibling: NOT_FOUND whose message is a lone \uD800 is not comment-local: PR 1622 why=breaker, exit 20 (r1 pkg: node-not-found, 1622 read)' ((Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and -not (Has $r ' why=node-not-found ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$f3g = (H2 $eV0 $eWs).Replace('new blocker', 'new \uD83D\uDE00 blocker')
$r = Run-E 'e9f3g-valid-pair' 1804 ($eWs.Replace('new blocker', "new $([char]::ConvertFromUtf32(0x1F600)) blocker")) $f3g
Check '[E9-guard] f3g a valid surrogate pair escape (\uD83D\uDE00) is still strict JSON: whitespace-only edit ANSWERED by 9902, exit 0' (IsAns $r 1804) "exit=$($r.exit) $($r.text)"
# f4 (A4, introduced major): a history connection that is not an object (false, 1, '', [] or no key) is a broken answer: the breaker trips, as for an explicit null.
$f4Miss = @(foreach ($shape in 'false', 'one', 'empty-string', 'empty-array', 'omitted') {
    $o = EditsObj 9920 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))
    switch ($shape) { 'false' { $o.data.node.userContentEdits = $false } 'one' { $o.data.node.userContentEdits = 1 } 'empty-string' { $o.data.node.userContentEdits = '' } 'empty-array' { $o.data.node.userContentEdits = @() } 'omitted' { $o.data.node.Remove('userContentEdits') } }
    $r = Run-HBreaker "e9f4-$shape" (ObjJson $o)
    if (-not ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20)) { "[$shape] exit=$($r.exit) $($r.text)" }
})
CheckE9 'f4 adversary 2f96a486 A4: userContentEdits false, 1, empty string, [] or omitted trips the breaker: PR 1621 UNKNOWN, PR 1622 UNKNOWN why=breaker, exit 20 (r1 pkg: no breaker, 1622 read)' ($f4Miss.Count -eq 0) ($f4Miss -join ' || ')
# f5 (A5, introduced major): a time outside GitHub's ISO-8601 UTC form cannot prove the timeline.
$f5h = $okHist.Replace('"2026-10-16T13:00:00Z"', '"10/16/2026 1:00 PM"')
$r = Run-E 'e9f5-human-date' 1805 $eWs $f5h
$f5a = (IsUnk $r 1805 '9901'); $f5aT = "exit=$($r.exit) $($r.text)"
$f5h2 = $okHist.Replace('"lastEditedAt":"2026-10-16T15:00:00Z"', '"lastEditedAt":"2026-10-16 15:00:00Z"')
$r = Run-E 'e9f5b-space-not-T' 1806 $eWs $f5h2
$f5b = (IsUnk $r 1806 '9901'); $f5bT = "exit=$($r.exit) $($r.text)"
CheckE9 'f5 adversary 2f96a486 A5: createdAt / oldest editedAt "10/16/2026 1:00 PM", or lastEditedAt "2026-10-16 15:00:00Z": UNKNOWN comment=9901, exit 20 (r1 pkg: ANSWERED by 9902)' ($f5a -and $f5b) "human=$f5a space=$f5b || $f5aT || $f5bT"
$r = Run-E 'e9f5g-fraction' 1807 $eWs ($okHist.Replace('"2026-10-16T15:00:00Z"', '"2026-10-16T15:00:00.000Z"'))
Check '[E9-guard] f5g a fractional-second ISO time (15:00:00.000Z) is still read: whitespace-only edit ANSWERED by 9902, exit 0' (IsAns $r 1807) "exit=$($r.exit) $($r.text)"
# ---- r1 fix iteration 2 (adversary pass 145dd49e on pkg-2). These CheckE9 rows fail on the pkg-2 scan (091f3a95).
# f7 (A7, introduced major): another owner ask created AT the edit time (15:00Z) settles PR 1731's ask time, so 9991's FAIL history is not read and the breaker stays off for PR 1732.
function Run-HSettledAt([string]$Name, [string]$LaterAt, [string]$FirstHist) {
    $hd = Join-Path $WorkRoot $Name; New-Item -ItemType Directory -Path $hd -Force | Out-Null
    foreach ($hp5 in 1731, 1732) { [IO.File]::WriteAllText((Join-Path $hd "pr-$hp5.md"), (Feedback $hp5 'not-merge-ready' $eFb $eHdr), $utf8); [IO.File]::WriteAllText((Join-Path $hd "$hp5.state.txt"), 'OPEN', $utf8) }
    [IO.File]::WriteAllText((Join-Path $hd '1731.comments.json'), (ConvertTo-Json -InputObject @((CommentU 9991 $eC $eEd $eWs), (Comment 9992 $eAck 'ACK: plan'), (Comment 9993 $LaterAt "ACK required: one more blocker.`n")) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '1732.comments.json'), (ConvertTo-Json -InputObject @((CommentU 9995 $eC $eEd $eWs), (Comment 9996 $eAck 'ACK: plan')) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9991.edits.json'), $FirstHist, $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9995.edits.json'), (EditsJson 9995 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))), $utf8)
    return Run-Scan -Dir $hd -Name $Name
}
$r = Run-HSettledAt 'e9f7-later-at-edit-time' $eEd 'FAIL'
CheckE9 'f7 adversary 145dd49e A7: PR 1731 has another owner ask AT its edit time (15:00Z): no read of 9991 (FAIL), PR 1732 ANSWERED by 9996, 1731 UNANSWERED 15:00Z, unknown=0, exit 10 (pkg-2: 9991 read, breaker, 1732 UNKNOWN, exit 20)' ((Has $r '^UNANSWERED pr=1731 head=01234567 ask_utc=2026-10-16T15:00:00Z .* ask_src=comment$') -and (Has $r '^ANSWERED pr=1732 by=9996 ') -and (Has $r ' unknown=0$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# f8 (A8, introduced major, sibling of A4): a broken pageInfo (empty object, hasNextPage null / "false" / 0) or a version node that is not an object trips the breaker.
$f8Miss = @(foreach ($shape in 'pageinfo-empty', 'hnp-null', 'hnp-string', 'hnp-zero', 'version-null', 'version-scalar') {
    $o = EditsObj 9920 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))
    switch ($shape) {
        'pageinfo-empty' { $o.data.node.userContentEdits.pageInfo = [ordered]@{} }
        'hnp-null' { $o.data.node.userContentEdits.pageInfo.hasNextPage = $null }
        'hnp-string' { $o.data.node.userContentEdits.pageInfo.hasNextPage = 'false' }
        'hnp-zero' { $o.data.node.userContentEdits.pageInfo.hasNextPage = 0 }
        'version-null' { $o.data.node.userContentEdits.nodes = @($null, $o.data.node.userContentEdits.nodes[1]) }
        'version-scalar' { $o.data.node.userContentEdits.nodes = @(1, $o.data.node.userContentEdits.nodes[1]) }
    }
    $r = Run-HBreaker "e9f8-$shape" (ObjJson $o)
    if (-not ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20)) { "[$shape] exit=$($r.exit) $($r.text)" }
})
CheckE9 'f8 adversary 145dd49e A8: pageInfo {}, hasNextPage null / "false" / 0, or a null / scalar version node trips the breaker: PR 1621 UNKNOWN, PR 1622 UNKNOWN why=breaker, exit 20 (pkg-2: no breaker, 1622 read)' ($f8Miss.Count -eq 0) ($f8Miss -join ' || ')
$r = Run-HSettledAt 'e9f7g-later-before-edit' $eMid 'FAIL'
#   was (r1..r2 fix 1): Check '[E9-guard] f7g a later ask BEFORE the edit (14:30Z) does not settle: 9991 is read (FAIL), the breaker trips, PR 1732 UNKNOWN why=breaker, exit 20' ((Has $r '^UNKNOWN pr=1732 .* why=breaker ') -and $r.exit -eq 20)
# r2 fix 2 (adversary 28253086 A1): the ACK 9992 (14:00Z) is not newer than the proven 14:30Z ask, so it answers nothing whichever version of 9991 asked: 9991 is not read, PR 1732 is read and ANSWERED.
#   was (r2 fix 2): ... 1731 UNANSWERED 15:00Z ... (Has $r '^UNANSWERED pr=1731 head=01234567 ask_utc=2026-10-16T15:00:00Z ')   (adversary e4b4624d A1: the scan prints the newest PROVEN ask, 14:30Z, as rule x1 pins)
Check '[E9-guard] f7g a later ask BEFORE the edit (14:30Z) does not settle the time, but the only answer (14:00Z) is older than that proven ask: 9991 is not read, PR 1732 ANSWERED by 9996, 1731 UNANSWERED dated by the newest proven ask 14:30Z, exit 10 (r2 fix 1 and earlier: read, breaker)' ((Has $r '^UNANSWERED pr=1731 head=01234567 ask_utc=2026-10-16T14:30:00Z ') -and (Has $r '^ANSWERED pr=1732 by=9996 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary pass a40ab9b5 on the r1 pkg-3 head). CheckE10 rows: run with -ScriptPath <the pkg-3 post-image, c8145725> and `E10_ROWS failed` must equal `total`.
$e10Total = 0; $e10Fail = 0
function CheckE10([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e10Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E10] $Name" } else { $script:fail++; $script:e10Fail++; Write-Output "FAIL [E10] $Name :: $Detail" }
}
# g1 (A10, introduced blocker): a GitHub task-list marker is '[' + ONE whitespace + ']'. '- [  ] x' is plain text, '- [ ] x' an unchecked task box: folding the run makes the edit look formatting-only.
$g1Miss = @(foreach ($g1 in @(@(1901, '- [  ] ACK required: verify G2.', '- [ ] ACK required: verify G2.'), @(1902, '> 1. [  ] ACK required: verify G2.', '> 1. [ ] ACK required: verify G2.'), @(1903, '- [ ] ACK required: verify G2.', '- [  ] ACK required: verify G2.'), @(1909, "* [`t] ACK required: verify G2.", '* [ ] ACK required: verify G2.'))) {
    $r = Run-E "e10g1-task-marker-$($g1[0])" $g1[0] $g1[2] (H2 $g1[1] $g1[2])
    if (-not (IsOpen $r $g1[0])) { "[$($g1[0])] exit=$($r.exit) $($r.text)" }
})
CheckE10 'g1 adversary a40ab9b5 A10: an edit that makes or unmakes a task box ("- [  ]" <-> "- [ ]", "> 1. [  ]" -> "> 1. [ ]", "* [tab]" -> "* [ ]") is NOT formatting-only: UNANSWERED ask_utc=15:00:00Z, exit 10 (pkg-3: ANSWERED by 9902, exit 0)' ($g1Miss.Count -eq 0) ($g1Miss -join ' || ')
$r = Run-E 'e10g1g-checked-box-ws' 1910 '- [x] ACK required: verify G2.' (H2 '- [x] ACK required:  verify G2.' '- [x] ACK required: verify G2.')
Check '[E10-guard] g1g r3: a space run in the text of a "[x]" task item now dates the ask (card -3): UNANSWERED 15:00Z, exit 10' (IsOpen $r 1910) "exit=$($r.exit) $($r.text)"
# g2 (A11, introduced major): an invalid UTF-8 byte (FF) in the history file must not decode to U+FFFD and then equal a real U+FFFD in the current comment.
function Get-G2Bytes([string]$Json, [string]$Marker) { $parts = $Json -split [regex]::Escape($Marker); if ($parts.Count -ne 2) { throw 'g2 marker' }; return [byte[]]($utf8.GetBytes($parts[0]) + [byte[]](0xFF) + $utf8.GetBytes($parts[1])) }
$g2Cur = "ACK required: check $([char]0xFFFD)."
$g2Dir = Join-Path $WorkRoot 'e10g2-ff-seam'; New-Item -ItemType Directory -Path $g2Dir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $g2Dir 'pr-1904.md'), (Feedback 1904 'not-merge-ready' $eFb $eHdr), $utf8); [IO.File]::WriteAllText((Join-Path $g2Dir '1904.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $g2Dir '1904.comments.json'), (ConvertTo-Json -InputObject @((CommentU 9901 $eC $eEd $g2Cur), (Comment 9902 $eAck 'ACK: plan, the r3 blocker is fixed in r4')) -Depth 6), $utf8)
[IO.File]::WriteAllBytes((Join-Path $g2Dir '9901.edits.json'), (Get-G2Bytes (H2 'ACK required: check QQBADQQ.' $g2Cur) 'QQBADQQ'))
$r = Run-Scan -Dir $g2Dir -Name 'e10g2-ff-seam'
$g2a = (IsUnk $r 1904 '9901'); $g2aT = "exit=$($r.exit) $($r.text)"
$fdG2 = New-FakeDir 'e10-live-ff'; FakeRate $fdG2 4000 4900
FakeStd $fdG2 1941 @((GNI 'IC_e1941' 19941 $lC $g2Cur $lEd), (GN 19942 $lAck 'ACK: plan'))
FakeStd $fdG2 1942 @((GNI 'IC_e1942' 19951 $lC $eWs $lEd), (GN 19952 $lAck 'ACK: plan'))
#   was (r2 pkg-r2): ... (Get-G2Bytes (EditsJson 19941 ...) 'QQBADQQ')   r2 fix 1: the answer carries the node id (A3), so only the FF byte can make it fail
[IO.File]::WriteAllBytes((Join-Path $fdG2 'edits.IC_e1941.first.json.bytes'), (Get-G2Bytes ((EditsJson 19941 $lC $lEd @(@($lC, 'ACK required: check QQBADQQ.'), @($lEd, $g2Cur))).Replace('{"data":{"node":{"databaseId"', '{"data":{"node":{"id":"IC_e1941","databaseId"')) 'QQBADQQ'))
PutFx $fdG2 'edits.IC_e1942.first.json' (EditsJson 19951 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
$r = Run-Live 'e10g2b-live-ff' @(1941, 1942) $fdG2
$g2b = ((HasUnk $r 1941 '19941') -and (Has $r '^UNKNOWN pr=1942 .* why=breaker ') -and $r.exit -eq 20); $g2bT = "exit=$($r.exit) $($r.text) || $($r.log -join ' | ')"
CheckE10 'g2 adversary a40ab9b5 A11: a history whose oldest version holds the invalid UTF-8 byte FF (seam file, and live gh stdout through the fake): UNKNOWN comment=9901 / 19941, and on the live path the breaker trips (PR 1942 why=breaker), exit 20 (pkg-3: ANSWERED, exit 0)' ($g2a -and $g2b) "seam=$g2a live=$g2b || $g2aT || $g2bT"
# g6 (FIX-ROUND-CLASS-SWEEP-1 item 4, the decoder class of A11): ConvertFrom-Utf8Strict loaded ALONE from the scan's syntax tree against a byte-level UTF-8 oracle (Unicode Table 3-7), fixed seed.
function Test-R2Utf8Oracle([byte[]]$B) {
    $i = 0
    while ($i -lt $B.Length) {
        $x = [int]$B[$i]; $lo = 0x80; $hi = 0xBF; $k = 0
        if ($x -le 0x7F) { $i++; continue }
        elseif ($x -ge 0xC2 -and $x -le 0xDF) { $k = 1 }
        elseif ($x -eq 0xE0) { $k = 2; $lo = 0xA0 }
        elseif (($x -ge 0xE1 -and $x -le 0xEC) -or $x -eq 0xEE -or $x -eq 0xEF) { $k = 2 }
        elseif ($x -eq 0xED) { $k = 2; $hi = 0x9F }
        elseif ($x -eq 0xF0) { $k = 3; $lo = 0x90 }
        elseif ($x -ge 0xF1 -and $x -le 0xF3) { $k = 3 }
        elseif ($x -eq 0xF4) { $k = 3; $hi = 0x8F }
        else { return $false }
        for ($j = 1; $j -le $k; $j++) {
            if ($i + $j -ge $B.Length) { return $false }
            $y = [int]$B[$i + $j]; $l2 = if ($j -eq 1) { $lo } else { 0x80 }; $h2 = if ($j -eq 1) { $hi } else { 0xBF }
            if ($y -lt $l2 -or $y -gt $h2) { return $false }
        }
        $i += $k + 1
    }
    return $true
}
$g6Fn = @($pAst.FindAll({ param($x) $x -is [Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'ConvertFrom-Utf8Strict' }, $true))
$g6Mod = if ($g6Fn.Count -eq 1) { New-Module -ScriptBlock ([scriptblock]::Create($g6Fn[0].Extent.Text + "`nExport-ModuleMember -Function *")) } else { $null }
$g6Bad = @(@(0xFF), @(0xFE), @(0xC0, 0x80), @(0xC1, 0xBF), @(0x80), @(0xBF), @(0xE2, 0x82), @(0xED, 0xA0, 0x80), @(0xED, 0xBF, 0xBF), @(0xF4, 0x90, 0x80, 0x80), @(0xF8, 0x88, 0x80, 0x80, 0x80), @(0xE0, 0x80, 0x80), @(0xF0, 0x80, 0x80, 0x80), @(0xF0, 0x9F, 0x98))
$g6Rng = [Random]::new(20261204); $g6N = 0; $g6Fail = ''; $g6Valid = 0; $g6Invalid = 0
if ($null -ne $g6Mod) {
    foreach ($case in 0..599) {
        $l = [Collections.Generic.List[byte]]::new()
        foreach ($k in 1..$g6Rng.Next(0, 12)) {
            $cp = switch ($g6Rng.Next(4)) { 0 { $g6Rng.Next(0x20, 0x7F) } 1 { $g6Rng.Next(0x80, 0x800) } 2 { $v = $g6Rng.Next(0x800, 0x10000); if ($v -ge 0xD800 -and $v -le 0xDFFF) { 0xFFFD } else { $v } } 3 { $g6Rng.Next(0x10000, 0x110000) } }
            $l.AddRange([Text.Encoding]::UTF8.GetBytes([char]::ConvertFromUtf32($cp)))
        }
        if ($g6Rng.Next(2) -eq 1) { $bad = $g6Bad[$g6Rng.Next($g6Bad.Count)]; $l.InsertRange($g6Rng.Next($l.Count + 1), [byte[]]$bad) }
        $bytes = $l.ToArray()
        if ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) { continue }
        $want = Test-R2Utf8Oracle $bytes
        $got = & $g6Mod { param($b) ConvertFrom-Utf8Strict $b } $bytes
        $g6N++; if ($want) { $g6Valid++ } else { $g6Invalid++ }
        $ok = if ($want) { ($null -ne $got) -and [string]::Equals([string]$got, [Text.Encoding]::UTF8.GetString($bytes), [StringComparison]::Ordinal) } else { $null -eq $got }
        if (-not $ok) { $g6Fail = "case=$case want=$want bytes=$(($bytes | ForEach-Object { $_.ToString('X2') }) -join ' ')"; break }
    }
}
CheckE10 "g6 generated (seed 20261204, 600 byte strings, half with one ill-formed sequence: FF, FE, overlong C0 / E0 / F0, lone or truncated continuation, encoded surrogate, above U+10FFFF, 5-byte): ConvertFrom-Utf8Strict loaded alone decodes exactly the well-formed ones (as the lenient decoder does) and refuses every ill-formed one (pkg-3: no strict decoder)" ($null -ne $g6Mod -and $g6N -ge 590 -and -not $g6Fail -and $g6Valid -ge 200 -and $g6Invalid -ge 200) "n=$g6N valid=$g6Valid invalid=$g6Invalid $g6Fail"
# g3 (A9, introduced major, sibling of A4 / A8): a version node or a node field that is missing or of the wrong JSON type, or a totalCount that contradicts hasNextPage, is a BROKEN answer: the breaker trips.
$g3Miss = @(foreach ($shape in 'version-empty', 'no-editedAt', 'no-deletedAt', 'diff-false', 'editedAt-number', 'deletedAt-number', 'no-databaseId', 'databaseId-string', 'createdAt-null', 'no-lastEditedAt', 'body-number', 'total-3', 'total-1-next', 'id-number') {
    $o = EditsObj 9920 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))
    $u = $o.data.node.userContentEdits; $nd = $o.data.node
    switch ($shape) {
        'version-empty' { $u.nodes = @([ordered]@{}, $u.nodes[1]) }
        'no-editedAt' { $u.nodes[0].Remove('editedAt') }
        'no-deletedAt' { $u.nodes[1].Remove('deletedAt') }
        'diff-false' { $u.nodes[1].diff = $false }
        'editedAt-number' { $u.nodes[1].editedAt = 5 }
        'deletedAt-number' { $u.nodes[1].deletedAt = 0 }
        'no-databaseId' { $nd.Remove('databaseId') }
        'databaseId-string' { $nd.databaseId = '9920' }
        'createdAt-null' { $nd.createdAt = $null }
        'no-lastEditedAt' { $nd.Remove('lastEditedAt') }
        'body-number' { $nd.body = 7 }
        'total-3' { $u.totalCount = 3 }
        'total-1-next' { $u.totalCount = 1; $u.pageInfo.hasNextPage = $true }
        'id-number' { $nd.Insert(0, 'id', 12) }
    }
    $r = Run-HBreaker "e10g3-$shape" (ObjJson $o)
    if (-not ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20)) { "[$shape] exit=$($r.exit) $($r.text)" }
})
CheckE10 'g3 adversary a40ab9b5 A9: a version {} / without editedAt / without deletedAt / diff false / editedAt 5 / deletedAt 0, a node without databaseId / with a string databaseId / createdAt null / without lastEditedAt / body 7 / id 12, totalCount 3 of 2 with hasNextPage false or 1 of 2 with hasNextPage true: PR 1621 UNKNOWN, PR 1622 UNKNOWN why=breaker, exit 20 (pkg-3: 1622 read and ANSWERED)' ($g3Miss.Count -eq 0) ($g3Miss -join ' || ')
$g3gMiss = @(foreach ($shape in 'deleted', 'deleted-null-diff', 'truncated') {
    $o = EditsObj 9920 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs))
    $u = $o.data.node.userContentEdits
    switch ($shape) { 'deleted' { $u.nodes[1].deletedAt = $eEd } 'deleted-null-diff' { $u.nodes[1].deletedAt = $eEd; $u.nodes[1].diff = $null } 'truncated' { $u.totalCount = 25; $u.pageInfo.hasNextPage = $true } }
    $want = if ($shape -eq 'truncated') { 'truncated' } else { 'version-missing' }
    $r = Run-HBreaker "e10g3g-$shape" (ObjJson $o)
    if (-not ((Has $r "^UNKNOWN pr=1621 .* why=$want ") -and (Has $r '^ANSWERED pr=1622 by=9931 '))) { "[$shape] exit=$($r.exit) $($r.text)" }
})
Check '[E10-guard] g3g a coherent truncation (totalCount 25, hasNextPage true) or an explicitly deleted version (deletedAt set, diff a string or null) is a proof failure of that comment, not a broken answer: PR 1621 UNKNOWN why=truncated / version-missing, PR 1622 still read and ANSWERED by 9931' ($g3gMiss.Count -eq 0) ($g3gMiss -join ' || ')
# g4 (A6, introduced major): a comment with databaseId null but a GraphQL node id is read by its node id, and its history is bound to that node id (the history's id, databaseId null).
function New-G4Hist([string]$NodeId, [string]$Created, [string]$Edited, [string]$Old, [string]$New) { $o = EditsObj 1 $Created $Edited @(@($Created, $Old), @($Edited, $New)); $o.data.node.databaseId = $null; $o.data.node.Insert(0, 'id', $NodeId); return (ObjJson $o) }
$g4c = [ordered]@{ id = $null; node_id = 'IC_9907'; user = [ordered]@{ login = 'layibabalola' }; created_at = $eC; updated_at = $eEd; body = $eWs }
$r = Run-CaseE 'e10g4-null-dbid' 1906 (Feedback 1906 'not-merge-ready' $eFb $eHdr) @($g4c, (Comment 9902 $eAck 'ACK: plan')) @{ 'IC_9907.edits.json' = (New-G4Hist 'IC_9907' $eC $eEd $eV0 $eWs) }
$g4a = (IsAns $r 1906); $g4aT = "exit=$($r.exit) $($r.text)"
$fdG4 = New-FakeDir 'e10-live-null-dbid'; FakeRate $fdG4 4000 4900
FakeStd $fdG4 1907 @(([ordered]@{ id = 'IC_e1907'; databaseId = $null; author = [ordered]@{ login = 'layibabalola' }; createdAt = $lC; lastEditedAt = $lEd; body = $eWs }), (GN 19972 $lAck 'ACK: plan'))
PutFx $fdG4 'edits.IC_e1907.first.json' (New-G4Hist 'IC_e1907' $lC $lEd $eV0 $eWs)
$r = Run-Live 'e10g4b-live-null-dbid' @(1907) $fdG4
$g4b = ((Has $r '^ANSWERED pr=1907 by=19972 2026-10-15T09:30:00Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0 -and (($r.log | Where-Object { $_ -match '^edits ' }) -join ',') -eq 'edits IC_e1907 first'); $g4bT = "exit=$($r.exit) $($r.text) || $($r.log -join ' | ')"
CheckE10 'g4 adversary a40ab9b5 A6: an owner ask comment with databaseId null and node id IC_9907 (fixture) / IC_e1907 (live, one edits call by node id), whitespace-only edit after the ACK: ANSWERED by the ACK, exit 0 (pkg-3: UNKNOWN why=no-comment-id, exit 20)' ($g4a -and $g4b) "fixture=$g4a live=$g4b || $g4aT || $g4bT"
$g4gc = [ordered]@{ id = $null; node_id = 'IC_9908'; user = [ordered]@{ login = 'layibabalola' }; created_at = $eC; updated_at = $eEd; body = $eWs }
$r = Run-CaseE 'e10g4g-node-id-mismatch' 1908 (Feedback 1908 'not-merge-ready' $eFb $eHdr) @($g4gc, (Comment 9902 $eAck 'ACK: plan')) @{ 'IC_9908.edits.json' = (New-G4Hist 'IC_other' $eC $eEd $eV0 $eWs) }
Check '[E10-guard] g4g a node-id history whose id is another node (IC_other) proves nothing: UNKNOWN comment=IC_9908 why=other-comment, exit 20' ((IsUnk $r 1908 'IC_9908') -and (Has $r ' why=other-comment ')) "exit=$($r.exit) $($r.text)"
# g5 (A2, introduced major): on a bus PR whose bus row already dates an ask at or after a thread ask's last edit, that thread history decides nothing: it is not read (no cap, no breaker).
function Run-G5([string]$Name, [string]$Reviewed) {
    $hd = Join-Path $WorkRoot $Name; New-Item -ItemType Directory -Path $hd -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $hd 'pr-1931.md'), (Feedback 1931 'not-merge-ready' "Status.`n" $Reviewed), $utf8); [IO.File]::WriteAllText((Join-Path $hd '1931.state.txt'), 'OPEN', $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '1931.comments.json'), (ConvertTo-Json -InputObject @((CommentU 9991 $eC $eEd "ACK required: verify G2.`n" 'grok-bot'), (Comment 9992 $eAck 'ACK: plan')) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '1932.comments.json'), (ConvertTo-Json -InputObject @((CommentU 9995 $eC $eEd "ACK required: verify G3.`r`n" 'grok-bot'), (Comment 9996 $eAck 'ACK: plan')) -Depth 6), $utf8)
    [IO.File]::WriteAllText((Join-Path $hd 'open-prs.json'), '[1931,1932]', $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9991.edits.json'), 'FAIL', $utf8)
    [IO.File]::WriteAllText((Join-Path $hd '9995.edits.json'), (EditsJson 9995 $eC $eEd @(@($eC, "ACK required: verify G3.`n"), @($eEd, "ACK required: verify G3.`r`n"))), $utf8)
    return Run-Scan -Dir $hd -Name $Name
}
$g5Miss = @(foreach ($rvAt in '2026-10-16T16:00:00Z', '2026-10-16T15:00:00Z') {
    $r = Run-G5 "e10g5-bus-covers-$($rvAt.Substring(11, 2))" $rvAt
    if (-not ((Has $r "^UNANSWERED pr=1931 .*ask_utc=$rvAt ") -and (Has $r '^ANSWERED pr=1932 by=9996 .* ask_src=thread$') -and (Has $r ' unknown=0$') -and $r.exit -eq 10)) { "[$rvAt] exit=$($r.exit) $($r.text)" }
})
CheckE10 'g5 adversary a40ab9b5 A2: bus PR 1931 (header ask 16:00Z, and the equality case 15:00Z) has a thread ask 9991 edited at 15:00Z after the ACK, history FAIL: 9991 is not read, PR 1932 is read and ANSWERED ask_src=thread, 1931 UNANSWERED, unknown=0, exit 10 (pkg-3: breaker, 1932 UNKNOWN, exit 20)' ($g5Miss.Count -eq 0) ($g5Miss -join ' || ')
$r = Run-G5 'e10g5g-bus-before-edit' '2026-10-16T14:30:00Z'
Check '[E10-guard] g5g a bus ask BEFORE the thread edit (14:30Z) does not cover it: 9991 is read (FAIL), the breaker trips, PR 1932 UNKNOWN why=breaker, exit 20' ((Has $r '^UNKNOWN pr=1932 .* why=breaker ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-ASK-EDIT-HISTORY-2 r2 fix iteration 1 (adversary pass e7c12180 on the pkg-r2 head). CheckE11 rows: run with -ScriptPath <the pkg-r2 post-image, a487d1c7> and `E11_ROWS failed` must equal `total`.
$e11Total = 0; $e11Fail = 0
function CheckE11([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e11Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E11] $Name" } else { $script:fail++; $script:e11Fail++; Write-Output "FAIL [E11] $Name :: $Detail" }
}
function Get-M1Live([string]$Tag, [int]$PA, [int]$PB, [byte[]]$BytesA, [string]$CurA) {
    $fd = New-FakeDir "e11-$Tag"; FakeRate $fd 4000 4900
    FakeStd $fd $PA @((GNI "IC_e$PA" (18000 + $PA) $lC $CurA $lEd), (GN (28000 + $PA) $lAck 'ACK: plan'))
    FakeStd $fd $PB @((GNI "IC_e$PB" (18000 + $PB) $lC $eWs $lEd), (GN (28000 + $PB) $lAck 'ACK: plan'))
    if ($null -ne $BytesA) { [IO.File]::WriteAllBytes((Join-Path $fd "edits.IC_e$PA.first.json.bytes"), $BytesA) }
    PutFx $fd "edits.IC_e$PB.first.json" (EditsJson (18000 + $PB) $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
    return $fd
}
$m1Bom = [byte[]](@(0xEF, 0xBB, 0xBF) + (Get-G2Bytes ((EditsJson 19961 $lC $lEd @(@($lC, 'ACK required: check QQBADQQ.'), @($lEd, $g2Cur))).Replace('{"data":{"node":{"databaseId"', '{"data":{"node":{"id":"IC_e1961","databaseId"')) 'QQBADQQ'))
$fd = Get-M1Live 'm1-bom-ff' 1961 1962 $m1Bom $g2Cur
$r = Run-Live 'e11m1-bom-ff' @(1961, 1962) $fd
$m1a = ((HasUnk $r 1961 '19961') -and (Has $r '^UNKNOWN pr=1962 .* why=breaker ') -and $r.exit -eq 20); $m1aT = "exit=$($r.exit) $($r.text)"
$m1U16 = [byte[]]([Text.Encoding]::Unicode.GetPreamble() + [Text.Encoding]::Unicode.GetBytes(((EditsJson 19963 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs))).Replace('{"data":{"node":{"databaseId"', '{"data":{"node":{"id":"IC_e1963","databaseId"'))))
$fd = Get-M1Live 'm1-utf16' 1963 1964 $m1U16 $eWs
$r = Run-Live 'e11m1-utf16' @(1963, 1964) $fd
$m1b = ((HasUnk $r 1963 '19963') -and (Has $r '^UNKNOWN pr=1964 .* why=breaker ') -and $r.exit -eq 20); $m1bT = "exit=$($r.exit) $($r.text)"
CheckE11 'm1 adversary e7c12180 A1: live gh stdout = UTF-8 BOM + a history with an FF byte, or a UTF-16LE (BOM) history: the first PR UNKNOWN, the second why=breaker, exit 20 (pkg-r2: the BOM switched the decoder, ANSWERED)' ($m1a -and $m1b) "bomff=$m1a utf16=$m1b || $m1aT || $m1bT"
$o = EditsObj 9920 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)); $o.data.node.userContentEdits = @(, $o.data.node.userContentEdits)
$r = Run-HBreaker 'e11m2-connection-in-array' (ObjJson $o)
CheckE11 'm2 adversary e7c12180 A2: userContentEdits = [ {the valid connection} ] is a broken answer: PR 1621 UNKNOWN, PR 1622 UNKNOWN why=breaker, exit 20 (pkg-r2: unwrapped, 1622 read)' ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20 -and (ObjJson $o).Contains('"userContentEdits":[{')) "exit=$($r.exit) $($r.text)"
$fd = Get-M1Live 'm3-no-id' 1965 1966 $null $eWs
PutFx $fd 'edits.IC_e1965.first.json' (' ' + (EditsJson 19965 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs))))
$r = Run-Live 'e11m3-no-id' @(1965, 1966) $fd
CheckE11 'm3 adversary e7c12180 A3: a live history answer without the node id the query selects is broken: PR 1965 UNKNOWN, PR 1966 why=breaker, exit 20 (pkg-r2: ANSWERED by the numeric id alone)' ((HasUnk $r 1965 '19965') -and (Has $r '^UNKNOWN pr=1966 .* why=breaker ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$m4Miss = @(foreach ($shape in 'created-feb30', 'lastedited-feb31', 'editedat-feb30', 'deletedat-month13', 'total-2pow31') {
    $o = EditsObj 9920 $eC $eEd @(@($eC, $eV0), @($eEd, $eWs)); $u = $o.data.node.userContentEdits
    switch ($shape) {
        'created-feb30' { $o.data.node.createdAt = '2026-02-30T13:00:00Z' }
        'lastedited-feb31' { $o.data.node.lastEditedAt = '2026-02-31T15:00:00Z' }
        'editedat-feb30' { $u.nodes[1].editedAt = '2026-02-30T13:00:00Z' }
        'deletedat-month13' { $u.nodes[1].deletedAt = '2026-13-01T00:00:00Z' }
        'total-2pow31' { $u.totalCount = 2147483648; $u.pageInfo.hasNextPage = $true }
    }
    $r = Run-HBreaker "e11m4-$shape" (ObjJson $o)
    if (-not ((HasUnk $r 1621 '9920') -and (Has $r '^UNKNOWN pr=1622 .* why=breaker ') -and $r.exit -eq 20)) { "[$shape] exit=$($r.exit) $($r.text)" }
})
CheckE11 'm4 adversary e7c12180 A4: createdAt 2026-02-30, lastEditedAt 2026-02-31, editedAt 2026-02-30, deletedAt month 13, or totalCount 2147483648 is a broken answer: PR 1622 why=breaker, exit 20 (pkg-r2: comment-local, 1622 read)' ($m4Miss.Count -eq 0) ($m4Miss -join ' || ')
$fd = New-FakeDir 'e11-m5-case'; FakeRate $fd 4000 4900
foreach ($m5 in @(@(1967, 'IC_A', 19972), @(1968, 'IC_a', 19982))) {
    FakeStd $fd $m5[0] @(([ordered]@{ id = $m5[1]; databaseId = $null; author = [ordered]@{ login = 'layibabalola' }; createdAt = $lC; lastEditedAt = $lEd; body = $eWs }), (GN $m5[2] $lAck 'ACK: plan'))
    PutFx $fd "edits.$($m5[1] -creplace '([A-Z])', '^$1').first.json" (New-G4Hist $m5[1] $lC $lEd $eV0 $eWs)
}
$r = Run-Live 'e11m5-case' @(1967, 1968) $fd
CheckE11 'm5 adversary e7c12180 A5: two null-databaseId comments whose node ids differ only in case (IC_A, IC_a) are read separately: two edits calls, both ANSWERED, exit 0 (pkg-r2: one cached read, 1968 UNKNOWN other-comment)' ((Has $r '^ANSWERED pr=1967 by=19972 ') -and (Has $r '^ANSWERED pr=1968 by=19982 ') -and $r.exit -eq 0 -and ((@($r.log | Where-Object { $_ -match '^edits ' }) -join ',') -ceq 'edits IC_A first,edits IC_a first')) "exit=$($r.exit) $($r.text) || $($r.log -join ' | ')"
$m6Old = 'ACK REQUIRED: use $\verb|A  B|$.'; $m6New = 'ACK REQUIRED: use $\verb|A B|$.'
$r = Run-E 'e11m6-math-verb' 1969 $m6New (H2 $m6Old $m6New)
CheckE11 'm6 adversary e7c12180 A6: math with \verb (spaces are content): $\verb|A  B|$ -> $\verb|A B|$ is NOT formatting-only: UNANSWERED ask_utc=15:00:00Z, exit 10 (pkg-r2: ANSWERED by 9902)' (IsOpen $r 1969) "exit=$($r.exit) $($r.text)"
$m7d = Join-Path $WorkRoot 'e11m7-thread-beside-unread'; New-Item -ItemType Directory -Path $m7d -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $m7d 'pr-1970.md'), (Feedback 1970 'not-merge-ready' $eFb $eHdr), $utf8); [IO.File]::WriteAllText((Join-Path $m7d '1970.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $m7d '1970.comments.json'), (ConvertTo-Json -InputObject @((CommentU 9901 $eC '2026-10-16T17:00:00Z' "ACK requested: verify G2.`n"), (Comment 9904 '2026-10-16T15:00:00Z' "ACK REQUIRED: verify G3.`n" 'grok-bot'), (Comment 9902 '2026-10-16T16:00:00Z' 'ACK: plan')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $m7d 'open-prs.json'), '[1970]', $utf8)
[IO.File]::WriteAllText((Join-Path $m7d '9901.edits.json'), 'FAIL', $utf8)
$r = Run-Scan -Dir $m7d -Name 'e11m7-thread-beside-unread'
CheckE11 'm7 adversary e7c12180 A7: bus row UNKNOWN (owner ask 9901 edited 17:00Z, history FAIL) and a thread ask 9904 (15:00Z) proven answered by 9902 (16:00Z): the thread ANSWERED row is printed beside the UNKNOWN row, exit 20 (pkg-r2: dropped)' ((Has $r '^UNKNOWN pr=1970 reason=edit-history-unreadable comment=9901 ') -and (Has $r '^ANSWERED pr=1970 by=9902 2026-10-16T16:00:00Z author=layibabalola kind=ACK ask_src=thread$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-ASK-EDIT-HISTORY-2 r2 fix iteration 2 (adversary pass 28253086 on the pkg-r2-2 head). CheckE12 rows: run with -ScriptPath <the pkg-r2-2 post-image, abb4307c> and `E12_ROWS failed` must equal `total`.
$e12Total = 0; $e12Fail = 0
function CheckE12([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e12Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E12] $Name" } else { $script:fail++; $script:e12Fail++; Write-Output "FAIL [E12] $Name :: $Detail" }
}
# n1 (A1): PR 301's ACK (13:00Z) is older than its proven header ask (14:00Z), so 3001's FAIL history decides nothing and must not trip the breaker for PR 302.
$n1d = Join-Path $WorkRoot 'e12n1-answer-floor'; New-Item -ItemType Directory -Path $n1d -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $n1d 'pr-301.md'), (Feedback 301 'not-merge-ready' $eFb '2026-10-16T14:00:00Z'), $utf8); [IO.File]::WriteAllText((Join-Path $n1d '301.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $n1d 'pr-302.md'), (Feedback 302 'not-merge-ready' $eFb '2026-10-16T11:00:00Z'), $utf8); [IO.File]::WriteAllText((Join-Path $n1d '302.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $n1d '301.comments.json'), (ConvertTo-Json -InputObject @((CommentU 3001 '2026-10-16T12:00:00Z' $eEd "ACK requested: check G1.`n"), (Comment 3002 '2026-10-16T13:00:00Z' 'ACK: plan')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $n1d '302.comments.json'), (ConvertTo-Json -InputObject @((CommentU 3003 '2026-10-16T12:00:00Z' $eEd "ACK requested: check G2.`r`n"), (Comment 3004 '2026-10-16T13:00:00Z' 'ACK: plan')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $n1d '3001.edits.json'), 'FAIL', $utf8)
[IO.File]::WriteAllText((Join-Path $n1d '3003.edits.json'), (EditsJson 3003 '2026-10-16T12:00:00Z' $eEd @(@('2026-10-16T12:00:00Z', "ACK requested: check G2.`n"), @($eEd, "ACK requested: check G2.`r`n"))), $utf8)
$r = Run-Scan -Dir $n1d -Name 'e12n1-answer-floor'
CheckE12 'n1 adversary 28253086 A1: PR 301 ACK 13:00Z is older than its proven 14:00Z header ask: 3001 (FAIL) is not read, PR 302 is read and ANSWERED by 3004, 301 UNANSWERED, unknown=0, exit 10 (pkg-r2-2: breaker, 302 UNKNOWN, exit 20)' ((Has $r '^UNANSWERED pr=301 ') -and (Has $r '^ANSWERED pr=302 by=3004 ') -and (Has $r ' unknown=0$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# n4 (A4): a live comment node whose id is the ARRAY ["IC_e1971"] has no node id (never coerced): the history is not read, UNKNOWN why=no-node-id, exit 20.
$fdN4 = New-FakeDir 'e12-n4-array-id'; FakeRate $fdN4 4000 4900
FakeStd $fdN4 1971 @(([ordered]@{ id = @('IC_e1971'); databaseId = 19971; author = [ordered]@{ login = 'layibabalola' }; createdAt = $lC; lastEditedAt = $lEd; body = $eWs }), (GN 19973 $lAck 'ACK: plan'))
PutFx $fdN4 'edits.IC_e1971.first.json' (EditsJson 19971 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
$r = Run-Live 'e12n4-array-id' @(1971) $fdN4
CheckE12 'n4 adversary 28253086 A4: a live comment id ["IC_e1971"] (an array) is not a node id: no edits call, UNKNOWN pr=1971 why=no-node-id, exit 20 (pkg-r2-2: coerced to IC_e1971, read, ANSWERED)' (((Has $r '^UNKNOWN pr=1971 .* why=no-node-id ') -or (Has $r '^UNKNOWN pr=1971 reason=gh-failed comments node-field-wrong-type id \(graphql-schema ')) -and $r.exit -eq 20 -and -not ($r.log -match '^edits '))   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1: the comments schema now refuses the whole answer (id must be a JSON string) "exit=$($r.exit) $($r.text) || $($r.log -join ' | ')"
# n5 (A5): Exec (loaded alone with ConvertFrom-Utf8Strict) on a child that exits at once but leaves a descendant holding its stdout pipe for ~20 s returns a failure within the timeout.
$n5Fns = @($pAst.FindAll({ param($x) $x -is [Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -in @('Exec', 'ConvertFrom-Utf8Strict') }, $true))
$n5Mod = if ($n5Fns.Count -eq 2) { New-Module -ScriptBlock ([scriptblock]::Create((@($n5Fns | ForEach-Object { $_.Extent.Text }) -join "`n") + "`nExport-ModuleMember -Function *")) } else { $null }
$n5Ok = $false; $n5T = 'no module'
if ($null -ne $n5Mod) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $n5r = & $n5Mod { param($a) Exec 'cmd.exe' $a 2 $null -RawUtf8 } @('/c', 'start /b ping -n 21 127.0.0.1 & echo {}')
    $sw.Stop()
    $n5Ok = ((-not $n5r.ok) -and $sw.Elapsed.TotalSeconds -lt 12); $n5T = "ok=$($n5r.ok) err=$($n5r.err) elapsed=$([int]$sw.Elapsed.TotalSeconds)s"
}
CheckE12 'n5 adversary 28253086 A5: Exec -RawUtf8 with -TimeoutSec 2 on a child that exits but leaves a descendant holding stdout returns a failure in under 12 s (pkg-r2-2: waits for the descendant, ~20 s)' $n5Ok $n5T
# ---- COS-SCAN-ASK-EDIT-HISTORY-2 r3 (ROUND-TAIL; adversary pass e4b4624d on the pkg-r2-3 head, and 28253086 A2). CheckE13 rows: run with -ScriptPath <the pkg-r2-3 post-image, 8caa7671> and `E13_ROWS failed` must equal `total`.
$e13Total = 0; $e13Fail = 0
function CheckE13([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e13Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E13] $Name" } else { $script:fail++; $script:e13Fail++; Write-Output "FAIL [E13] $Name :: $Detail" }
}
# p1 (A2, blocker): deleting a two-space hard break before LF changes the rendering (hard -> soft break): the edit dates the ask.
$p1Old = "ACK required: approve A or B.  `nUse the blue option.`n"; $p1New = "ACK required: approve A or B.`nUse the blue option.`n"
$r = Run-E 'e13p1-hard-break' 2101 $p1New (H2 $p1Old $p1New)
CheckE13 'p1 adversary e4b4624d A2: owner ask edited at 15:00Z to drop a two-space hard break before LF, ACK 14:00Z: UNANSWERED ask_utc=15:00:00Z, exit 10 (pkg-r2-3: formatting-only, ANSWERED, exit 0)' (IsOpen $r 2101) "exit=$($r.exit) $($r.text)"
# p1b (A2 class, a property row against an exact oracle): Test-EditFormatOnly (loaded alone) equals "the two texts are ordinal-equal after ONE left-to-right CRLF -> LF replace" (Get-QCanon).
# Generated pairs (seed 20261207): a random text over 'a', 'B', ' ', tab, CR, LF, '[', ']', '`', '$', '\', and a partner made by one of: CRLF <-> LF swaps only (equal by the oracle), a space-run
# change, a line-end space change, a tab <-> space change, a trailing blank line, or a random character (each judged by the oracle, never by the scan).
$p1bMod = $null
$p1bFn = @($pAst.FindAll({ param($x) $x -is [Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -ceq 'Test-EditFormatOnly' }, $true))
if ($p1bFn.Count -eq 1) { $p1bMod = New-Module -ScriptBlock ([scriptblock]::Create($p1bFn[0].Extent.Text + "`nExport-ModuleMember -Function *")) }
$p1bBad = ''; $p1bSame = 0; $p1bDiff = 0; $p1bN = 0
if ($null -ne $p1bMod) {
    $p1bRng = [Random]::new(20261207); $p1bAl = @('a', 'B', ' ', "`t", "`r", "`n", '[', ']', '`', '$', '\')
    foreach ($case in 1..600) {
        $t0 = -join (1..$p1bRng.Next(1, 30) | ForEach-Object { $p1bAl[$p1bRng.Next($p1bAl.Count)] })
        $kind = $p1bRng.Next(6)
        switch ($kind) {
            0 { $t1 = $t0 -replace "`r`n", "`n"; if ($t1 -ceq $t0) { $t1 = $t0 -replace "(?<!`r)`n", "`r`n" } }   # line endings only
            1 { $t1 = $t0 + ' ' * $p1bRng.Next(1, 3) + 'a'; $t0 = $t0 + ' a' }                                       # a space run
            2 { $t1 = $t0 + "  `n"; $t0 = $t0 + "`n" }                                                               # line-end spaces (a hard break)
            3 { $t1 = $t0 + "a`tb"; $t0 = $t0 + 'a b' }                                                              # tab <-> space
            4 { $t1 = $t0 + "`n`n"; $t0 = $t0 + "`n" }                                                               # a trailing blank line
            default { $t1 = $t0.Insert($p1bRng.Next($t0.Length + 1), $p1bAl[$p1bRng.Next($p1bAl.Count)]) }            # a random insert
        }
        $p1bN++
        $want = [string]::Equals((Get-QCanon $t0), (Get-QCanon $t1), [StringComparison]::Ordinal)
        if ($want) { $p1bSame++ } else { $p1bDiff++ }
        $got = [bool](& $p1bMod { param($x, $y) Test-EditFormatOnly $x $y } $t0 $t1)
        if ($got -ne $want) { $p1bBad = "case=$case kind=$kind want=$want got=$got t0=$(ConvertTo-Json $t0) t1=$(ConvertTo-Json $t1)"; break }
    }
}
CheckE13 "p1b generated (seed 20261207, 600 pairs, 6 edit kinds) against the oracle 'ordinal-equal after one CRLF -> LF replace': Test-EditFormatOnly agrees on every pair (pkg-r2-3: space runs, line-end spaces, tabs, trailing blank lines forgiven)" ($null -ne $p1bMod -and $p1bN -eq 600 -and $p1bSame -gt 50 -and $p1bDiff -gt 300 -and -not $p1bBad) "n=$p1bN same=$p1bSame diff=$p1bDiff $p1bBad"
$r = Run-E 'e13p1c-retired-whitespace' 2102 $eWsOld (H2 $eV0 $eWsOld)
CheckE13 'p1c the r2 whitespace-only edit (space runs, line-end spaces, a tab, trailing blank lines) now dates the ask: UNANSWERED ask_utc=15:00:00Z, exit 10 (pkg-r2-3: ANSWERED)' (IsOpen $r 2102) "exit=$($r.exit) $($r.text)"
# p3 (A3, major): -MaxEditHistoryCalls 0 with a proven header ask (14:00Z) after the ACK (13:00Z): the edited ask is dated by its edit (15:00Z), not by the floor.
$r = Run-CaseE 'e13p3-reads-off-floor' 2103 (Feedback 2103 'not-merge-ready' $eFb '2026-10-16T14:00:00Z') @((CommentU 3001 '2026-10-16T12:00:00Z' $eEd "ACK required: check G1.`n"), (Comment 3002 '2026-10-16T13:00:00Z' 'ACK: plan')) @{} @('-MaxEditHistoryCalls', '0')
CheckE13 'p3 adversary e4b4624d A3: -MaxEditHistoryCalls 0, header 14:00Z, ask 3001 12:00Z edited 15:00Z, ACK 13:00Z: UNANSWERED ask_utc=15:00:00Z (the edit), exit 10 (pkg-r2-3: ask_utc=14:00:00Z, the floor)' ((Has $r '^UNANSWERED pr=2103 head=01234567 ask_utc=2026-10-16T15:00:00Z ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-ThreadE 'e13p3t-reads-off-thread' 2104 @((CommentU 3005 '2026-10-16T12:00:00Z' $eEd "## Grok CoS ask`n`nG1 needs a reply.`n" 'grok-bot'), (Comment 3006 '2026-10-16T14:00:00Z' "## Grok CoS ask`n`nG2 needs a reply.`n" 'grok-bot'), (Comment 3007 '2026-10-16T13:00:00Z' 'ACK: plan')) @{}
$r3t = $r
$r = $null
$p3tDir = Join-Path $WorkRoot 'e13p3t-reads-off-thread'
$r = Run-Scan -Dir $p3tDir -Name 'e13p3t-reads-off-thread-0' -Extra @('-MaxEditHistoryCalls', '0')
CheckE13 'p3t thread sibling: -MaxEditHistoryCalls 0, thread ask 3005 12:00Z edited 15:00Z beside an unedited thread ask 3006 at 14:00Z, ACK 13:00Z: UNANSWERED ask_utc=15:00:00Z ask_comment=3005, exit 10 (pkg-r2-3: 14:00Z)' ((Has $r '^UNANSWERED pr=2104 head=unknown ask_utc=2026-10-16T15:00:00Z deadline=\S+ ask_comment=3005 ask_src=thread$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# p4 (A4, major): ONE deadline for the whole call. A child that exits after ~2 s while a descendant holds stdout / stderr until ~5 s, -TimeoutSec 3: a failure at about 3 s (pkg-r2-3: each
# post-exit wait got a fresh 3 s, so the call returned ok after ~5 s).
$p4Ok = $false; $p4T = 'no module'
if ($null -ne $n5Mod) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p4r = & $n5Mod { param($a) Exec 'cmd.exe' $a 3 $null -RawUtf8 } @('/c', 'start /b ping -n 6 127.0.0.1 & ping -n 3 127.0.0.1 >nul & echo {}')
    $sw.Stop()
    $p4Ok = ((-not $p4r.ok) -and $sw.Elapsed.TotalSeconds -lt 4.4); $p4T = "ok=$($p4r.ok) err=$($p4r.err) elapsed=$([math]::Round($sw.Elapsed.TotalSeconds, 2))s"
}
CheckE13 'p4 adversary e4b4624d A4: Exec -RawUtf8 -TimeoutSec 3, child exits at ~2 s, a descendant holds the pipes to ~5 s: a failure in under 4.4 s (pkg-r2-3: ok after ~5 s)' $p4Ok $p4T
# p5 (A5, major): -MaxEditHistoryCalls 2. PR 2105: header 11:00Z; ask 3011 12:00Z edited 14:00Z (G1 -> G2, a real edit: proves 14:00Z); ask 3012 12:30Z edited 14:30Z (CRLF only); ACK 3013 13:00Z.
# PR 2106: header 11:00Z; ask 3021 12:00Z edited 15:00Z (CRLF only), ACK 3022 13:00Z. The first read proves 2105's ask at 14:00Z, so 3012's history decides nothing and the second read goes to 2106.
$p5d = Join-Path $WorkRoot 'e13p5-running-floor'; New-Item -ItemType Directory -Path $p5d -Force | Out-Null
foreach ($p5n in 2105, 2106) { [IO.File]::WriteAllText((Join-Path $p5d "pr-$p5n.md"), (Feedback $p5n 'not-merge-ready' $eFb '2026-10-16T11:00:00Z'), $utf8); [IO.File]::WriteAllText((Join-Path $p5d "$p5n.state.txt"), 'OPEN', $utf8) }
$p5a = '2026-10-16T12:00:00Z'; $p5b = '2026-10-16T12:30:00Z'; $p5e1 = '2026-10-16T14:00:00Z'; $p5e2 = '2026-10-16T14:30:00Z'
[IO.File]::WriteAllText((Join-Path $p5d '2105.comments.json'), (ConvertTo-Json -InputObject @((CommentU 3011 $p5a $p5e1 "ACK required: check G2.`n"), (CommentU 3012 $p5b $p5e2 "ACK required: check G3.`r`n"), (Comment 3013 '2026-10-16T13:00:00Z' 'ACK: plan')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $p5d '2106.comments.json'), (ConvertTo-Json -InputObject @((CommentU 3021 $p5a $eEd "ACK required: check G4.`r`n"), (Comment 3022 '2026-10-16T13:00:00Z' 'ACK: plan')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $p5d '3011.edits.json'), (EditsJson 3011 $p5a $p5e1 @(@($p5a, "ACK required: check G1.`n"), @($p5e1, "ACK required: check G2.`n"))), $utf8)
[IO.File]::WriteAllText((Join-Path $p5d '3012.edits.json'), (EditsJson 3012 $p5b $p5e2 @(@($p5b, "ACK required: check G3.`n"), @($p5e2, "ACK required: check G3.`r`n"))), $utf8)
[IO.File]::WriteAllText((Join-Path $p5d '3021.edits.json'), (EditsJson 3021 $p5a $eEd @(@($p5a, "ACK required: check G4.`n"), @($eEd, "ACK required: check G4.`r`n"))), $utf8)
$r = Run-Scan -Dir $p5d -Name 'e13p5-running-floor' -Extra @('-MaxEditHistoryCalls', '2')
CheckE13 'p5 adversary e4b4624d A5: the read of 3011 proves 14:00Z, so 3012 is not read and the second read goes to 3021: PR 2105 UNANSWERED 14:00Z, PR 2106 ANSWERED by 3022, unknown=0, exit 10 (pkg-r2-3: 3012 spends the cap, 2106 UNKNOWN why=cap, exit 20)' ((Has $r '^UNANSWERED pr=2105 head=01234567 ask_utc=2026-10-16T14:00:00Z ') -and (Has $r '^ANSWERED pr=2106 by=3022 ') -and (Has $r ' unknown=0$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# p5t (A5, thread sibling): the same shape thread-only (PRs 2107, 2108 listed OPEN, no bus file for them; the green bus file of PR 800 stays).
$p5td = Join-Path $WorkRoot 'e13p5t-running-floor-thread'; New-Item -ItemType Directory -Path $p5td -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $p5td 'pr-800.md'), $busGreen800, $utf8)
[IO.File]::WriteAllText((Join-Path $p5td 'open-prs.json'), (ConvertTo-Json -InputObject @(@(800, 2107, 2108) | ForEach-Object { [ordered]@{ number = $_ } }) -Depth 4), $utf8)
$p5tq = { param($g) "## Grok CoS ask`n`n$g needs a reply.`n" }
[IO.File]::WriteAllText((Join-Path $p5td '2107.comments.json'), (ConvertTo-Json -InputObject @((CommentU 3031 $p5a $p5e1 (& $p5tq 'G2') 'grok-bot'), (CommentU 3032 $p5b $p5e2 ((& $p5tq 'G3') -replace "`n", "`r`n") 'grok-bot'), (Comment 3033 '2026-10-16T13:00:00Z' 'ACK: plan')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $p5td '2108.comments.json'), (ConvertTo-Json -InputObject @((CommentU 3041 $p5a $eEd ((& $p5tq 'G4') -replace "`n", "`r`n") 'grok-bot'), (Comment 3042 '2026-10-16T13:00:00Z' 'ACK: plan')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $p5td '3031.edits.json'), (EditsJson 3031 $p5a $p5e1 @(@($p5a, (& $p5tq 'G1')), @($p5e1, (& $p5tq 'G2')))), $utf8)
[IO.File]::WriteAllText((Join-Path $p5td '3032.edits.json'), (EditsJson 3032 $p5b $p5e2 @(@($p5b, (& $p5tq 'G3')), @($p5e2, ((& $p5tq 'G3') -replace "`n", "`r`n")))), $utf8)
[IO.File]::WriteAllText((Join-Path $p5td '3041.edits.json'), (EditsJson 3041 $p5a $eEd @(@($p5a, (& $p5tq 'G4')), @($eEd, ((& $p5tq 'G4') -replace "`n", "`r`n")))), $utf8)
$r = Run-Scan -Dir $p5td -Name 'e13p5t-running-floor-thread' -Extra @('-MaxEditHistoryCalls', '2')
CheckE13 'p5t thread sibling: 3031 read proves 14:00Z, 3032 not read, 3041 read: PR 2107 UNANSWERED 14:00Z, PR 2108 ANSWERED by 3042, unknown=0, exit 10 (pkg-r2-3: 2108 UNKNOWN why=cap, exit 20)' ((Has $r '^UNANSWERED pr=2107 head=unknown ask_utc=2026-10-16T14:00:00Z ') -and (Has $r '^ANSWERED pr=2108 by=3042 ') -and (Has $r ' unknown=0$') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# p6 (28253086 A2, major): a bus PR whose bus row is UNANSWERED keeps the thread UNKNOWN of a distinct thread ask whose answer hangs on an unread history: exit 20.
$r = Run-CaseE 'e13p6-thread-unknown-beside-open-bus' 2109 (Feedback 2109 'not-merge-ready' $eFb '2026-10-16T14:00:00Z') @((CommentU 3051 '2026-10-16T12:00:00Z' $eEd "ACK REQUIRED: check G3.`n" 'grok-bot'), (Comment 3052 '2026-10-16T13:00:00Z' 'ACK: plan')) @{ 'open-prs.json' = '[2109]'; '3051.edits.json' = 'FAIL' }
CheckE13 'p6 adversary 28253086 A2: bus PR 2109 UNANSWERED (header 14:00Z, ACK 13:00Z) and a grok-bot thread ask 3051 12:00Z edited 15:00Z with an unreadable history: the thread UNKNOWN row is kept, exit 20 (pkg-r2-3: dropped, exit 10)' ((Has $r '^UNANSWERED pr=2109 ') -and (Has $r '^UNKNOWN pr=2109 reason=edit-history-unreadable comment=3051 why=\S+ header_pr=2109$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-ASK-EDIT-HISTORY-2 r4 (keys r3 on manifest 948e6f0a: sol S1 + S2 blockers, opus O1 hardening). CheckE14 rows: run with -ScriptPath <the r3 post-image, b4c05f35> and
# `E14_ROWS failed` must equal `total`. One defect class: a field the GraphQL query selects that is missing or of the wrong JSON type was coerced to a permissive default
# (hasNextPage omitted -> a final page; lastEditedAt omitted -> never edited; body / author omitted -> no ask). Every such answer is now UNKNOWN for that PR, never ANSWERED.
$e14Total = 0; $e14Fail = 0
function CheckE14([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e14Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E14] $Name" } else { $script:fail++; $script:e14Fail++; Write-Output "FAIL [E14] $Name :: $Detail" }
}
function Test-XUnknown($R, [int]$P, [string]$Rx) { return ((Has $R "^UNKNOWN pr=$P reason=$Rx") -and -not (Has $R "^(ANSWERED|UNANSWERED|NOASK) pr=$P ")) }
function Remove-XField($O, [string]$F) { $O.Remove($F); return $O }
function Set-XField($O, [string]$F, $V) { $O[$F] = $V; return $O }
$xAck = '2026-10-15T09:00:00Z'; $xLate = '2026-10-15T09:30:00Z'; $xEd = '2026-10-15T10:00:00Z'; $xEarly = '2026-10-15T08:30:00Z'
# x1 (sol S1, blocker; siblings): a connection page whose pageInfo has no JSON boolean hasNextPage. PR 2201 is the sol input: page 1 = owner ACK 09:00Z with pageInfo {"endCursor":"next"};
# the page `next` holds an owner ask created 09:30Z and edited 10:00Z. 2202 / 2203 / 2204: hasNextPage null / 0 / "false". 2205: the reviews connection, 2206: the reviewThreads connection,
# 2207: one thread's comments (each with the ask on the page the walk would skip). 2208: a healthy control on the same run.
$fdX1 = New-FakeDir 'x1-hasnext'; FakeRate $fdX1 4000 4900
$xNext = GConn 'comments' @((GN 9302 $xLate 'ACK REQUIRED: approve G2.' 'layibabalola' $xEd)) $false $null 'OPEN'
$xShapes = [hashtable]@{ 2201 = ''; 2202 = '"hasNextPage":null,'; 2203 = '"hasNextPage":0,'; 2204 = '"hasNextPage":"false",' }
foreach ($xp in $xShapes.Keys) {
    FakeStd $fdX1 $xp @()
    PutFx $fdX1 "comments.$xp.first.json" ((GConn 'comments' @((GN (9300 + $xp) $xAck 'ACK: plan')) $false 'next' 'OPEN').Replace('"hasNextPage":false,', $xShapes[$xp]))
    PutFx $fdX1 "comments.$xp.next.json" $xNext
}
FakeStd $fdX1 2205 @((GN 9305 $xAck 'ACK: plan'))
PutFx $fdX1 'reviews.2205.first.json' ((GConn 'reviews' @() $false 'rnext').Replace('"hasNextPage":false,', ''))
PutFx $fdX1 'reviews.2205.rnext.json' (GConn 'reviews' @((GRev 93051 $xLate 'ACK required: new blocker in this review')))
FakeStd $fdX1 2206 @((GN 9306 $xAck 'ACK: plan'))
PutFx $fdX1 'threads.2206.first.json' ((GConn 'reviewThreads' @() $false 'tnext').Replace('"hasNextPage":false,', ''))
PutFx $fdX1 'threads.2206.tnext.json' (GConn 'reviewThreads' @((GThread 't2206' @((GN 93061 $xLate 'ACK required: inline ask')))))
FakeStd $fdX1 2207 @((GN 9307 $xAck 'ACK: plan'))
PutFx $fdX1 'threads.2207.first.json' ((GConn 'reviewThreads' @((GThread 't2207' @((GN 93071 $xEarly 'looks fine')) $false 'k1'))).Replace('"hasNextPage":false,"endCursor":"k1"', '"endCursor":"k1"'))
PutFx $fdX1 'page-thread.t2207.k1.json' (GNodePage @((GN 93072 $xLate 'ACK required: new blocker')) $false $null)
FakeStd $fdX1 2208 @((GN 9308 $xAck 'ACK: plan'))
$r = Run-Live 'x1-hasnext' @(2201, 2202, 2203, 2204, 2205, 2206, 2207, 2208) $fdX1
CheckE14 'x1 sol S1: comments page 1 (owner ACK 09:00Z) with pageInfo {"endCursor":"next"} and no hasNextPage, the ask 09:30Z / edited 10:00Z on page next: UNKNOWN pr=2201 reason=gh-truncated comments, exit 20 (r3: ANSWERED, exit 0)' ((Test-XUnknown $r 2201 'gh-truncated comments pageInfo\.hasNextPage ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
CheckE14 'x1b sibling: hasNextPage null / 0 / "false" on the comments connection: UNKNOWN pr=2202 / 2203 / 2204 reason=gh-truncated comments (r3: null and 0 ANSWERED; "false" read on as true)' ((Test-XUnknown $r 2202 'gh-truncated comments pageInfo\.hasNextPage ') -and (Test-XUnknown $r 2203 'gh-truncated comments pageInfo\.hasNextPage ') -and (Test-XUnknown $r 2204 'gh-truncated comments pageInfo\.hasNextPage ')) $r.text
CheckE14 'x1c sibling: the reviews connection without hasNextPage (owner review ask 09:30Z on the next page): UNKNOWN pr=2205 reason=gh-truncated reviews (r3: ANSWERED)' (Test-XUnknown $r 2205 'gh-truncated reviews reviews: pageInfo\.hasNextPage ') $r.text
CheckE14 'x1d sibling: the reviewThreads connection without hasNextPage (a thread ask on the next page): UNKNOWN pr=2206 reason=gh-truncated reviews (r3: ANSWERED)' (Test-XUnknown $r 2206 'gh-truncated reviews reviewThreads: pageInfo\.hasNextPage ') $r.text
CheckE14 'x1e sibling: one thread''s comments without hasNextPage (an owner ask on page k1): UNKNOWN pr=2207 reason=gh-truncated reviews thread comments (r3: ANSWERED)' (Test-XUnknown $r 2207 'gh-truncated reviews (thread comments|reviewThreads): pageInfo\.hasNextPage ')   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1: the schema check of the reviewThreads answer now refuses it first $r.text
Check '[E14-guard] x1f a healthy PR in the same run is still read: ANSWERED pr=2208 by=9308' (Has $r '^ANSWERED pr=2208 by=9308 ') $r.text
# x2 (sol S2, blocker; siblings): a comment node without a field the query selects, or a time field of the wrong JSON type. PR 2211 is the sol input: the owner ask (current body G2,
# created 08:30Z, really edited later) comes back WITHOUT lastEditedAt; owner ACK 09:00Z. 2212 / 2213: lastEditedAt "" / false. 2214: the ask comment without body. 2215: without author.
# 2216: a review node without lastEditedAt. 2217: a review-thread comment without lastEditedAt. 2219: a thread-only PR (thread pass converter) whose grok-bot ask has no lastEditedAt.
# 2220: a thread-only PR whose comments pageInfo has no hasNextPage. 2218: a healthy control.
$fdX2 = New-FakeDir 'x2-fields'; FakeRate $fdX2 4000 4900
$xAsk = 'ACK REQUIRED: approve G2.'
FakeStd $fdX2 2211 @((Remove-XField (GNI 'IC_x2211' 9311 $xEarly $xAsk) 'lastEditedAt'), (GN 93111 $xAck 'ACK: plan'))
FakeStd $fdX2 2212 @((Set-XField (GNI 'IC_x2212' 9312 $xEarly $xAsk) 'lastEditedAt' ''), (GN 93121 $xAck 'ACK: plan'))
FakeStd $fdX2 2213 @((Set-XField (GNI 'IC_x2213' 9313 $xEarly $xAsk) 'lastEditedAt' $false), (GN 93131 $xAck 'ACK: plan'))
FakeStd $fdX2 2214 @((GN 93141 $xAck 'ACK: plan'), (Remove-XField (GNI 'IC_x2214' 9314 $xLate $xAsk) 'body'))
FakeStd $fdX2 2215 @((GN 93151 $xAck 'ACK: plan'), (Remove-XField (GNI 'IC_x2215' 9315 $xLate $xAsk) 'author'))
FakeStd $fdX2 2216 @((GN 93161 $xAck 'ACK: plan')) @((Remove-XField (GRev 9316 $xEarly 'ACK required: edited after the ACK') 'lastEditedAt'))
FakeStd $fdX2 2217 @((GN 93171 $xAck 'ACK: plan')) @() @((GThread 't2217' @((Remove-XField (GN 9317 $xEarly 'ACK required: inline, edited after the ACK') 'lastEditedAt'))))
FakeStd $fdX2 2218 @((GN 9318 $xAck 'ACK: plan'))
FakeStd $fdX2 2219 @((Remove-XField (GNI 'IC_x2219' 9319 $xEarly "## Grok CoS ask`n`nG9 needs a reply.`n") 'lastEditedAt'), (GN 93191 $xAck 'ACK: G9 lands in r6'))
@(Get-ChildItem -LiteralPath $fdX2 -Filter 'comments.2219.first.json') | ForEach-Object { PutFx $fdX2 'comments.2219.first.json' ([IO.File]::ReadAllText($_.FullName).Replace('"login":"layibabalola"},"createdAt":"2026-10-15T08:30:00Z"', '"login":"grok-bot"},"createdAt":"2026-10-15T08:30:00Z"')) }
FakeStd $fdX2 2220 @()
PutFx $fdX2 'comments.2220.first.json' ((GConn 'comments' @((GN 93201 $xAck 'ACK: plan')) $false 'next' 'OPEN').Replace('"hasNextPage":false,', ''))
PutFx $fdX2 'comments.2220.next.json' (GConn 'comments' @((GN 9320 $xLate "## Grok CoS ask`n`nG9 needs a reply.`n" 'grok-bot')) $false $null 'OPEN')
$r = Run-Live 'x2-fields' @(2211, 2212, 2213, 2214, 2215, 2216, 2217, 2218) $fdX2 @() @{} @{} @(2219, 2220)
CheckE14 'x2 sol S2: the owner ask node (created 08:30Z, current body G2) comes back without lastEditedAt, owner ACK 09:00Z: UNKNOWN pr=2211 reason=gh-failed comments node-field-missing lastEditedAt, exit 20 (r3: ANSWERED, exit 0)' ((Test-XUnknown $r 2211 'gh-failed comments node-field-missing lastEditedAt') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
CheckE14 'x2b sibling: lastEditedAt "" / false on the owner ask: UNKNOWN pr=2212 / 2213 reason=gh-failed comments node-field-not-a-time lastEditedAt (r3: both ANSWERED)' ((Test-XUnknown $r 2212 'gh-failed comments node-field-not-a-time lastEditedAt') -and (Test-XUnknown $r 2213 'gh-failed comments node-field-not-a-time lastEditedAt')) $r.text
CheckE14 'x2c sibling: an owner ask node (09:30Z, after the ACK) without body / without author: UNKNOWN pr=2214 / 2215 reason=gh-failed comments node-field-missing (r3: both ANSWERED by the 09:00Z ACK)' ((Test-XUnknown $r 2214 'gh-failed comments node-field-missing body') -and (Test-XUnknown $r 2215 'gh-failed comments node-field-missing author')) $r.text
CheckE14 'x2d sibling: a review node without lastEditedAt: UNKNOWN pr=2216 reason=gh-failed reviews reviews: node-field-missing lastEditedAt (r3: ANSWERED)' (Test-XUnknown $r 2216 'gh-failed reviews reviews: node-field-missing lastEditedAt') $r.text
CheckE14 'x2e sibling: a review-thread comment without lastEditedAt: UNKNOWN pr=2217 reason=gh-failed reviews thread comments: node-field-missing lastEditedAt (r3: ANSWERED)' (Test-XUnknown $r 2217 'gh-failed reviews (thread comments|reviewThreads): node-field-missing lastEditedAt')   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1: the reviewThreads schema check refuses it first $r.text
CheckE14 'x2f sibling (thread pass converter): a thread-only PR whose grok-bot ask has no lastEditedAt: UNKNOWN pr=2219 reason=gh-failed thread-comments node-field-missing lastEditedAt (r3: ANSWERED ask_src=thread)' (Test-XUnknown $r 2219 'gh-failed thread-comments node-field-missing lastEditedAt') $r.text
CheckE14 'x2g sibling (thread pass walk): a thread-only PR whose comments pageInfo has no hasNextPage (the grok ask on page next): UNKNOWN pr=2220 reason=gh-truncated thread-comments (r3: ANSWERED)' (Test-XUnknown $r 2220 'gh-truncated thread-comments pageInfo\.hasNextPage ') $r.text
Check '[E14-guard] x2h a healthy PR in the same run is still read (ANSWERED pr=2218 by=9318) and the run exits 20' ((Has $r '^ANSWERED pr=2218 by=9318 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# x3 (sibling, -FixtureDir / -GhDataDir seam): the GraphQL-shaped <N>.reviews.json with no hasNextPage, or a review node without lastEditedAt: UNKNOWN reason=comments-unparsable.
$r = Run-CaseR 'x3a-seam-reviews-no-hasnext' 2221 (Feedback 2221 'not-merge-ready') $ack0900 '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{},"nodes":[]}}}}}'
CheckE14 'x3a seam sibling: a GraphQL reviews answer whose pageInfo has no hasNextPage: UNKNOWN pr=2221 reason=comments-unparsable (r3: ANSWERED)' ((Has $r '^UNKNOWN pr=2221 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2221 ')) $r.text
$r = Run-CaseR 'x3b-seam-review-no-lastedited' 2222 (Feedback 2222 'not-merge-ready') $ack0900 '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false},"nodes":[{"databaseId":2222,"author":{"login":"layibabalola"},"state":"COMMENTED","submittedAt":"2026-10-15T08:30:00Z","body":"ACK required: edited after the ACK"}]}}}}}'
CheckE14 'x3b seam sibling: a GraphQL review node without lastEditedAt: UNKNOWN pr=2222 reason=comments-unparsable (r3: ANSWERED)' ((Has $r '^UNKNOWN pr=2222 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2222 ')) $r.text
$r = Run-CaseR 'x3c-seam-review-null-lastedited' 2223 (Feedback 2223 'not-merge-ready') $ack0900 '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false},"nodes":[{"databaseId":2223,"author":{"login":"layibabalola"},"state":"COMMENTED","submittedAt":"2026-10-15T08:30:00Z","lastEditedAt":null,"body":"ACK required: never edited"}]}}}}}'
Check '[E14-guard] x3c seam control: lastEditedAt null (never edited) is still answered by the 09:00Z ACK: ANSWERED pr=2223' (Has $r '^ANSWERED pr=2223 by=9801 ') $r.text
# x4 (opus O1, hardening): when the post-exit pipe wait times out, Exec kills the process tree, so the descendant that holds the pipe does not outlive the call.
$x4Ok = $false; $x4T = 'no module'
# r3 (key sol r2 B3 / B4): the x4 judge, liveness probe and reap, shared with the meta rows x4b / x4c below. Identity = a pid AND its start time (UTC ticks), both taken from a record the
# descendant wrote itself; nothing is looked up by name or command line.
#   was (r3 head 5d709d03): one try around Get-Process AND StartTime returned $false (= gone) when StartTime threw (Access is denied): adversary 5d709d03 A5. A process that exists but
#   whose start time cannot be read now counts as ALIVE (not proven gone), so x4 fails instead of passing over a descendant it could not check.
$x4Alive = { param([int]$RecPid, [long]$RecTicks) $g = $null; try { $g = Get-Process -Id $RecPid -ErrorAction Stop } catch { return ([string]$_.FullyQualifiedErrorId -notlike 'NoProcessFoundForGivenId*') };   <# r3 fix 2 (fb5690ce A13): only "no such process" proves it gone #> try { return ($g.StartTime.ToUniversalTime().Ticks -eq $RecTicks) } catch { return $true } }
$x4Judge = { param($Res, [int]$Sec, [bool]$Recorded, [bool]$Gone) return ([bool]((-not $Res.ok) -and ([string]$Res.err -ceq "TIMEOUT ${Sec}s (output pipe still open after exit)") -and $Recorded -and $Gone)) }
$x4Reap = { param([bool]$Recorded, [int]$RecPid, [long]$RecTicks) if (-not $Recorded -or $RecPid -le 0) { return 0 }; try { $g = Get-Process -Id $RecPid -ErrorAction Stop; if ($g.StartTime.ToUniversalTime().Ticks -eq $RecTicks) { Stop-Process -InputObject $g -Force -ErrorAction Stop; return 1 } } catch {}; return 0 }
if ($null -ne $n5Mod) {
    # r4 fix 1 (adversary e90e2e80 A6, minor): a loopback address unique to this run, so a parallel suite's descendant is never counted or stopped as ours
    $x4Ip = "127.$(Get-Random -Minimum 1 -Maximum 255).$(Get-Random -Minimum 1 -Maximum 255).$(Get-Random -Minimum 2 -Maximum 255)"
    #   was (r4 fix 1 .. r2 fix 1): ping -n 40 <ip>, matched by the IP suffix alone, any PING.EXE stopped by pid, and ok when the call merely failed (adversary pass 2a6f3782 A4, test hygiene:
    # two parallel suites drawing the same IP stopped each other's ping; a pid reused between census and kill was stopped; an EXEC_ERROR with an empty census passed).
    # r2 fix 2: the ping also carries a random -l size (IP x size, ~1e12 draws), the census keeps only pings created after this row started, each is re-checked by pid AND start time just
    # before it is stopped, and the row needs a TIMEOUT error (not any failure).
    #   was (r2 fix 2): $x4Len = <random -l size>; $x4Since = <now - 1 s>; Exec 'cmd.exe' /c "start /b ping -n 40 -l <size> <ip> & ping -n 3 127.0.0.1 >nul & echo {}" with -TimeoutSec 3; a
    #   Get-CimInstance census of PING.EXE whose command line ended with " -l <size> <ip>", created after $x4Since; ok = any TIMEOUT error and an empty census; every census hit re-checked by pid
    #   and start time, then stopped.
    # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r3 (key sol r2 B3 and B4, blockers):
    #   B3: ownership was inferred from the command line and the creation window. A second suite that drew the same IP and size and started its ping after this row's $x4Since was "ours", and
    #       the pid + start-time check only proved that pid was still the process the census saw, so this row stopped the other suite's ping. Now NOTHING is found by a census: the descendant is
    #       a pwsh this row writes (desc.ps1, in a fresh GUID folder under this suite's own -WorkRoot) and it RECORDS its own pid and start time (UTC ticks) into desc.rec there. The cleanup
    #       ($x4Reap) stops only the pid named in that record, and only while that pid still has the recorded start time; no other process is ever looked up or stopped.
    #   B4: ok was any TIMEOUT. A child stalled before it started the descendant (suspended in the exit wait) failed with "TIMEOUT 3s" from the EXIT wait, the census was empty and the row
    #       passed without reaching the post-exit pipe wait it exists to test. Now ($x4Judge) the error must be exactly the post-exit pipe-wait branch ("TIMEOUT <n>s (output pipe still open
    #       after exit)"), the descendant must have recorded itself (proof it existed and held the pipes), and that recorded process must be gone within 6 s.
    #   The child exits at ~4 s (ping -n 5) and the timeout is 8 s, so a pwsh start of up to ~4 s still leaves the exit wait clear. Meta rows x4b / x4c (E17) check the judge and the reap.
    $x4Dir = Join-Path $WorkRoot ('x4-' + [guid]::NewGuid().ToString('N')); New-Item -ItemType Directory -Path $x4Dir -Force | Out-Null
    $x4Rec = Join-Path $x4Dir 'desc.rec'; $x4Ps1 = Join-Path $x4Dir 'desc.ps1'; $x4Cmd = Join-Path $x4Dir 'child.cmd'
    $x4DescSrc = @'
param([string]$Rec)
$me = [Diagnostics.Process]::GetCurrentProcess()
[IO.File]::WriteAllText($Rec + '.tmp', ('' + $me.Id + ' ' + $me.StartTime.ToUniversalTime().Ticks), [Text.Encoding]::ASCII)
[IO.File]::Move($Rec + '.tmp', $Rec)
[Threading.Thread]::Sleep(40000)
'@
    [IO.File]::WriteAllText($x4Ps1, $x4DescSrc, [Text.Encoding]::ASCII)
    [IO.File]::WriteAllText($x4Cmd, "@echo off`r`nstart `"`" /b pwsh -NoProfile -NonInteractive -File `"$x4Ps1`" `"$x4Rec`"`r`nping -n 5 127.0.0.1 >nul`r`necho {}`r`n", [Text.Encoding]::ASCII)
    $x4r = & $n5Mod { param($a) Exec 'cmd.exe' $a 8 $null -RawUtf8 } @('/c', $x4Cmd)
    $x4St = @{ ok = $false; pid = 0; ticks = 0L }
    $x4ReadRec = { if (-not $x4St.ok -and (Test-Path -LiteralPath $x4Rec)) { $pp = ([IO.File]::ReadAllText($x4Rec)).Split(' '); [int]$i1 = 0; [long]$t1 = 0; if ($pp.Count -eq 2 -and [int]::TryParse($pp[0], [ref]$i1) -and [long]::TryParse($pp[1], [ref]$t1) -and $i1 -gt 0) { $x4St.ok = $true; $x4St.pid = $i1; $x4St.ticks = $t1 } } }
    $x4Sw = [Diagnostics.Stopwatch]::StartNew(); $x4Gone = $false
    do {
        & $x4ReadRec
        if ($x4St.ok -and -not (& $x4Alive $x4St.pid $x4St.ticks)) { $x4Gone = $true; break }
        [Threading.Thread]::Sleep(250)
    } while ($x4Sw.Elapsed.TotalSeconds -lt 6)
    $x4Ok = & $x4Judge $x4r 8 $x4St.ok $x4Gone
    $x4T = "ok=$($x4r.ok) err=$($x4r.err) recorded=$($x4St.ok) pid=$($x4St.pid) gone=$x4Gone"
    [void](& $x4Reap $x4St.ok $x4St.pid $x4St.ticks)   # cleanup: only the process this row recorded, only while it keeps the recorded start time
}
CheckE14 'x4 opus O1: Exec -TimeoutSec 8, the child exits at ~4 s and a descendant (a pwsh this row writes, ~40 s) holds the pipes: TIMEOUT from the post-exit pipe wait, the descendant recorded itself, and the recorded process is gone within 6 s (r3: the descendant outlives the call)' $x4Ok $x4T
# ---- COS-SCAN-ASK-EDIT-HISTORY-2 r4 fix 1 (adversary pass e90e2e80 on the r4 head: A1-A3 blockers, A5 major). CheckE15 rows: run with -ScriptPath <the r4 e2278511 post-image, 7e6a6706>
# and `E15_ROWS failed` must equal `total`. Each is a connection answer GitHub never sends but a broken or hostile answer can: it must be UNKNOWN for that PR, never ANSWERED.
$e15Total = 0; $e15Fail = 0
function CheckE15([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e15Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E15] $Name" } else { $script:fail++; $script:e15Fail++; Write-Output "FAIL [E15] $Name :: $Detail" }
}
$fdY = New-FakeDir 'y1-strict'; FakeRate $fdY 4000 4900
$yEdQ = '"lastEditedAt":"2026-10-15T10:00:00Z"'
FakeStd $fdY 2301 @()
PutFx $fdY 'comments.2301.first.json' ((GConn 'comments' @((GN 9401 $xEarly $xAsk 'layibabalola' $xEd), (GN 94011 $xAck 'ACK: plan')) $false $null 'OPEN').Replace($yEdQ, $yEdQ + ',"lastEditedAt":null'))
FakeStd $fdY 2302 @()
PutFx $fdY 'comments.2302.first.json' ((GConn 'comments' @((GN 9402 $xEarly $xAsk 'layibabalola' $xEd), (GN 94021 $xAck 'ACK: plan')) $false $null 'OPEN').Replace($yEdQ, '"LastEditedAt":null'))
FakeStd $fdY 2303 @()
PutFx $fdY 'comments.2303.first.json' ((GConn 'comments' @((GN 94031 $xAck 'ACK: plan')) $false 'next' 'OPEN').Replace('"hasNextPage":false,"endCursor":"next"', '"hasNextPage":true,"endCursor":"next","hasNextPage":false'))
PutFx $fdY 'comments.2303.next.json' (GConn 'comments' @((GN 9403 $xLate $xAsk)) $false $null 'OPEN')
FakeStd $fdY 2304 @()
PutFx $fdY 'comments.2304.first.json' ((GConn 'comments' @((GN 94041 $xAck 'ACK: plan')) $false 'next' 'OPEN').Replace('"hasNextPage":false,"endCursor":"next"', '"HasNextPage":false,"endCursor":"next"'))
PutFx $fdY 'comments.2304.next.json' (GConn 'comments' @((GN 9404 $xLate $xAsk)) $false $null 'OPEN')
FakeStd $fdY 2305 @((GN 94051 $xAck 'ACK: plan'), (Set-XField (GN 9405 $xLate 'Please reply ACK: <plan or ETA> on G2.') 'author' ([ordered]@{})))
FakeStd $fdY 2306 @((GN 94061 $xAck 'ACK: plan'), (Set-XField (GN 9406 $xLate $xAsk) 'body' $null))
FakeStd $fdY 2307 @((GN 94071 $xAck 'ACK: plan'))
PutFx $fdY 'reviews.2307.first.json' '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false,"endCursor":null},"nodes":{"databaseId":9407,"author":{"login":"layibabalola"},"state":"PENDING","submittedAt":null,"lastEditedAt":null,"body":""}}}}}}'
FakeStd $fdY 2308 @((Set-XField (GN 9408 $xAck 'ACK: plan') 'author' @([ordered]@{ login = 'layibabalola' })))
FakeStd $fdY 2309 @((GN 9409 $xEarly $xAsk 'layibabalola' '2026-10-15T08:29:59Z'), (GN 94091 $xAck 'ACK: plan'))
FakeStd $fdY 2310 @((GN 9410 $xEarly $xAsk 'layibabalola' '2026-10-15'), (GN 94101 $xAck 'ACK: plan'))
FakeStd $fdY 2311 @((GN 9411 $xAck 'ACK: plan'))
$r = Run-Live 'y1-strict' @(2301, 2302, 2303, 2304, 2305, 2306, 2307, 2308, 2309, 2310, 2311) $fdY
CheckE15 'y1 A1: the owner ask node carries "lastEditedAt":"10:00Z","lastEditedAt":null (a duplicate name; ConvertFrom-Json keeps the last): UNKNOWN pr=2301 reason=gh-failed comments graphql-json-not-strict (e2278511: ANSWERED, exit 0)' (Test-XUnknown $r 2301 'gh-failed comments graphql-json-not-strict') $r.text
CheckE15 'y1b A1: "LastEditedAt":null in place of lastEditedAt (case variant): UNKNOWN pr=2302 (e2278511: read as unedited, ANSWERED)' (Test-XUnknown $r 2302 'gh-failed comments (graphql-json-not-strict|node-field-missing lastEditedAt)') $r.text
CheckE15 'y1c A1: pageInfo {"hasNextPage":true,"endCursor":"next","hasNextPage":false} with a newer ask on page next: UNKNOWN pr=2303 (e2278511: the last value false ended the walk, ANSWERED)' (Test-XUnknown $r 2303 'gh-\S+ comments (graphql-json-not-strict|pageInfo\.hasNextPage)') $r.text
CheckE15 'y1d A1: pageInfo {"HasNextPage":false,...} with a newer ask on page next: UNKNOWN pr=2304 (e2278511: read as hasNextPage false, ANSWERED)' (Test-XUnknown $r 2304 'gh-\S+ comments (graphql-json-not-strict|pageInfo\.hasNextPage)') $r.text
CheckE15 'y2 A2: a later owner ask node with author {} (no login): UNKNOWN pr=2305 reason=gh-failed comments node-field-wrong-type author (e2278511: empty login, ask dropped, ANSWERED)' (Test-XUnknown $r 2305 'gh-failed comments node-field-wrong-type author') $r.text
CheckE15 'y2b A2: a later owner ask node with body null: UNKNOWN pr=2306 reason=gh-failed comments node-field-wrong-type body (e2278511: empty body, ANSWERED)' (Test-XUnknown $r 2306 'gh-failed comments node-field-wrong-type body') $r.text
CheckE15 'y2c A2: a reviews page whose nodes is ONE object, not an array: UNKNOWN pr=2307 reason=gh-failed reviews reviews: connection-shape (e2278511: read as a one-node page, ANSWERED)' (Test-XUnknown $r 2307 'gh-failed reviews reviews: connection-shape') $r.text
CheckE15 'y2d A2: the only ACK has author [{"login":"layibabalola"}] (an array): UNKNOWN pr=2308 reason=gh-failed comments node-field-wrong-type author (e2278511: member enumeration made it the owner, ANSWERED)' (Test-XUnknown $r 2308 'gh-failed comments node-field-wrong-type author') $r.text
CheckE15 'y3 A3: the owner ask (created 08:30:00Z) says lastEditedAt 08:29:59Z: UNKNOWN pr=2309 reason=gh-failed comments node-edit-before-create (e2278511: the create time kept, ANSWERED)' (Test-XUnknown $r 2309 'gh-failed comments node-edit-before-create') $r.text
CheckE15 'y3b A3: lastEditedAt "2026-10-15" (date only): UNKNOWN pr=2310 reason=gh-failed comments node-field-not-a-time lastEditedAt (e2278511: midnight, ANSWERED)' (Test-XUnknown $r 2310 'gh-failed comments node-field-not-a-time lastEditedAt') $r.text
Check '[E15-guard] y4 a healthy PR in the same run is still read (ANSWERED pr=2311 by=9411) and the run exits 20' ((Has $r '^ANSWERED pr=2311 by=9411 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# y5 (A5, major): not executable here (it needs the scan thread descheduled between a pipe task's completion and its Wait); the fix (exit wait on the one deadline, and no answer used once the
# deadline has passed) is checked by reading the Exec source: both strings must be present in the scan.
$y5Src = [IO.File]::ReadAllText($Script)
Check '[E15-guard] y5 A5 by source: Exec waits for exit on the one deadline and refuses an answer that completed after it' (($y5Src.Contains('if (-not $p.WaitForExit((& $msLeft))) {') -or $y5Src.Contains('if (-not (& $waitOn $p.WaitForExitAsync($cts.Token))) {')) -and $y5Src.Contains('(the answer completed after the deadline)'))   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 fix 1 (A7): or the absolute-deadline wait 'source strings missing'
# ---- COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (successor of COS-SCAN-ASK-EDIT-HISTORY-2 r4; adversary pass 2c363d1d: A1 A2 A3 blockers, A4 A10 majors). CheckE16 rows: run with -ScriptPath <the
# pkg-r4-2 post-image, bfa6836d> for RED. Every GraphQL answer must pass ONE strict schema check (Test-StrictGqlJson -Schema): exact-case names, no duplicate or case-variant name, an object
# root, errors absent or a non-empty array of objects, every selected field present with its JSON type, hasNextPage a JSON boolean, review state from the enum. A malformed answer is UNKNOWN
# for that PR, never ANSWERED. Rows that an earlier round already closed (hasNextPage "false" / 0 / null) are kept here as regression rows of the same class.
$e16Total = 0; $e16Fail = 0
function CheckE16([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e16Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E16] $Name" } else { $script:fail++; $script:e16Fail++; Write-Output "FAIL [E16] $Name :: $Detail" }
}
$zAck = '2026-10-15T09:00:00Z'; $zLate = '2026-10-15T09:30:00Z'; $zAsk = 'ACK REQUIRED: G2'
$fdZ = New-FakeDir 'z1-schema'; FakeRate $fdZ 4000 4900
# z1 (A1 input): the comments answer wrapped in a root array [ {...} ]
FakeStd $fdZ 2401 @(); PutFx $fdZ 'comments.2401.first.json' ('[' + (GConn 'comments' @((GNI 'IC_z2401' 1 $zAck 'ACK: plan')) $false $null 'OPEN') + ']')
# z1b / z1c (A1 variant): errors [null] / errors [] beside a healthy data object
FakeStd $fdZ 2402 @(); PutFx $fdZ 'comments.2402.first.json' ('{"errors":[null],' + (GConn 'comments' @((GN 2402001 $zAck 'ACK: plan')) $false $null 'OPEN').Substring(1))
FakeStd $fdZ 2403 @(); PutFx $fdZ 'comments.2403.first.json' ('{"errors":[],' + (GConn 'comments' @((GN 2403001 $zAck 'ACK: plan')) $false $null 'OPEN').Substring(1))
# z1d (A1 variant): "Comments" in place of comments
FakeStd $fdZ 2404 @(); PutFx $fdZ 'comments.2404.first.json' ((GConn 'comments' @((GN 2404001 $zAck 'ACK: plan')) $false $null 'OPEN').Replace('"comments":', '"Comments":'))
# z2 (A3 input): the only review node says state "PEN<backslash-u00ad>DING" (a soft hyphen escape) submitted 09:30Z, after the owner ACK; z2b: PENDING with a submittedAt; z2c: a state outside the enum
FakeStd $fdZ 2405 @((GN 2405001 $zAck 'ACK: plan')); PutFx $fdZ 'reviews.2405.first.json' ((GConn 'reviews' @((GRev 2405002 $zLate $zAsk))).Replace('"state":"COMMENTED"', ('"state":"PEN' + [char]92 + 'u00adDING"')))
FakeStd $fdZ 2406 @((GN 2406001 $zAck 'ACK: plan')); PutFx $fdZ 'reviews.2406.first.json' ((GConn 'reviews' @((GRev 2406002 $zLate $zAsk))).Replace('"state":"COMMENTED"', '"state":"PENDING"'))
FakeStd $fdZ 2407 @((GN 2407001 $zAck 'ACK: plan')); PutFx $fdZ 'reviews.2407.first.json' ((GConn 'reviews' @((GRev 2407002 $zLate $zAsk))).Replace('"state":"COMMENTED"', '"state":"BOGUS"'))
# z3: hasNextPage "false" / 0 / null on a single comments page that holds the ACK
FakeStd $fdZ 2408 @(); PutFx $fdZ 'comments.2408.first.json' ((GConn 'comments' @((GN 2408001 $zAck 'ACK: plan')) $false $null 'OPEN').Replace('"hasNextPage":false', '"hasNextPage":"false"'))
FakeStd $fdZ 2409 @(); PutFx $fdZ 'comments.2409.first.json' ((GConn 'comments' @((GN 2409001 $zAck 'ACK: plan')) $false $null 'OPEN').Replace('"hasNextPage":false', '"hasNextPage":0'))
FakeStd $fdZ 2410 @(); PutFx $fdZ 'comments.2410.first.json' ((GConn 'comments' @((GN 2410001 $zAck 'ACK: plan')) $false $null 'OPEN').Replace('"hasNextPage":false', '"hasNextPage":null'))
# z4: a selected field missing (pullRequest.state, which the comments query selects); z4b: a name the query never selects on a comment node
FakeStd $fdZ 2411 @(); PutFx $fdZ 'comments.2411.first.json' (GConn 'comments' @((GN 2411001 $zAck 'ACK: plan')) $false $null '')
FakeStd $fdZ 2412 @(); PutFx $fdZ 'comments.2412.first.json' (GConn 'comments' @((Set-XField (GN 2412001 $zAck 'ACK: plan') 'bodyText' 'ACK: plan')) $false $null 'OPEN')
# controls: a well-formed answer still reads ANSWERED (2420) and UNANSWERED (2421: an owner ask after the ACK)
FakeStd $fdZ 2420 @((GN 2420001 $zAck 'ACK: plan'))
FakeStd $fdZ 2421 @((GN 2421001 $zAck 'ACK: plan'), (GN 2421002 $zLate 'ACK required: new blocker'))
$r = Run-Live 'z1-schema' @(2401, 2402, 2403, 2404, 2405, 2406, 2407, 2408, 2409, 2410, 2411, 2412, 2420, 2421) $fdZ
CheckE16 'z1 A1: the comments answer wrapped in a root array: UNKNOWN pr=2401 (pkg-r4-2: unwrapped, ANSWERED, exit 0)' (Test-XUnknown $r 2401 'gh-failed comments ') $r.text
CheckE16 'z1b A1: errors [null] beside a healthy data object: UNKNOWN pr=2402 (pkg-r4-2: [null] read as no errors, ANSWERED)' (Test-XUnknown $r 2402 'gh-failed comments ') $r.text
CheckE16 'z1c errors [] beside a healthy data object: UNKNOWN pr=2403 (an empty errors array is not a GraphQL answer shape)' (Test-XUnknown $r 2403 'gh-failed comments ') $r.text
CheckE16 'z1d A1: "Comments" in place of comments: UNKNOWN pr=2404 (pkg-r4-2: case-insensitive lookup, ANSWERED)' (Test-XUnknown $r 2404 'gh-failed comments ') $r.text
CheckE16 'z2 A3: review state "PEN<backslash-u00ad>DING" (soft hyphen) after the ACK: UNKNOWN pr=2405 (pkg-r4-2: compared equal to PENDING, the ask dropped, ANSWERED)' (Test-XUnknown $r 2405 'gh-failed reviews ') $r.text
CheckE16 'z2b A3: review state PENDING with a submittedAt (contradictory): UNKNOWN pr=2406 (pkg-r4-2: skipped as pending, ANSWERED)' (Test-XUnknown $r 2406 'gh-failed reviews ') $r.text
CheckE16 'z2c review state "BOGUS" (outside the enum): UNKNOWN pr=2407 (pkg-r4-2: any string accepted)' (Test-XUnknown $r 2407 'gh-failed reviews ') $r.text
CheckE16 'z3 hasNextPage "false" on the comments page: UNKNOWN pr=2408' (Test-XUnknown $r 2408 'gh-\S+ comments ') $r.text
CheckE16 'z3b hasNextPage 0 on the comments page: UNKNOWN pr=2409' (Test-XUnknown $r 2409 'gh-\S+ comments ') $r.text
CheckE16 'z3c hasNextPage null on the comments page: UNKNOWN pr=2410' (Test-XUnknown $r 2410 'gh-\S+ comments ') $r.text
CheckE16 'z4 the comments answer without pullRequest.state (a selected field): UNKNOWN pr=2411 reason=gh-failed comments node-field-missing state' (Test-XUnknown $r 2411 'gh-failed comments node-field-missing state') $r.text
CheckE16 'z4b a comment node carrying a name the query never selects (bodyText): UNKNOWN pr=2412 (pkg-r4-2: ignored, ANSWERED)' (Test-XUnknown $r 2412 'gh-failed comments ') $r.text
Check '[E16-guard] z9 control: a well-formed answer still reads ANSWERED pr=2420 by=2420001' (Has $r '^ANSWERED pr=2420 by=2420001 ') $r.text
Check '[E16-guard] z9b control: a well-formed answer with an owner ask after the ACK still reads UNANSWERED pr=2421' ((Has $r '^UNANSWERED pr=2421 ') -and -not (Has $r '^(ANSWERED|UNKNOWN) pr=2421 ')) $r.text
# z5 (A2 input): the -FixtureDir reviews.json seam with a duplicate lastEditedAt ("10:00Z" then null; ConvertFrom-Json keeps the last): comments-unparsable, never ANSWERED.
$zA2 = '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false,"endCursor":null},"nodes":[{"databaseId":22,"author":{"login":"layibabalola"},"state":"COMMENTED","submittedAt":"2026-10-15T08:30:00Z","lastEditedAt":"2026-10-15T10:00:00Z","lastEditedAt":null,"body":"ACK REQUIRED: G2"}]}}}}}'
$r = Run-CaseR 'z5-seam-dup-lastedited' 2430 (Feedback 2430 'not-merge-ready') $ack0900 $zA2
CheckE16 'z5 A2: the seam reviews.json node carries lastEditedAt twice: UNKNOWN pr=2430 reason=comments-unparsable (pkg-r4-2: last wins, ANSWERED)' ((Has $r '^UNKNOWN pr=2430 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2430 ')) $r.text
# z5b (A2 sibling): a legacy REST-shaped seam review row with a duplicate updated_at (10:30Z then 08:30Z)
$r = Run-CaseR 'z5b-seam-rest-dup' 2431 (Feedback 2431 'not-merge-ready') $ack0900 '[{"id":2431,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:30:00Z","updated_at":"2026-10-15T10:30:00Z","updated_at":"2026-10-15T08:30:00Z","body":"ACK required: inline review comment edited later"}]'
CheckE16 'z5b A2 sibling: a REST-shaped seam review row with updated_at twice: UNKNOWN pr=2431 reason=comments-unparsable (pkg-r4-2: last wins, ANSWERED)' ((Has $r '^UNKNOWN pr=2431 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2431 ')) $r.text
# z5c (A3 through the seam): the seam reviews.json node says state "PEN<backslash-u00ad>DING"
$r = Run-CaseR 'z5c-seam-state' 2432 (Feedback 2432 'not-merge-ready') $ack0900 $zA2.Replace('"lastEditedAt":"2026-10-15T10:00:00Z","lastEditedAt":null', '"lastEditedAt":null').Replace('"state":"COMMENTED","submittedAt":"2026-10-15T08:30:00Z"', ('"state":"PEN' + [char]92 + 'u00adDING","submittedAt":"2026-10-15T09:30:00Z"'))
CheckE16 'z5c A3 seam: a seam review node with state "PEN<backslash-u00ad>DING" after the ACK: UNKNOWN pr=2432 reason=comments-unparsable (pkg-r4-2: dropped as pending, ANSWERED)' ((Has $r '^UNKNOWN pr=2432 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2432 ')) $r.text
$r = Run-CaseR 'z5d-seam-control' 2433 (Feedback 2433 'not-merge-ready') $ack0900 $zA2.Replace('"lastEditedAt":"2026-10-15T10:00:00Z","lastEditedAt":null', '"lastEditedAt":null')
Check '[E16-guard] z5d seam control: the same seam answer with one lastEditedAt null (review 08:30Z, before the ACK) reads ANSWERED pr=2433 by=9801' (Has $r '^ANSWERED pr=2433 by=9801 ') $r.text
# z6 (A4, major): not executable here (it needs the scan thread descheduled after Process.Start, or after the last deadline check and before the decode). Checked by reading the Exec source:
# the one stopwatch starts BEFORE Process.Start, and the deadline is checked again after the answer is decoded.
$zSrc = [IO.File]::ReadAllText($Script); $zEx0 = $zSrc.IndexOf('function Exec('); $zEx = if ($zEx0 -ge 0) { $zSrc.Substring($zEx0, [Math]::Min(18000, $zSrc.Length - $zEx0)) } else { '' }   # r3: 9000 -> 18000 (the r3 B2 comment moved the late checks past 9000 chars)
$zSw = $zEx.IndexOf('$deadline = [Diagnostics.Stopwatch]::StartNew()'); $zSt = $zEx.IndexOf('$p = [Diagnostics.Process]::Start($psi)')
CheckE16 'z6 A4 by source: Exec starts its one stopwatch before Process.Start and refuses an answer decoded after the deadline' (($zSw -ge 0) -and ($zSt -gt $zSw) -and $zEx.Contains('(the answer was decoded after the deadline)')) "stopwatch=$zSw start=$zSt"
# z7 (A10 input): -MaxEditHistoryCalls 2; PRs 2611 / 2612 carry the same comment node id IC_z10x (databaseId 41, then null), 2613 a distinct IC_z10y; each a whitespace-only edit after the ACK.
# One history read per node id: IC_z10x is read ONCE (cached by node id), so IC_z10y is still read and 2613 is ANSWERED (pkg-r4-2: keys 41 and node:IC_z10x read IC_z10x twice; 2613 why=cap).
$fdZ7 = New-FakeDir 'z7-cache'; FakeRate $fdZ7 4000 4900
FakeStd $fdZ7 2611 @((GNI 'IC_z10x' 41 $lC $eWs $lEd), (GN 26112 $lAck 'ACK: plan'))
FakeStd $fdZ7 2612 @((Set-XField (GNI 'IC_z10x' 1 $lC $eWs $lEd) 'databaseId' $null), (GN 26122 $lAck 'ACK: plan'))
FakeStd $fdZ7 2613 @((GNI 'IC_z10y' 43 $lC $eWs $lEd), (GN 26132 $lAck 'ACK: plan'))
PutFx $fdZ7 'edits.IC_z10x.first.json' (EditsJson 41 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
PutFx $fdZ7 'edits.IC_z10y.first.json' (EditsJson 43 $lC $lEd @(@($lC, $eV0), @($lEd, $eWs)))
$r = Run-Live 'z7-cache' @(2611, 2612, 2613) $fdZ7 @('-MaxEditHistoryCalls', '2')
$zEd = @($r.log | Where-Object { $_ -match '^edits ' })
CheckE16 'z7 A10: one history read per node id: IC_z10x read once, IC_z10y read, ANSWERED pr=2613 (no why=cap)' ((@($zEd | Where-Object { $_ -ceq 'edits IC_z10x first' }).Count -eq 1) -and (@($zEd | Where-Object { $_ -ceq 'edits IC_z10y first' }).Count -eq 1) -and (Has $r '^ANSWERED pr=2613 by=26132 ') -and -not (Has $r 'why=cap')) (($zEd -join ' | ') + ' :: ' + $r.text)
Check '[E16-guard] z7b A10: 2611 (databaseId 41) is ANSWERED by its history; 2612 (databaseId null, the same node id, a history that says 41) is never ANSWERED' ((Has $r '^ANSWERED pr=2611 by=26112 ') -and -not (Has $r '^ANSWERED pr=2612 ')) $r.text
# z8 property / differential row (FIX-ROUND-CLASS-SWEEP-1 item 4): generated mutations of one valid comments answer against an exact oracle. Each selected field of the node gets each of the JSON
# values null, 1, "x", true, [] and {}; the oracle accepts it only when that JSON kind is the field's selected type. Every selected name is also dropped, case-flipped, duplicated and joined by an
# unselected sibling (all invalid). The validator (loaded alone from the scan's syntax tree) must agree with the oracle on every case and accept the original answer.
$zFnAst = $null
try { $zAst = [System.Management.Automation.Language.Parser]::ParseFile($Script, [ref]$null, [ref]$null); $zFnAst = $zAst.FindAll({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq 'Test-StrictGqlJson' }, $true) | Select-Object -First 1 } catch { $zFnAst = $null }
$z8Bad = [Collections.Generic.List[string]]::new(); $z8N = 0
if ($null -ne $zFnAst) {
    . ([scriptblock]::Create($zFnAst.Extent.Text))
    $zBase = { [ordered]@{ id = 'IC_p'; databaseId = 7; author = [ordered]@{ login = 'layibabalola' }; createdAt = '2026-10-15T09:00:00Z'; lastEditedAt = $null; body = 'ACK: plan' } }
    #   was: $zJson = { param($nd) return (GConn 'comments' @($nd) $false $null 'OPEN') }
    # COS-SCAN-CACHE-NEVER-STORES-1 r2: the connection name is the one the scan's comments query selects (timelineItems on a scan whose GqlQComments reads it, else comments), so the
    # oracle mutates the answer the validator under test is meant to accept.
    $zConn = if ([IO.File]::ReadAllText($Script).Contains('pullRequest(number:$n){state timelineItems(')) { 'timelineItems' } else { 'comments' }
    $zJson = { param($nd) return (GConn $zConn @($nd) $false $null 'OPEN') }
    $z8N++; if (-not (Test-StrictGqlJson (& $zJson (& $zBase)) 'comments')) { $z8Bad.Add('original rejected') }
    $zKinds = [ordered]@{ null = $null; int = 1; str = 'x'; bool = $true; arr = @(); obj = [ordered]@{} }
    $zOk = @{ id = @('str'); databaseId = @('null', 'int'); author = @('null'); createdAt = @(); lastEditedAt = @('null'); body = @('str') }
    foreach ($zf in @('id', 'databaseId', 'author', 'createdAt', 'lastEditedAt', 'body')) {
        foreach ($zk in $zKinds.Keys) {
            $nd = & $zBase; $nd[$zf] = $zKinds[$zk]
            $want = ($zOk[$zf] -ccontains $zk); $got = [bool](Test-StrictGqlJson (& $zJson $nd) 'comments'); $z8N++
            if ($got -ne $want) { $z8Bad.Add("$zf=$zk want=$want got=$got") }
        }
    }
    $zT = & $zJson (& $zBase)
    #   was: foreach ($zn in @('data', 'repository', 'pullRequest', 'state', 'comments', 'pageInfo', 'hasNextPage', 'endCursor', 'nodes', 'id', 'databaseId', 'author', 'login', 'createdAt', 'lastEditedAt', 'body')) {
    foreach ($zn in @('data', 'repository', 'pullRequest', 'state', $zConn, 'pageInfo', 'hasNextPage', 'endCursor', 'nodes', 'id', 'databaseId', 'author', 'login', 'createdAt', 'lastEditedAt', 'body')) {   # CACHE-NEVER-STORES-1 r2: $zConn
        $q = '"' + $zn + '":'
        if (-not $zT.Contains($q)) { $z8Bad.Add("no $zn in the base text"); continue }
        $flip = '"' + $(if ([char]::IsUpper($zn[0])) { $zn.Substring(0, 1).ToLowerInvariant() } else { $zn.Substring(0, 1).ToUpperInvariant() }) + $zn.Substring(1) + '":'
        foreach ($mt in @(@('case', $zT.Replace($q, $flip)), @('dup', $zT.Replace($q, $q + 'null,' + $q)), @('extra', $zT.Replace($q, '"' + $zn + 'X":null,' + $q)), @('rename', $zT.Replace($q, '"' + $zn + 'X":')))) {
            if ($zn -ceq 'endCursor' -and $mt[0] -ceq 'rename') { continue }   # endCursor is the one optional name (a missing cursor on a further page is already truncated)
            if ($zn -ceq 'id' -and $mt[0] -ceq 'rename') { continue }          # a comment's id is optional (rows predating the id field); an extra / case / dup id is still refused
            $z8N++; if (Test-StrictGqlJson $mt[1] 'comments') { $z8Bad.Add("$zn $($mt[0]) accepted") }
        }
    }
    foreach ($mt in @(('[' + $zT + ']'), ('{"errors":[null],' + $zT.Substring(1)), ('{"errors":[],' + $zT.Substring(1)), ('{"errors":{},' + $zT.Substring(1)), '{"data":null}', '{}', 'null', '"x"')) {
        $z8N++; if (Test-StrictGqlJson $mt 'comments') { $z8Bad.Add("root accepted: $mt") }
    }
    # ordinal / ASCII rows: a soft hyphen inside the owner login, and the review state "PEN<U+00AD>DING" (a culture compare ignores U+00AD), must both be refused; "PENDING" with submittedAt null passes
    $nd = & $zBase; $nd['author'] = [ordered]@{ login = ('layi' + [char]0xAD + 'babalola') }; $z8N++; if (Test-StrictGqlJson (& $zJson $nd) 'comments') { $z8Bad.Add('soft-hyphen login accepted') }
    $zRv = { param($st, $sub) return (GConn 'reviews' @([ordered]@{ databaseId = 5; author = [ordered]@{ login = 'layibabalola' }; state = $st; submittedAt = $sub; lastEditedAt = $null; body = 'x' })) }
    $z8N++; if (Test-StrictGqlJson (& $zRv ('PEN' + [char]0xAD + 'DING') $null) 'reviews') { $z8Bad.Add('soft-hyphen state accepted') }
    $z8N++; if (-not (Test-StrictGqlJson (& $zRv 'PENDING' $null) 'reviews')) { $z8Bad.Add('PENDING with submittedAt null rejected') }
    $z8N++; if (Test-StrictGqlJson (& $zRv 'PENDING' '2026-10-15T09:30:00Z') 'reviews') { $z8Bad.Add('PENDING with a submittedAt accepted') }
    $z8N++; if (-not (Test-StrictGqlJson (& $zRv 'APPROVED' '2026-10-15T09:30:00Z') 'reviews')) { $z8Bad.Add('APPROVED review rejected') }
}
CheckE16 "z8 property: Test-StrictGqlJson -Schema comments agrees with the exact oracle on every generated case ($z8N cases)" (($null -ne $zFnAst) -and $z8Bad.Count -eq 0) (($z8Bad | Select-Object -First 12) -join ' | ')
# ---- r1 fix 1 (adversary pass 17ba8fb6 on head 17ba8fb6: A2 A7 introduced majors, A3 A4 introduced minors). RED: run with -ScriptPath <the 17ba8fb6 post-image, 0752592e>.
# w1 (A2 input): an unexpected name "note\nfragment" (a JSON newline escape) in the comments answer; w1b (A2 sibling): an errors message "line1\nline2". Each must stay ONE physical UNKNOWN line
# that ends with its header_pr= field (17ba8fb6: the decoded newline split the row, header_pr on the second line).
$fdW = New-FakeDir 'w1-fix1'; FakeRate $fdW 4000 4900
FakeStd $fdW 2440 @(); PutFx $fdW 'comments.2440.first.json' ((GConn 'comments' @() $false $null 'OPEN').Replace('"nodes":[]', '"nodes":[],"note\nfragment":null'))
FakeStd $fdW 2441 @(); PutFx $fdW 'comments.2441.first.json' '{"errors":[{"message":"line1\nline2"}],"data":null}'
$r = Run-Live 'w1-fix1' @(2440, 2441) $fdW
CheckE16 'w1 A2: a hostile name "note<LF>fragment" stays inside ONE UNKNOWN pr=2440 line that ends with header_pr=2440 (17ba8fb6: split into two lines)' ((Has $r '^UNKNOWN pr=2440 reason=gh-failed comments node-field-unexpected note\?fragment .*header_pr=2440$') -and -not (Has $r '^fragment')) $r.text
CheckE16 'w1b A2 sibling: an errors message "line1<LF>line2" stays inside ONE UNKNOWN pr=2441 line that ends with header_pr=2441' ((Has $r '^UNKNOWN pr=2441 reason=gh-failed comments graphql-errors line1 line2.*header_pr=2441$') -and -not (Has $r '^line2')) $r.text
# w2 (A7, major): not executable here (it needs the scan thread descheduled between a wait's budget and the wait). Checked by reading the Exec source: ONE absolute deadline, a
# CancellationTokenSource armed before Process.Start, bounds the exit wait and both pipe waits (no milliseconds-left snapshot is waited on).
$zSrc2 = [IO.File]::ReadAllText($Script); $zEx2 = if ($zSrc2.IndexOf('function Exec(') -ge 0) { $zSrc2.Substring($zSrc2.IndexOf('function Exec('), [Math]::Min(12000, $zSrc2.Length - $zSrc2.IndexOf('function Exec('))) } else { '' }
$zCts = $zEx2.IndexOf('[Threading.CancellationTokenSource]::new('); $zSt2 = $zEx2.IndexOf('$p = [Diagnostics.Process]::Start($psi)')
CheckE16 'w2 A7 by source: a CancellationTokenSource armed before Process.Start bounds the exit wait and both pipe waits' (($zCts -ge 0) -and ($zSt2 -gt $zCts) -and $zEx2.Contains('if (-not (& $waitOn $p.WaitForExitAsync($cts.Token))) {') -and $zEx2.Contains('if (-not (& $waitOn $out) -or -not (& $waitOn $err))')) "cts=$zCts start=$zSt2"
# w3 (A3, minor): a GraphQL-shaped seam reviews.json that carries errors beside a well-formed data object is not a completed read: comments-unparsable (17ba8fb6: empty reviews, ANSWERED)
$r = Run-CaseR 'w3-seam-errors' 2443 (Feedback 2443 'not-merge-ready') $ack0900 '{"errors":[{"message":"partial"}],"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false,"endCursor":null},"nodes":[]}}}}}'
CheckE16 'w3 A3: a seam reviews answer with errors beside data: UNKNOWN pr=2443 reason=comments-unparsable' ((Has $r '^UNKNOWN pr=2443 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2443 ')) $r.text
# w4 (A4, minor): a REST-shaped seam review row with "Updated_at" (a case variant of a name the seam reads): comments-unparsable (17ba8fb6: read case-insensitively)
$r = Run-CaseR 'w4-seam-case' 2444 (Feedback 2444 'not-merge-ready') $ack0900 '[{"id":2444,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:30:00Z","Updated_at":"2026-10-15T10:30:00Z","body":"ACK required: inline review comment edited later"}]'
CheckE16 'w4 A4: a REST seam review row with "Updated_at": UNKNOWN pr=2444 reason=comments-unparsable' ((Has $r '^UNKNOWN pr=2444 reason=comments-unparsable') -and -not (Has $r '^(ANSWERED|UNANSWERED) pr=2444 ')) $r.text
# ---- r2 (adversary pass 17ba8fb6 A1, DISTINGUISH, pinned): the A1 input verbatim. Thread-only PR: ask 7701 created 12:00Z, edited 15:00Z (history G1 at 12:00Z -> G2 at 15:00Z, substantive),
# owner ACK 7702 at 13:00Z, unedited ask 7703 at 14:00Z. 7703 is a PROVEN unanswered ask (the only owner answer is older), so its 14:00Z deadline is a real obligation. 7701's history cannot
# change the verdict (no answer newer than the proven 14:00Z ask), so it is not read (adversary 28253086 A1, row n1), and an unread history dates the row by its newest PROVEN ask (hub ruling 1,
# r6; adversary e4b4624d A1, rows x1 and E9 f7g). The two other routes each reopen a keyed finding: read it (28253086 A1 / n1) or date it by the unproved 15:00Z edit (e4b4624d A1 / x1, f7g).
# The printed deadline is never later than a proven open ask's own deadline. Guard row: passes on 0752592e and on this round's post-image alike.
$a1Hist = EditsJson 7701 '2026-10-16T12:00:00Z' '2026-10-16T15:00:00Z' @(@('2026-10-16T12:00:00Z', 'ACK required on G1.'), @('2026-10-16T15:00:00Z', 'ACK required on G2.'))
$r = Run-ThreadE 'w5-a1-floor-distinguish' 2457 @((CommentU 7701 '2026-10-16T12:00:00Z' '2026-10-16T15:00:00Z' 'ACK required on G2.' 'grok-bot'), (Comment 7702 '2026-10-16T13:00:00Z' 'ACK: plan'), (Comment 7703 '2026-10-16T14:00:00Z' 'ACK required on G3.' 'grok-bot')) @{ '7701.edits.json' = $a1Hist }
Check '[E16-guard] w5 17ba8fb6 A1 (DISTINGUISH): the unread 7701 history leaves the row on the newest PROVEN open ask: UNANSWERED pr=2457 ask_utc=14:00Z deadline=next day 14:00Z ask_comment=7703, exit 10' ((Has $r '^UNANSWERED pr=2457 head=unknown ask_utc=2026-10-16T14:00:00Z deadline=2026-10-17T14:00:00Z ask_comment=7703 ask_src=thread$') -and -not (Has $r '^(ANSWERED|UNKNOWN) pr=2457 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# ---- r2 fix 1 (adversary pass 4defc525 on head 4defc525: A1 A2 introduced majors; A7 advisory). RED: run with -ScriptPath <the 4defc525 post-image, c41f9304>.
# w6 (A1 input): a gh answer whose bytes are not well-formed UTF-8 (one FF byte inside a comment / review body: "ACK REQUIRE<FF>") fails the read: UNKNOWN for that PR, never ANSWERED
# (4defc525: the lenient StreamReader made it U+FFFD, the strict schema passed the valid string, no ask was found, ANSWERED, exit 0). The fake gh replies <fixture>.bytes byte for byte.
$w6Bytes = { param([string]$Txt) $i = $Txt.IndexOf('ZZ'); $pre = [Text.Encoding]::ASCII.GetBytes($Txt.Substring(0, $i)); $post = [Text.Encoding]::ASCII.GetBytes($Txt.Substring($i + 2)); return [byte[]]($pre + @([byte]0xFF) + $post) }
$fdU = New-FakeDir 'w6-fix2'; FakeRate $fdU 4000 4900
$w6Ack = GN 2450001 '2026-10-15T09:00:00Z' 'ACK: plan'
FakeStd $fdU 2450 @($w6Ack)
[IO.File]::WriteAllBytes((Join-Path $fdU 'comments.2450.first.json.bytes'), (& $w6Bytes (GConn 'comments' @($w6Ack, (GN 2450002 '2026-10-15T10:00:00Z' 'ACK REQUIREZZ')) $false $null 'OPEN')))
FakeStd $fdU 2451 @((GN 2451001 '2026-10-15T09:00:00Z' 'ACK: plan'))
[IO.File]::WriteAllBytes((Join-Path $fdU 'reviews.2451.first.json.bytes'), (& $w6Bytes (GConn 'reviews' @((GRev 2451002 '2026-10-15T10:00:00Z' 'ACK REQUIREZZ')))))
$r = Run-Live 'w6-fix2' @(2450, 2451) $fdU
CheckE16 'w6 4defc525 A1: a comments answer with an FF byte ("ACK REQUIRE<FF>") is UNKNOWN pr=2450 (stdout-not-strict-utf8), never ANSWERED (4defc525: U+FFFD, ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2450 .*stdout-not-strict-utf8') -and -not (Has $r '^ANSWERED pr=2450 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
CheckE16 'w6b 4defc525 A1 sibling: a reviews answer with an FF byte is UNKNOWN pr=2451 (stdout-not-strict-utf8), never ANSWERED' ((Has $r '^UNKNOWN pr=2451 .*stdout-not-strict-utf8') -and -not (Has $r '^ANSWERED pr=2451 ')) "exit=$($r.exit) $($r.text)"
# w6c / w6d (A1 seam siblings): a -FixtureDir <N>.comments.json / <N>.reviews.json whose bytes are not well-formed UTF-8 is UNKNOWN (4defc525: ReadAllText made U+FFFD, ANSWERED)
$w6Dir = Join-Path $WorkRoot 'w6c-seam-utf8'; New-Item -ItemType Directory -Path $w6Dir -Force | Out-Null
foreach ($w6p in 2452, 2453) { [IO.File]::WriteAllText((Join-Path $w6Dir "pr-$w6p.md"), (Feedback $w6p 'not-merge-ready'), $utf8); [IO.File]::WriteAllText((Join-Path $w6Dir "$w6p.state.txt"), 'OPEN', $utf8) }
[IO.File]::WriteAllBytes((Join-Path $w6Dir '2452.comments.json'), (& $w6Bytes ('[{"id":2452001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":"ACK: plan"},{"id":2452002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T10:00:00Z","body":"ACK REQUIREZZ"}]')))
[IO.File]::WriteAllText((Join-Path $w6Dir '2453.comments.json'), '[{"id":2453001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":"ACK: plan"}]', $utf8)
[IO.File]::WriteAllBytes((Join-Path $w6Dir '2453.reviews.json'), (& $w6Bytes ('[{"id":2453002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T10:00:00Z","updated_at":"2026-10-15T10:00:00Z","body":"ACK REQUIREZZ"}]')))
$r = Run-Scan -Dir $w6Dir -Name 'w6c-seam-utf8'
CheckE16 'w6c 4defc525 A1 seam sibling: a fixture comments.json with an FF byte is UNKNOWN pr=2452 reason=fixture-comments-unparsable (4defc525: ANSWERED)' ((Has $r '^UNKNOWN pr=2452 reason=fixture-comments-unparsable') -and -not (Has $r '^ANSWERED pr=2452 ')) "exit=$($r.exit) $($r.text)"
CheckE16 'w6d 4defc525 A1 seam sibling: a fixture reviews.json with an FF byte is UNKNOWN pr=2453 reason=gh-failed reviews seam-not-strict-utf8 (4defc525: ANSWERED)' ((Has $r '^UNKNOWN pr=2453 reason=gh-failed reviews seam-not-strict-utf8') -and -not (Has $r '^ANSWERED pr=2453 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w7 (A2): no child is started once the deadline is spent. w7 by source: the pre-start guard sits between the stopwatch and Process.Start. w7b / w7c: -GhTimeoutSec 0 starts no gh (an
# empty calls.log) and every PR is UNKNOWN, exit 20; -GitTimeoutSec 0 fails closed, exit 20.
$zSrc3 = [IO.File]::ReadAllText($Script); $zEx3 = if ($zSrc3.IndexOf('function Exec(') -ge 0) { $zSrc3.Substring($zSrc3.IndexOf('function Exec('), [Math]::Min(14000, $zSrc3.Length - $zSrc3.IndexOf('function Exec('))) } else { '' }
$zG3 = $zEx3.IndexOf('(the deadline passed before the child started)'); $zSw3 = $zEx3.IndexOf('$deadline = [Diagnostics.Stopwatch]::StartNew()'); $zSt3 = $zEx3.IndexOf('$p = [Diagnostics.Process]::Start($psi)')
CheckE16 'w7 4defc525 A2 by source: Exec refuses to start the child when the timeout is below 1 s or the deadline already passed (guard between the stopwatch and Process.Start)' (($zG3 -gt $zSw3) -and ($zSw3 -ge 0) -and ($zSt3 -gt $zG3) -and $zEx3.Contains('[long]$TimeoutSec -lt 1 -or $cts.IsCancellationRequested')) "guard=$zG3 stopwatch=$zSw3 start=$zSt3"
$fdT = New-FakeDir 'w7-fix2'; FakeRate $fdT 4000 4900; FakeStd $fdT 2454 @((GN 2454001 '2026-10-15T09:00:00Z' 'ACK: plan'))
$r = Run-Live 'w7-fix2' @(2454) $fdT @('-GhTimeoutSec', '0')
Check '[E16-guard] w7b -GhTimeoutSec 0: no gh child runs (empty calls.log), UNKNOWN pr=2454, exit 20' ((@($r.log).Count -eq 0) -and (Has $r '^UNKNOWN pr=2454 ') -and -not (Has $r '^ANSWERED pr=2454 ') -and $r.exit -eq 20) "exit=$($r.exit) log=$(@($r.log) -join ';') $($r.text)"
$fdT2 = New-FakeDir 'w7c-fix2'; FakeRate $fdT2 4000 4900; FakeStd $fdT2 2455 @((GN 2455001 '2026-10-15T09:00:00Z' 'ACK: plan'))
$r = Run-Live 'w7c-fix2' @(2455) $fdT2 @('-GitTimeoutSec', '0')
Check '[E16-guard] w7c -GitTimeoutSec 0: the bus cannot be read, the scan fails closed (exit 20), no ANSWERED row' (-not (Has $r '^ANSWERED ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w8 (4defc525 A7 advisory, in scope: the r1 strict seam guard skipped a blank file): a whitespace-only <N>.comments.json is UNKNOWN, in the bus pass (green record, OPEN) and in the thread pass
$w8Dir = Join-Path $WorkRoot 'w8-seam-blank'; New-Item -ItemType Directory -Path $w8Dir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $w8Dir 'pr-2458.md'), (Feedback 2458 'merge-when-ci-green' "All good.`n"), $utf8); [IO.File]::WriteAllText((Join-Path $w8Dir '2458.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $w8Dir '2458.comments.json'), '   ', $utf8); [IO.File]::WriteAllText((Join-Path $w8Dir '2459.comments.json'), '   ', $utf8)
[IO.File]::WriteAllText((Join-Path $w8Dir 'open-prs.json'), '[{"number":2458},{"number":2459}]', $utf8)
$r = Run-Scan -Dir $w8Dir -Name 'w8-seam-blank'
CheckE16 'w8 4defc525 A7: a whitespace-only fixture comments.json is UNKNOWN pr=2458 reason=fixture-comments-unparsable (4defc525: NOASK, exit 0)' ((Has $r '^UNKNOWN pr=2458 reason=fixture-comments-unparsable') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
CheckE16 'w8b 4defc525 A7 thread sibling: a whitespace-only thread-only comments.json is UNKNOWN pr=2459 reason=fixture-comments-unparsable (4defc525: no row)' (Has $r '^UNKNOWN pr=2459 reason=fixture-comments-unparsable') "exit=$($r.exit) $($r.text)"
# ---- r2 fix 2 (adversary pass 2a6f3782 on head 2a6f3782: A1 A2 A3 A4 introduced majors). RED: run with -ScriptPath <the 2a6f3782 post-image, 81090b49>.
# w9 (A3): a call Exec refused before Process.Start is not counted: -GhTimeoutSec 0 reports calls_graphql=0 and calls_rate_limit=0 in the SCAN header (2a6f3782: comments:1, rate_limit 1)
$fdT3 = New-FakeDir 'w9-fix3'; FakeRate $fdT3 4000 4900; FakeStd $fdT3 2460 @((GN 2460001 '2026-10-15T09:00:00Z' 'ACK: plan'))
$r = Run-Live 'w9-fix3' @(2460) $fdT3 @('-GhTimeoutSec', '0')
CheckE16 'w9 2a6f3782 A3: -GhTimeoutSec 0 starts no gh and the SCAN header counts none (calls_graphql=0, every kind 0, calls_rate_limit=0), exit 20' ((Has $r '^SCAN .*;calls_graphql=0;calls_by_kind=list:0,comments:0,reviews:0,threads:0,pages:0;calls_rate_limit=0 ') -and (@($r.log).Count -eq 0) -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w10 (A1): a rate_limit answer with one stray FF byte (in an extra field) and graphql remaining=7 is still READ as below the floor: the scan refuses before any per-PR call, exit 20
# (2a6f3782: the strict decoder failed it, the budget read as unreadable, the scan went on and printed ANSWERED, exit 0; the base decoding read remaining=7).
$fdT4 = New-FakeDir 'w10-fix3'; FakeStd $fdT4 2461 @((GN 2461001 '2026-10-15T09:00:00Z' 'ACK: plan'))
[IO.File]::WriteAllBytes((Join-Path $fdT4 'rate_limit.json.bytes'), (& $w6Bytes '{"resources":{"core":{"limit":5000,"remaining":4000,"reset":0},"graphql":{"limit":5000,"remaining":7,"reset":0}},"note":"ZZ"}'))
$r = Run-Live 'w10-fix3' @(2461) $fdT4
CheckE16 'w10 2a6f3782 A1: a rate_limit answer with an FF byte and graphql remaining=7 refuses the scan (UNKNOWN pr=- reason=rate-limit graphql_remaining=7, no ANSWERED, exit 20)' ((Has $r '^UNKNOWN pr=- reason=rate-limit graphql_remaining=7 ') -and -not (Has $r '^ANSWERED pr=2461 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w11 (A2) by source: each late check in Exec (after the waits, after the raw decode, after the text decode) also asks the timer that was armed first ($cts.IsCancellationRequested)
$zSrc4 = [IO.File]::ReadAllText($Script); $zEx4 = if ($zSrc4.IndexOf('function Exec(') -ge 0) { $zSrc4.Substring($zSrc4.IndexOf('function Exec('), [Math]::Min(16000, $zSrc4.Length - $zSrc4.IndexOf('function Exec('))) } else { '' }
$zLate4 = [regex]::Matches($zEx4, [regex]::Escape('if ($cts.IsCancellationRequested -or $deadline.ElapsedMilliseconds -ge [long]$TimeoutSec * 1000) {')).Count
$zOld4 = [regex]::Matches($zEx4, '(?m)^\s*if \(\$deadline\.ElapsedMilliseconds -ge').Count
CheckE16 'w11 2a6f3782 A2 by source: the three late deadline checks in Exec also ask the timer (2a6f3782: stopwatch only, two clock origins)' (($zLate4 -eq 3) -and ($zOld4 -eq 0)) "late_with_timer=$zLate4 stopwatch_only=$zOld4"
# ---- COS-SCAN-GQL-RESPONSE-SCHEMA-1 r3 (key sol r2 on pkg-r2-3 a03933a0: B1 B2 B3 B4 blockers). CheckE17 rows: run with -ScriptPath <the pkg-r2-3 post-image, 109d6388> and
# `E17_ROWS failed` must equal the rows marked RED (w12 w12b w12c w12d w13). x4b / x4c check this suite's own x4 judge and reap (B3 / B4 are test defects; their RED proof is red-x4.ps1 in the r3 run dir).
$e17Total = 0; $e17Fail = 0
function CheckE17([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:e17Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [E17] $Name" } else { $script:fail++; $script:e17Fail++; Write-Output "FAIL [E17] $Name :: $Detail" }
}
# A live run with ONE green bus record (verdict merge-when-ci-green, no ask text) and the PR states from the fake gh `pr list` (list.json / list.json.bytes in the fake dir) or, with -ListText,
# from a -PrStateFile holding that text.
function Run-LiveGreen([string]$Name, [int]$Pr, [string]$FakeDir, [string]$ListText = $null) {
    $dir = Join-Path $b1Root $Name; $bus2 = Join-Path $dir 'bus'
    New-Item -ItemType Directory -Path (Join-Path $bus2 'cos-feedback\mlv-app') -Force | Out-Null
    & git -C $bus2 init -q -b master 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $bus2 "cos-feedback\mlv-app\pr-$Pr.md"), (Feedback $Pr 'merge-when-ci-green' "All good.`n"), $utf8)
    & git -C $bus2 add cos-feedback 2>&1 | Out-Null
    & git -C $bus2 -c user.name=t -c user.email=t@example.invalid commit -q -m 'e17 fixture' 2>&1 | Out-Null
    $extra = @()
    if (-not [string]::IsNullOrEmpty($ListText)) { <# a [string] parameter binds $null as '': no -ListText = the fake gh list #> $lf0 = Join-Path $dir 'list.json'; [IO.File]::WriteAllText($lf0, $ListText, $utf8); $extra = @('-PrStateFile', $lf0) }
    $env:COS_FAKE_DIR = $FakeDir
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus2 -Ref master -OutFile (Join-Path $dir 'out.md') -Repo $repo -GhExe $fakeCmd @extra 2>&1
    $code = $LASTEXITCODE
    $env:COS_FAKE_DIR = ''
    return @{ exit = $code; lines = @($lines | ForEach-Object { "$_" }); text = (@($lines) -join "`n") }
}
$e17Ask = GN 2470002 '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'
# w12 (B1 input): no -PrStateFile; gh pr list exits 0 with [{"number":2470,"state":"OP<FF>EN"}]; the open thread holds an unanswered owner ACK REQUIRED comment (10:00Z, after the 08:12Z header).
# pkg-r2-3: the list kept "OP<U+FFFD>EN" as the state, NOASK pr=2470 and no thread row, exit 0. Now the list fails: UNKNOWN pr=- reason=pr-state-list-failed, the comment is read, exit 20.
$fdL = New-FakeDir 'w12-list-ff'; FakeRate $fdL 4000 4900; FakeStd $fdL 2470 @($e17Ask)
[IO.File]::WriteAllBytes((Join-Path $fdL 'list.json.bytes'), (& $w6Bytes '[{"number":2470,"state":"OPZZEN"}]'))
$r = Run-LiveGreen 'w12-list-ff' 2470 $fdL
CheckE17 'w12 sol r2 B1 (RED): a gh pr list state "OP<FF>EN" fails the list (UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed state), no NOASK pr=2470, exit 20 (pkg-r2-3: NOASK, exit 0)' ((Has $r '^UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed state number=2470$') -and -not (Has $r '^NOASK pr=2470 ') -and (Has $r '^UNANSWERED pr=2470 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w12b (B1 sibling, the -PrStateFile seam; fable r2 A11): a state "OPNE" fails the list the same way (pkg-r2-3: NOASK pr=2471, exit 0)
$fdL2 = New-FakeDir 'w12b-statefile'; FakeRate $fdL2 4000 4900; FakeStd $fdL2 2471 @((GN 2471002 '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'))
$r = Run-LiveGreen 'w12b-statefile' 2471 $fdL2 '[{"number":2471,"state":"OPNE"}]'
CheckE17 'w12b sol r2 B1 sibling (RED): a -PrStateFile state "OPNE" fails the list (UNKNOWN pr=- reason=pr-state-list-failed), no NOASK pr=2471, exit 20 (pkg-r2-3: NOASK, exit 0)' ((Has $r '^UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed state number=2471$') -and -not (Has $r '^NOASK pr=2471 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w12c (B1 sibling, the -FixtureDir <N>.state.txt seam): "OPNE" with a green record and an owner ask comment is UNKNOWN pr=2472 reason=pr-state-unrecognised (pkg-r2-3: NOASK, exit 0)
$w12cDir = Join-Path $WorkRoot 'w12c-fixture-state'; New-Item -ItemType Directory -Path $w12cDir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $w12cDir 'pr-2472.md'), (Feedback 2472 'merge-when-ci-green' "All good.`n"), $utf8); [IO.File]::WriteAllText((Join-Path $w12cDir '2472.state.txt'), 'OPNE', $utf8)
[IO.File]::WriteAllText((Join-Path $w12cDir '2472.comments.json'), '[{"id":2472001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T10:00:00Z","body":"ACK REQUIRED: approve G2."}]', $utf8)
$r = Run-Scan -Dir $w12cDir -Name 'w12c-fixture-state'
CheckE17 'w12c sol r2 B1 sibling (RED): a fixture state.txt "OPNE" is UNKNOWN pr=2472 reason=pr-state-unrecognised, exit 20 (pkg-r2-3: NOASK, exit 0)' ((Has $r '^UNKNOWN pr=2472 reason=pr-state-unrecognised state=OPNE$') -and -not (Has $r '^(NOASK|ANSWERED) pr=2472 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w12d (B1 sibling): one PR listed twice, OPEN and CLOSED, fails the list (pkg-r2-3: the last entry won, NOASK pr=2473 state=CLOSED, exit 0)
$fdL4 = New-FakeDir 'w12d-dup'; FakeRate $fdL4 4000 4900; FakeStd $fdL4 2473 @((GN 2473002 '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'))
$r = Run-LiveGreen 'w12d-dup' 2473 $fdL4 '[{"number":2473,"state":"OPEN"},{"number":2473,"state":"CLOSED"}]'
CheckE17 'w12d sol r2 B1 sibling (RED): PR 2473 listed OPEN and CLOSED fails the list (UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed duplicate), no NOASK, exit 20 (pkg-r2-3: NOASK state=CLOSED, exit 0)' ((Has $r '^UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed duplicate number=2473$') -and -not (Has $r '^NOASK pr=2473 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w12e (guard): a healthy list keeps the forgiveness that is left (any case, JSON blanks BETWEEN tokens; r3 fix 2 refuses blanks inside the state, fable r3 note) and the PR is read: UNANSWERED pr=2474, no pr-state-list-failed row, exit 10
$fdL5 = New-FakeDir 'w12e-guard'; FakeRate $fdL5 4000 4900; FakeStd $fdL5 2474 @((GN 2474002 '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'))
#   was (r3 head 5d709d03 / fb5690ce): '[{"number":2474,"state":" open "},...]' (blanks INSIDE the state string were forgiven; adversary fb5690ce A1 turned that into a raw-LF bypass, row w15).
$r = Run-LiveGreen 'w12e-guard' 2474 $fdL5 "[ {`"number`": 2474, `"state`": `"open`"} ,`r`n {`"number`":2475,`"state`":`"MERGED`"} ]`n"
Check '[E17-guard] w12e a healthy list (JSON blanks and CRLF between tokens, a lowercase "open", MERGED) is still trusted: UNANSWERED pr=2474, no pr-state-list-failed row, exit 10' ((Has $r '^UNANSWERED pr=2474 ') -and -not (Has $r 'pr-state-list-failed') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# w14 (r3 fix 1, adversary pass 5d709d03 A1 introduced blocker; A2 pre-existing blocker advisory, in scope): list shapes that ConvertFrom-Json forgave or an if-expression unrolled. Each is a
# green record with an unanswered owner ACK REQUIRED comment and a list naming it CLOSED: the list must fail (pr-state-list-failed, exit 20), never NOASK. 5d709d03: NOASK state=CLOSED, exit 0.
$w14Cases = [ordered]@{
    'w14 A1 "number":[2480] (an array)'                 = @(2480, '[{"number":[2480],"state":"CLOSED"}]')
    'w14b A2 an object root (no array)'                 = @(2481, '{"number":2481,"state":"CLOSED"}')
    'w14c A2 a duplicate "state" key (OPEN then CLOSED)' = @(2482, '[{"number":2482,"state":"OPEN","state":"CLOSED"}]')
    'w14d A2 case-variant keys "Number" / "State"'      = @(2483, '[{"Number":2483,"State":"CLOSED"}]')
    'w14e A2 a trailing comma'                          = @(2484, '[{"number":2484,"state":"CLOSED"},]')
}
foreach ($wk in $w14Cases.Keys) {
    $wp = [int]$w14Cases[$wk][0]; $wl = [string]$w14Cases[$wk][1]
    $fdW14 = New-FakeDir "w14-$wp"; FakeRate $fdW14 4000 4900; FakeStd $fdW14 $wp @((GN ([long]$wp * 1000 + 2) '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'))
    $r = Run-LiveGreen "w14-$wp" $wp $fdW14 $wl
    CheckE17 "$wk fails the list: UNKNOWN pr=- reason=pr-state-list-failed, no NOASK pr=$wp, exit 20 (5d709d03: NOASK state=CLOSED, exit 0)" ((Has $r '^UNKNOWN pr=- reason=pr-state-list-failed ') -and -not (Has $r "^NOASK pr=$wp ") -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w15 (r3 fix 2, adversary pass fb5690ce A1 introduced blocker): a RAW LF / CR / tab (the byte itself, not a \n escape) inside the state string before CLOSED. ConvertFrom-Json accepts it;
# fb5690ce took it as an outer blank and its blank-stripping compare removed it: NOASK state=CLOSED, exit 0. Now the state must be letters only: the list fails, exit 20.
foreach ($wc in @(@(2486, "`n", 'LF'), @(2487, "`r", 'CR'), @(2488, "`t", 'TAB'))) {
    $wp = [int]$wc[0]
    $fdW15 = New-FakeDir "w15-$wp"; FakeRate $fdW15 4000 4900; FakeStd $fdW15 $wp @((GN ([long]$wp * 1000 + 2) '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'))
    $r = Run-LiveGreen "w15-$wp" $wp $fdW15 ('[{"number":' + $wp + ',"state":"' + $wc[1] + 'CLOSED"}]')
    CheckE17 "w15 fb5690ce A1: a raw $($wc[2]) inside the state string before CLOSED fails the list: UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed state, no NOASK pr=$wp, exit 20 (fb5690ce: NOASK state=CLOSED, exit 0)" ((Has $r "^UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed state number=$wp$") -and -not (Has $r "^NOASK pr=$wp ") -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w16 (r4, key sol r3 S1 blocker): ConvertFrom-Json accepts a list followed by a NUL, and pkg-r3's canonical compare was the culture -cne, which ignores a NUL (and U+200B / U+00AD /
# U+FEFF), so the malformed text was trusted: NOASK state=CLOSED, the PR left the thread pass, exit 0. Now a control character other than tab / CR / LF refuses the list before it is
# parsed (list-entry-malformed control-char) and the compare is ordinal (list-entry-malformed shape): UNKNOWN pr=- reason=pr-state-list-failed, the PR is read, exit 20.
$fdW16 = New-FakeDir 'w16-gh-nul'; FakeRate $fdW16 4000 4900; FakeStd $fdW16 2490 @((GN 2490002 '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'))
[IO.File]::WriteAllBytes((Join-Path $fdW16 'list.json.bytes'), [byte[]]([Text.Encoding]::ASCII.GetBytes('[{"number":2490,"state":"CLOSED"}]') + @([byte]0)))
$r = Run-LiveGreen 'w16-gh-nul' 2490 $fdW16
CheckE17 'w16 sol r3 S1 (RED, the sol input): gh pr list stdout [{"number":2490,"state":"CLOSED"}] + a NUL byte fails the list (UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed control-char), the PR is read (UNANSWERED pr=2490), no NOASK, exit 20 (pkg-r3: NOASK state=CLOSED, exit 0)' ((Has $r '^UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed control-char$') -and -not (Has $r '^NOASK pr=2490 ') -and (Has $r '^UNANSWERED pr=2490 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$w16Cases = [ordered]@{
    'w16b -PrStateFile list + a trailing NUL'           = @(2491, ('[{"number":2491,"state":"CLOSED"}]' + [char]0), 'control-char')
    'w16c a NUL between the two keys'                   = @(2492, ('[{"number":2492,' + [char]0 + '"state":"CLOSED"}]'), 'control-char')
    'w16d a U+200B (zero width space) between tokens'   = @(2493, ('[{"number":2493,' + [char]0x200B + '"state":"CLOSED"}]'), '')
    'w16e a U+00AD (soft hyphen) before the closing ]'  = @(2494, ('[{"number":2494,"state":"CLOSED"}' + [char]0xAD + ']'), '')
    'w16f a U+FEFF after the opening ['                 = @(2489, ('[' + [char]0xFEFF + '{"number":2489,"state":"CLOSED"}]'), '')
    'w16g a DEL (U+007F) after the list'                = @(2485, ('[{"number":2485,"state":"CLOSED"}]' + [char]0x7F), 'control-char')
}
foreach ($wk in $w16Cases.Keys) {
    $wp = [int]$w16Cases[$wk][0]; $wl = [string]$w16Cases[$wk][1]; $wwhy = [string]$w16Cases[$wk][2]
    $fdW16b = New-FakeDir "w16-$wp"; FakeRate $fdW16b 4000 4900; FakeStd $fdW16b $wp @((GN ([long]$wp * 1000 + 2) '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'))
    $r = Run-LiveGreen "w16-$wp" $wp $fdW16b $wl
    $wrx = if ($wwhy) { "^UNKNOWN pr=- reason=pr-state-list-failed list-entry-malformed $wwhy$" } else { '^UNKNOWN pr=- reason=pr-state-list-failed ' }
    CheckE17 "$wk (sol r3 S1 class) fails the list: UNKNOWN pr=- reason=pr-state-list-failed$(if ($wwhy) { " list-entry-malformed $wwhy" }), no NOASK pr=$wp, exit 20 (pkg-r3: the culture compare ignored it)" ((Has $r $wrx) -and -not (Has $r "^NOASK pr=$wp ") -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w17 (r4, key sol r3 S1; FIX-ROUND-CLASS-SWEEP-1 item 4: a differential row for the list parser against an exact oracle, owed since r3). A seeded generator inserts one or two characters
# into the canonical list '[{"number":2499,"state":"CLOSED"}]' (PR 2499 is OPEN in truth: a green record and an unanswered owner ask). The ORACLE is independent of the scan: the list is
# trusted iff every inserted character is a JSON blank (space, tab, CR, LF) placed between tokens (outside a string literal, i.e. an even number of '"' before it, and not between two
# digits of the number). Trusted = NOASK pr=2499 state=CLOSED, exit 0; anything else = UNKNOWN pr=- reason=pr-state-list-failed, no NOASK, exit 20. Half the draws are JSON blanks, half
# come from NUL, U+0001, U+001F, DEL, NEL, NBSP, U+00AD, U+200B, U+2028, U+FEFF. Positions 1..Length (never before '[', where U+FEFF would be read as a byte order mark).
$w17Canon = '[{"number":2499,"state":"CLOSED"}]'
$w17Blank = @(' ', "`t", "`r", "`n")
$w17Other = @([string][char]0, [string][char]1, [string][char]0x1F, [string][char]0x7F, [string][char]0x85, [string][char]0xA0, [string][char]0xAD, [string][char]0x200B, [string][char]0x2028, [string][char]0xFEFF)
$w17Rng = [Random]::new(20261205)
$fdW17 = New-FakeDir 'w17-prop'; FakeRate $fdW17 4000 4900; FakeStd $fdW17 2499 @((GN 2499002 '2026-10-15T10:00:00Z' 'ACK REQUIRED: approve G2.'))
$w17Bad = [Collections.Generic.List[string]]::new(); $w17N = 28; $w17Trust = 0
for ($k = 0; $k -lt $w17N; $k++) {
    $txt = $w17Canon; $trust = $true; $desc = @()
    $nIns = 1 + $w17Rng.Next(2)
    for ($m = 0; $m -lt $nIns; $m++) {
        $pos = 1 + $w17Rng.Next($txt.Length)
        $ch = if ($w17Rng.Next(2) -eq 0) { $w17Blank[$w17Rng.Next($w17Blank.Count)] } else { $w17Other[$w17Rng.Next($w17Other.Count)] }
        $quotes = @($txt.Substring(0, $pos).ToCharArray() | Where-Object { [int]$_ -eq 34 }).Count
        $inNum = ($pos -lt $txt.Length) -and [char]::IsDigit($txt[$pos - 1]) -and [char]::IsDigit($txt[$pos])
        $isBlank = (@(32, 9, 13, 10) -contains [int][char]$ch)
        if (-not $isBlank -or ($quotes % 2) -eq 1 -or $inNum) { $trust = $false }
        $desc += ('U+{0:X4}@{1}' -f [int][char]$ch, $pos)
        $txt = $txt.Insert($pos, $ch)
    }
    if ($trust) { $w17Trust++ }
    $r = Run-LiveGreen "w17-$k" 2499 $fdW17 $txt
    $ok = if ($trust) { (Has $r '^NOASK pr=2499 ') -and -not (Has $r 'pr-state-list-failed') -and $r.exit -eq 0 } else { (Has $r '^UNKNOWN pr=- reason=pr-state-list-failed ') -and -not (Has $r '^NOASK pr=2499 ') -and $r.exit -eq 20 }
    if (-not $ok) { $w17Bad.Add("case $k [$($desc -join ' ')] oracle=$(if ($trust) { 'trust' } else { 'refuse' }) exit=$($r.exit) $((@($r.lines) | Where-Object { $_ -match '^(NOASK|UNKNOWN|UNANSWERED) ' }) -join ' | ')") }
}
CheckE17 "w17 property (sol r3 S1 class; seed 20261205, $w17N generated lists, $w17Trust trusted by the oracle): the scan trusts a PR list exactly when the oracle does (JSON blanks between tokens only); every other insertion is UNKNOWN pr=- pr-state-list-failed, exit 20" (($w17Bad.Count -eq 0) -and ($w17Trust -gt 0) -and ($w17Trust -lt $w17N)) ($w17Bad -join ' // ')
# w18 (r4, sol r3 S1 class sweep: culture-sensitive equality on untrusted text, the seam / bus siblings; RED on pkg-r3).
# w18a: a bus verdict "merge-when-ci-green<U+00AD>" is not the green verdict (culture -ne called it green: no ask, NOASK, exit 0); it is a non-green verdict, an ask: UNANSWERED, exit 10.
$r = Run-Case 'w18a-verdict-shy' 2495 (Feedback 2495 ('merge-when-ci-green' + [char]0xAD)) @()
CheckE17 'w18a sol r3 S1 class (RED): a verdict "merge-when-ci-green<U+00AD>" is an ask, never the green verdict: UNANSWERED pr=2495, no NOASK, exit 10 (pkg-r3: NOASK, exit 0)' ((Has $r '^UNANSWERED pr=2495 ') -and -not (Has $r '^NOASK pr=2495 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# w18b: a seam comment whose login is "layibabalola<NUL>" is not the owner (culture -ieq said it was: its ACK answered the ask, ANSWERED, exit 0): UNANSWERED, exit 10.
$r = Run-Case 'w18b-login-nul' 2496 (Feedback 2496 'not-merge-ready') @((Comment 2496001 '2026-10-15T09:00:00Z' 'ACK: plan is the parity fix in r2, ETA 2026-10-16' ('layibabalola' + [char]0)))
CheckE17 'w18b sol r3 S1 class (RED): an ACK from the seam login "layibabalola<NUL>" is not the owner''s: UNANSWERED pr=2496, no ANSWERED, exit 10 (pkg-r3: ANSWERED, exit 0)' ((Has $r '^UNANSWERED pr=2496 ') -and -not (Has $r '^ANSWERED pr=2496 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# w18c: a -GhDataDir view.json state "CLOSED\u0000" is not CLOSED (culture -notin said it was: the verdict alone is no ask on a closed PR, NOASK state=CLOSED, exit 0): UNKNOWN
# pr-state-unrecognised with the state echoed as [A-Za-z0-9_-] only (CLOSED?), exit 20.
$w18cDir = Join-Path $WorkRoot 'w18c-ghdata-state'; $w18cBus = Join-Path $w18cDir 'bus'; $w18cGd = Join-Path $w18cDir 'gh'
New-Item -ItemType Directory -Path (Join-Path $w18cBus 'cos-feedback\mlv-app'), $w18cGd -Force | Out-Null
& git -C $w18cBus init -q -b master 2>&1 | Out-Null
[IO.File]::WriteAllText((Join-Path $w18cBus 'cos-feedback\mlv-app\pr-2497.md'), (Feedback 2497 'not-merge-ready' "Review body.`n"), $utf8)
& git -C $w18cBus add cos-feedback 2>&1 | Out-Null
& git -C $w18cBus -c user.name=t -c user.email=t@example.invalid commit -q -m 'w18c fixture' 2>&1 | Out-Null
[IO.File]::WriteAllText((Join-Path $w18cDir 'list.json'), '[{"number":2497,"state":"OPEN"}]', $utf8)
[IO.File]::WriteAllText((Join-Path $w18cGd '2497.view.json'), '{"state":"CLOSED\u0000"}', $utf8)
[IO.File]::WriteAllText((Join-Path $w18cGd '2497.api.json'), '[[]]', $utf8)
$w18cLines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $w18cBus -Ref master -OutFile (Join-Path $w18cDir 'out.md') -Repo $repo -PrStateFile (Join-Path $w18cDir 'list.json') -GhDataDir $w18cGd 2>&1
$r = @{ exit = $LASTEXITCODE; lines = @($w18cLines | ForEach-Object { "$_" }); text = (@($w18cLines) -join "`n") }
CheckE17 'w18c sol r3 S1 class (RED): a -GhDataDir state "CLOSED\u0000" is UNKNOWN pr=2497 reason=pr-state-unrecognised state=CLOSED?, no NOASK, exit 20 (pkg-r3: NOASK state=CLOSED, exit 0)' ((Has $r '^UNKNOWN pr=2497 reason=pr-state-unrecognised state=CLOSED\?$') -and -not (Has $r '^NOASK pr=2497 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w18d: a seam reviews.json holding one NUL is not blank (culture -ne '' called it blank and skipped the strict check): the reviews are unreadable, UNKNOWN, exit 20, never ANSWERED.
$r = Run-CaseR 'w18d-reviews-nul' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan is the parity fix in r2, ETA 2026-10-16')) ([string][char]0)
CheckE17 'w18d sol r3 S1 class: a seam reviews.json of one NUL is unreadable: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# COS-SCAN-GQL-RESPONSE-SCHEMA-1 r5 (key sol r4 blocker + its defect-class sweep): a null, non-object or wrongly typed element of a reviews / comments array makes that source blind
# (UNKNOWN comments-unparsable, exit 20), never empty. pkg-r4 skipped a null element and [string] coerced an array field.
# w19a: sol r4's input verbatim: w18d's bus record, OPEN state and owner ACK comment 2498001 at 09:00Z, reviews.json text [null], no OutFile (pkg-r4: ANSWERED pr=2498 by=2498001, exit 0).
$w19aDir = Join-Path $WorkRoot 'w19a-reviews-null'
New-Item -ItemType Directory -Path $w19aDir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $w19aDir 'pr-2498.md'), (Feedback 2498 'not-merge-ready'), $utf8)
[IO.File]::WriteAllText((Join-Path $w19aDir '2498.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $w19aDir '2498.comments.json'), (ConvertTo-Json -InputObject @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan is the parity fix in r2, ETA 2026-10-16')) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $w19aDir '2498.reviews.json'), '[null]', $utf8)
#   was (r5..r7): $w19aLines = & pwsh -NoProfile -NonInteractive -File $Script -FixtureDir $w19aDir -Repo $repo 2>&1
# r8 (key fable r7 B1 / sol r7 blocker 1): with no -OutFile the scan wrote its DEFAULT, the hub's live digest (.claude-state\heartbeat), with this fixture's result. The view goes into
# this case's own folder under -WorkRoot (a path, not '': an empty native argument is dropped under Legacy argument passing). The rows are decided before the write, so the row is unchanged.
$w19aLines = & pwsh -NoProfile -NonInteractive -File $Script -FixtureDir $w19aDir -OutFile (Join-Path $w19aDir 'out.md') -Repo $repo 2>&1
$r = @{ exit = $LASTEXITCODE; lines = @($w19aLines | ForEach-Object { "$_" }); text = (@($w19aLines) -join "`n") }
CheckE17 'w19a sol r4 blocker (RED): a seam reviews.json [null] is unreadable: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (pkg-r4: ANSWERED by=2498001, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w19b: a null BESIDE a real (non-asking, outsider) review: still blind (pkg-r4 dropped the null and kept the rest: ANSWERED, exit 0)
$r = Run-CaseR 'w19b-reviews-null-beside-row' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) '[{"id":91,"user":{"login":"someone-else"},"state":"COMMENTED","submitted_at":"2026-10-15T08:30:00Z","body":"looks fine"},null]'
CheckE17 'w19b sol r4 blocker class (RED): a reviews array holding a null beside a real row is blind: UNKNOWN pr=2498 reason=comments-unparsable, exit 20 (pkg-r4: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w19c: a review whose state is the ARRAY ["PENDING"] was [string] coerced to PENDING and skipped, hiding an owner ask made after the ACK (pkg-r4: ANSWERED, exit 0)
$r = Run-CaseR 'w19c-review-state-array' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) '[{"id":92,"user":{"login":"layibabalola"},"state":["PENDING"],"submitted_at":"2026-10-15T10:00:00Z","body":"ACK required: new blocker in this review"}]'
CheckE17 'w19c sol r4 blocker class (RED): a review state ["PENDING"] (an array) is unreadable, not a pending review: UNKNOWN pr=2498 reason=comments-unparsable, exit 20 (pkg-r4: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w19d: a seam comments.json holding the owner ACK and a null: the comments source is blind (pkg-r4 dropped the null: ANSWERED, exit 0)
$w19dDir = Join-Path $WorkRoot 'w19d-comments-null'
New-Item -ItemType Directory -Path $w19dDir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $w19dDir 'pr-2498.md'), (Feedback 2498 'not-merge-ready'), $utf8)
[IO.File]::WriteAllText((Join-Path $w19dDir '2498.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $w19dDir '2498.comments.json'), '[{"id":2498001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":"ACK: plan"},null]', $utf8)
[IO.File]::WriteAllText((Join-Path $w19dDir '2498.reviews.json'), '[]', $utf8)
$r = Run-Scan -Dir $w19dDir -Name 'w19d-comments-null'
CheckE17 'w19d sol r4 blocker class (RED, NormalizeComments sibling): a comments array holding a null is blind: UNKNOWN pr=2498 reason=comments-unparsable, exit 20 (pkg-r4: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w19e: an owner comment whose body is the ARRAY ["ACK: plan"] was [string] coerced into an answer (pkg-r4: ANSWERED by=2498001, exit 0)
$w19eDir = Join-Path $WorkRoot 'w19e-comment-body-array'
New-Item -ItemType Directory -Path $w19eDir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $w19eDir 'pr-2498.md'), (Feedback 2498 'not-merge-ready'), $utf8)
[IO.File]::WriteAllText((Join-Path $w19eDir '2498.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $w19eDir '2498.comments.json'), '[{"id":2498001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":["ACK: plan"]}]', $utf8)
[IO.File]::WriteAllText((Join-Path $w19eDir '2498.reviews.json'), '[]', $utf8)
$r = Run-Scan -Dir $w19eDir -Name 'w19e-comment-body-array'
CheckE17 'w19e sol r4 blocker class (RED): a comment body ["ACK: plan"] (an array) answers nothing: UNKNOWN pr=2498 reason=comments-unparsable, exit 20 (pkg-r4: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w19f: an owner ask comment whose user is the ARRAY [{"login":"layibabalola"}] read as a non-owner row, so the ask after the ACK was hidden (pkg-r4: ANSWERED, exit 0)
$w19fDir = Join-Path $WorkRoot 'w19f-comment-user-array'
New-Item -ItemType Directory -Path $w19fDir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $w19fDir 'pr-2498.md'), (Feedback 2498 'not-merge-ready'), $utf8)
[IO.File]::WriteAllText((Join-Path $w19fDir '2498.state.txt'), 'OPEN', $utf8)
[IO.File]::WriteAllText((Join-Path $w19fDir '2498.comments.json'), '[{"id":2498001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":"ACK: plan"},{"id":2498002,"user":[{"login":"layibabalola"}],"created_at":"2026-10-15T10:00:00Z","body":"ACK required: a new blocker"}]', $utf8)
[IO.File]::WriteAllText((Join-Path $w19fDir '2498.reviews.json'), '[]', $utf8)
$r = Run-Scan -Dir $w19fDir -Name 'w19f-comment-user-array'
CheckE17 'w19f sol r4 blocker class (RED): a comment user [{"login":..}] (an array) is unreadable, not an outsider: UNKNOWN pr=2498 reason=comments-unparsable, exit 20 (pkg-r4: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w19g: adversary ab08b2b5 A2 (folded): a -GhDataDir view.json state ["CLOSED"] (an array) was coerced to CLOSED, so the verdict alone was no ask: NOASK state=CLOSED, exit 0
$w19gDir = Join-Path $WorkRoot 'w19g-ghdata-state-array'; $w19gBus = Join-Path $w19gDir 'bus'; $w19gGd = Join-Path $w19gDir 'gh'
New-Item -ItemType Directory -Path (Join-Path $w19gBus 'cos-feedback\mlv-app'), $w19gGd -Force | Out-Null
& git -C $w19gBus init -q -b master 2>&1 | Out-Null
[IO.File]::WriteAllText((Join-Path $w19gBus 'cos-feedback\mlv-app\pr-2499.md'), (Feedback 2499 'not-merge-ready' "Review body.`n"), $utf8)
& git -C $w19gBus add cos-feedback 2>&1 | Out-Null
& git -C $w19gBus -c user.name=t -c user.email=t@example.invalid commit -q -m 'w19g fixture' 2>&1 | Out-Null
[IO.File]::WriteAllText((Join-Path $w19gDir 'list.json'), '[{"number":2499,"state":"OPEN"}]', $utf8)
[IO.File]::WriteAllText((Join-Path $w19gGd '2499.view.json'), '{"state":["CLOSED"]}', $utf8)
[IO.File]::WriteAllText((Join-Path $w19gGd '2499.api.json'), '[[]]', $utf8)
$w19gLines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $w19gBus -Ref master -OutFile (Join-Path $w19gDir 'out.md') -Repo $repo -PrStateFile (Join-Path $w19gDir 'list.json') -GhDataDir $w19gGd 2>&1
$r = @{ exit = $LASTEXITCODE; lines = @($w19gLines | ForEach-Object { "$_" }); text = (@($w19gLines) -join "`n") }
CheckE17 'w19g adversary ab08b2b5 A2 (RED, folded): a -GhDataDir state ["CLOSED"] (an array) is UNKNOWN pr=2499 reason=gh-json-unparsable, no NOASK, exit 20 (pkg-r4: NOASK state=CLOSED, exit 0)' ((Has $r '^UNKNOWN pr=2499 reason=gh-json-unparsable') -and -not (Has $r '^NOASK pr=2499 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w19h (guard): a well-formed reviews array with an outsider review and an owner comment holding an ISO time as its whole body still reads (no false blind): ANSWERED
$r = Run-CaseR 'w19h-guard-well-formed' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan'), (Comment 2498003 '2026-10-15T08:00:00Z' '2026-10-15T08:00:00Z')) '[{"id":93,"user":{"login":"someone-else"},"state":"COMMENTED","submitted_at":"2026-10-15T10:00:00Z","body":"ok"},{"id":94,"user":null,"state":"COMMENTED","submitted_at":"2026-10-15T10:01:00Z","body":"ghost"}]'
CheckE17 'w19h guard: well-formed rows (an outsider review, a ghost review with user null, a body that is only an ISO time) still read: ANSWERED pr=2498 by=2498001, exit 0' ((Has $r '^ANSWERED pr=2498 by=2498001 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-GQL-RESPONSE-SCHEMA-1 r6 (adversary pass 20a2d9ce on the r5 head: A1 A2 blockers, A3 A4 majors; A6 A7 A10 same class). RED rows fail on the r5 bytes (scan 349c1b22),
# each with the adversary's own input; guard rows (w20p, w20q) hold on both. A5 (an Exec timing race) is not executable here and is carried to its own card.
function Run-W20Fix([string]$Name, [int]$Pr, [string]$Fb, [string]$State, [string]$CommentsJson, [string]$ReviewsJson, [hashtable]$More = @{}) {
    $wd = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $wd -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $wd "pr-$Pr.md"), $Fb, $utf8)
    [IO.File]::WriteAllText((Join-Path $wd "$Pr.state.txt"), $State, $utf8)
    [IO.File]::WriteAllText((Join-Path $wd "$Pr.comments.json"), $CommentsJson, $utf8)
    [IO.File]::WriteAllText((Join-Path $wd "$Pr.reviews.json"), $ReviewsJson, $utf8)
    foreach ($mk in $More.Keys) { [IO.File]::WriteAllText((Join-Path $wd $mk), [string]$More[$mk], $utf8) }
    return Run-Scan -Dir $wd -Name $Name
}
function Run-W20View([string]$Name, [string]$ViewJson) {
    $vd = Join-Path $WorkRoot $Name; $vBus = Join-Path $vd 'bus'; $vGd = Join-Path $vd 'gh'
    New-Item -ItemType Directory -Path (Join-Path $vBus 'cos-feedback\mlv-app'), $vGd -Force | Out-Null
    & git -C $vBus init -q -b master 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $vBus 'cos-feedback\mlv-app\pr-2499.md'), (Feedback 2499 'not-merge-ready' "Review body.`n"), $utf8)
    & git -C $vBus add cos-feedback 2>&1 | Out-Null
    & git -C $vBus -c user.name=t -c user.email=t@example.invalid commit -q -m 'w20 fixture' 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $vd 'list.json'), '[{"number":2499,"state":"OPEN"}]', $utf8)
    [IO.File]::WriteAllText((Join-Path $vGd '2499.view.json'), $ViewJson, $utf8)
    [IO.File]::WriteAllText((Join-Path $vGd '2499.api.json'), '[[]]', $utf8)
    $vLines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $vBus -Ref master -OutFile (Join-Path $vd 'out.md') -Repo $repo -PrStateFile (Join-Path $vd 'list.json') -GhDataDir $vGd 2>&1
    return @{ exit = $LASTEXITCODE; lines = @($vLines | ForEach-Object { "$_" }); text = (@($vLines) -join "`n") }
}
# w20a..w20e (A1, blocker): w19g with each view.json root the adversary named. r5 read every one as a plain CLOSED: NOASK pr=2499 state=CLOSED, exit 0.
$w20View = [ordered]@{
    'w20a an array root holding a null and the object' = '[null,{"state":"CLOSED"}]'
    'w20b an array root of the one object'             = '[{"state":"CLOSED"}]'
    'w20c a duplicate name (the last one wins)'         = '{"state":"OPEN","state":"CLOSED"}'
    'w20d a case-variant name STATE'                    = '{"STATE":"CLOSED"}'
    'w20e a trailing comma'                             = '{"state":"CLOSED",}'
    'w20e2 a second member beside state'                = '{"state":"CLOSED","closed":true}'
}
$w20i = 0
foreach ($wk in $w20View.Keys) {
    $w20i++
    $r = Run-W20View "w20-view-$w20i" ([string]$w20View[$wk])
    CheckE17 "$wk (adversary 20a2d9ce A1, RED): a -GhDataDir view.json that is not one object with one string state is UNKNOWN pr=2499 reason=gh-json-unparsable, no NOASK, exit 20 (r5: NOASK state=CLOSED, exit 0)" ((Has $r '^UNKNOWN pr=2499 reason=gh-json-unparsable') -and -not (Has $r '^NOASK pr=2499 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w20f (A2, blocker): the adversary's input verbatim. A REST review row whose state is PENDING but which carries submitted_at is contradictory; r5 skipped it as pending: ANSWERED by=2498001, exit 0
$r = Run-CaseR 'w20f-pending-with-submitted' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan is the parity fix in r2, ETA 2026-10-16')) '[{"id":92,"user":{"login":"layibabalola"},"state":"PENDING","submitted_at":"2026-10-15T10:00:00Z","body":"ACK required: a new review blocker"}]'
CheckE17 'w20f adversary 20a2d9ce A2 (RED): a REST review state PENDING with submitted_at is unreadable, never skipped: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r5: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w20g (A2 sibling): the same row with created_at in place of submitted_at, as a flattened inline review comment (a page array). r5: ANSWERED, exit 0
$r = Run-CaseR 'w20g-pending-with-created-inline' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) '[[{"id":96,"user":{"login":"layibabalola"},"state":"PENDING","created_at":"2026-10-15T10:00:00Z","body":"ACK required: a new inline blocker"}]]'
CheckE17 'w20g adversary 20a2d9ce A2 sibling (RED): a flattened inline row state PENDING with created_at is unreadable: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r5: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w20h (A3, major): the adversary's input. Fixture state CLOSED, comments [null], reviews [], verdict not-merge-ready, body "Review body.": r5 took the NOASK shortcut before the bad-row check
$r = Run-W20Fix 'w20h-closed-comments-null' 2498 (Feedback 2498 'not-merge-ready' "Review body.`n") 'CLOSED' '[null]' '[]'
CheckE17 'w20h adversary 20a2d9ce A3 (RED): fixture state CLOSED with comments [null] is UNKNOWN pr=2498 reason=comments-unparsable, no NOASK, exit 20 (r5: NOASK state=CLOSED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^NOASK pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w20i (A3 sibling :1439): the same with the green verdict merge-when-ci-green (no ask candidate at all)
$r = Run-W20Fix 'w20i-closed-green-comments-null' 2498 (Feedback 2498 'merge-when-ci-green' "Review body.`n") 'CLOSED' '[null]' '[]'
CheckE17 'w20i adversary 20a2d9ce A3 sibling (RED): a green verdict, state CLOSED, comments [null] is UNKNOWN pr=2498 reason=comments-unparsable, no NOASK, exit 20 (r5: NOASK state=CLOSED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^NOASK pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w20i2 (A1 sibling :1429, A8 direct-reader half): a fixture comments.json whose root is the bare owner-ACK OBJECT (not an array) was wrapped as one row: ANSWERED, exit 0
$r = Run-W20Fix 'w20i2-comments-bare-object' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' '{"id":2498001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":"ACK: plan"}' '[]'
CheckE17 'w20i2 adversary 20a2d9ce A1 sibling (RED): a fixture comments.json with an object root is UNKNOWN pr=2498 reason=fixture-comments-unparsable, no ANSWERED, exit 20 (r5: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=fixture-comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w20j (A4, major, a false blind): the adversary's input. A GraphQL-shaped reviews seam whose outsider review body is only an ISO time is readable: r5 parsed the body to [datetime] and refused it
$w20jRv = '{"data":{"repository":{"pullRequest":{"reviews":{"pageInfo":{"hasNextPage":false},"nodes":[{"databaseId":93,"author":{"login":"someone-else"},"state":"COMMENTED","submittedAt":"2026-10-15T10:00:00Z","lastEditedAt":null,"body":"2026-10-15T08:00:00Z"}]}}}}}'
$r = Run-CaseR 'w20j-gql-seam-iso-body' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) $w20jRv
CheckE17 'w20j adversary 20a2d9ce A4 (RED, false blind): a GraphQL-shaped reviews seam with an ISO-time-only body still reads: ANSWERED pr=2498 by=2498001, exit 0 (r5: UNKNOWN comments-unparsable, exit 20)' ((Has $r '^ANSWERED pr=2498 by=2498001 ') -and -not (Has $r '^UNKNOWN pr=2498 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# w20k / w20k2 (A6, same class): an owner ask comment whose updated_at is a lone NUL (or U+200B) was read as "never edited" (culture -ne ''), so the 09:00 ACK answered it: ANSWERED, exit 0
foreach ($w20kc in @(@('w20k', '\u0000', 'a lone NUL'), @('w20k2', ('\' + 'u200b'), 'a lone U+200B'))) {
    $w20kTxt = '[{"id":2498001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":"ACK: plan"},{"id":2498002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:30:00Z","updated_at":"' + $w20kc[1] + '","body":"ACK required: check the new blocker"}]'
    $r = Run-W20Fix "$($w20kc[0])-updated-at-blank-lookalike" 2498 (Feedback 2498 'not-merge-ready') 'OPEN' $w20kTxt '[]'
    CheckE17 "$($w20kc[0]) adversary 20a2d9ce A6 (RED): an updated_at of $($w20kc[2]) is an unreadable time, not absent: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r5: ANSWERED, exit 0)" ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w20l (A7, minor): A6's fixture with "UpdatedAt":"2026-10-15T08:31:00Z" (a case variant of a name the parser reads) was resolved as updatedAt: ANSWERED, exit 0
$r = Run-W20Fix 'w20l-updatedat-case-variant' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' '[{"id":2498001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":"ACK: plan"},{"id":2498002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:30:00Z","UpdatedAt":"2026-10-15T08:31:00Z","body":"ACK required: check the new blocker"}]' '[]'
CheckE17 'w20l adversary 20a2d9ce A7 (RED): a case-variant "UpdatedAt" makes the seam unreadable: UNKNOWN pr=2498 reason=fixture-comments-unparsable, no ANSWERED, exit 20 (r5: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=fixture-comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w20m / w20m2 (A10, same class): open-prs.json [null] / [1.5] became PR 0 / PR 2 (an invented PR read as "no ask"): the list is unreadable, UNKNOWN pr=- reason=open-prs-unparsable, exit 20
foreach ($w20mc in @(@('w20m', '[null]', '0'), @('w20m2', '[1.5]', '2'))) {
    $r = Run-W20Fix "$($w20mc[0])-open-prs-malformed" 2501 (Feedback 2501 'merge-when-ci-green') 'OPEN' '[]' '[]' @{ 'open-prs.json' = $w20mc[1]; "$($w20mc[2]).comments.json" = '[]' }
    CheckE17 "$($w20mc[0]) adversary 20a2d9ce A10 (RED): open-prs.json $($w20mc[1]) is UNKNOWN pr=- reason=open-prs-unparsable, exit 20 (r5: read as PR $($w20mc[2]), exit 0)" ((Has $r '^UNKNOWN pr=- reason=open-prs-unparsable') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w20m3 (adversary pass 8 e6be9c09 A1, blocker, on the r6 A10 fix): the adversary's input. open-prs.json [{"number":2501,"number":2502}] kept the LAST name (PR 2502), so thread-only PR 2501
# with an owner-side ask was never read (no row, exit 0). Strict JSON first: UNKNOWN pr=- reason=open-prs-unparsable, exit 20. (Bus PR 2500 is green with no ask, so the list is the only reader.)
$r = Run-W20Fix 'w20m3-open-prs-duplicate-number' 2500 (Feedback 2500 'merge-when-ci-green') 'OPEN' '[]' '[]' @{ 'open-prs.json' = '[{"number":2501,"number":2502}]'; '2501.comments.json' = (ConvertTo-Json -InputObject @((Comment 2501001 '2026-10-15T09:00:00Z' "## CoS ask`n`nACK required on G3.`n" 'grok-bot')) -Depth 6); '2502.comments.json' = '[]' }
CheckE17 'w20m3 adversary e6be9c09 A1 (RED): open-prs.json with a duplicate "number" is UNKNOWN pr=- reason=open-prs-unparsable, no NOASK / no silent skip of PR 2501, exit 20 (e6be9c09: PR 2502 read, 2501 skipped)' ((Has $r '^UNKNOWN pr=- reason=open-prs-unparsable') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w20p (guard): a REST review row PENDING with NO time (as GitHub returns an unsubmitted review) is still skipped, so its body asks nothing: ANSWERED by=2498001, exit 0
$r = Run-CaseR 'w20p-guard-pending-untimed' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) '[{"id":97,"user":{"login":"layibabalola"},"state":"PENDING","submitted_at":null,"body":"ACK required: draft, not posted"}]'
CheckE17 'w20p guard: a PENDING review with submitted_at null is still skipped as unsubmitted: ANSWERED pr=2498 by=2498001, exit 0' ((Has $r '^ANSWERED pr=2498 by=2498001 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# w20q (guard): a well-formed -GhDataDir view.json with JSON blanks round the one member still reads (no false blind); with comments [[]] the verdict ask is UNANSWERED, exit 10
$r = Run-W20View 'w20q-guard-view-blanks' " { `"state`" : `"OPEN`" } `r`n"
CheckE17 'w20q guard: a view.json of one string state with JSON blanks reads OPEN: UNANSWERED pr=2499, no UNKNOWN pr=2499, exit 10' ((Has $r '^UNANSWERED pr=2499 ') -and -not (Has $r '^UNKNOWN pr=2499 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-GQL-RESPONSE-SCHEMA-1 r7 (keys on pkg-r6b 5e284a99: sol S1 / S2, fable B1 / B2 blockers; fable and opus hardening folded). RED rows fail on the r6 bytes (scan d4a0e72d),
# each with the key's own input; guard rows (w21g, w21g2) hold on both.
function Run-W21Gd([string]$Name, [int]$Pr, [string]$ViewJson, [string]$ApiJson, [string]$ReviewsJson) {
    $gdd = Join-Path $WorkRoot $Name; $gBus = Join-Path $gdd 'bus'; $gGd = Join-Path $gdd 'gh'
    New-Item -ItemType Directory -Path (Join-Path $gBus 'cos-feedback\mlv-app'), $gGd -Force | Out-Null
    & git -C $gBus init -q -b master 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $gBus "cos-feedback\mlv-app\pr-$Pr.md"), (Feedback $Pr 'not-merge-ready' "Review body.`n"), $utf8)
    & git -C $gBus add cos-feedback 2>&1 | Out-Null
    & git -C $gBus -c user.name=t -c user.email=t@example.invalid commit -q -m 'w21 fixture' 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $gdd 'list.json'), ('[{"number":' + $Pr + ',"state":"OPEN"}]'), $utf8)
    [IO.File]::WriteAllText((Join-Path $gGd "$Pr.view.json"), $ViewJson, $utf8)
    [IO.File]::WriteAllText((Join-Path $gGd "$Pr.api.json"), $ApiJson, $utf8)
    if ($null -ne $ReviewsJson) { [IO.File]::WriteAllText((Join-Path $gGd "$Pr.reviews.json"), $ReviewsJson, $utf8) }
    #   was (r7): # sol S1's input says "Disable OutFile": no -OutFile, as w19a
    #   was (r7): $gLines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $gBus -Ref master -Repo $repo -PrStateFile (Join-Path $gdd 'list.json') -GhDataDir $gGd 2>&1
    # r8 (key sol r7 blocker 1 / fable r7 B1): omitting -OutFile did NOT disable it; the scan wrote its default, the hub's live digest, with this fixture's result (w21g2 last: exit 10,
    # one synthetic UNANSWERED row). The view now goes into this case's own folder under -WorkRoot; w22a below fails on any scan run in this suite that has no -OutFile.
    $gLines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $gBus -Ref master -OutFile (Join-Path $gdd 'out.md') -Repo $repo -PrStateFile (Join-Path $gdd 'list.json') -GhDataDir $gGd 2>&1
    return @{ exit = $LASTEXITCODE; lines = @($gLines | ForEach-Object { "$_" }); text = (@($gLines) -join "`n") }
}
$w21Ack = '{"id":2498001,"user":{"login":"layibabalola"},"created_at":"2026-10-15T09:00:00Z","body":"ACK: plan"}'
# w21a (key sol r6 S1, blocker): sol's input verbatim. A -GhDataDir api.json that is the bare owner-ACK OBJECT (not an array of pages) was read as one comment row: ANSWERED by=2498001, exit 0
$r = Run-W21Gd 'w21a-api-bare-object' 2498 '{"state":"OPEN"}' $w21Ack '[]'
CheckE17 'w21a key sol r6 S1 (RED): a -GhDataDir api.json whose root is a bare comment object is UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r6: ANSWERED by=2498001, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w21a2 (S1 sibling, the A8 page half): the same object as one PAGE beside an empty page, [[],{..}]: every page must be an array (r6 took the object page as a row: ANSWERED, exit 0)
$r = Run-W21Gd 'w21a2-api-object-page' 2498 '{"state":"OPEN"}' ('[[],' + $w21Ack + ']') '[]'
CheckE17 'w21a2 key sol r6 S1 sibling (RED): an api.json page that is an object, not an array, is UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r6: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w21b (key sol r6 S2, blocker): sol's input verbatim. A later owner comment whose body is null was read as '' (no ask), so the 09:00Z ACK settled the scan: ANSWERED, exit 0
$r = Run-W20Fix 'w21b-comment-body-null' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T10:00:00Z","body":null}]') '[]'
CheckE17 'w21b key sol r6 S2 (RED): a comment row whose body is null is unreadable: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r6: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w21b2 (S2 sibling): the same row with no body member at all
$r = Run-W20Fix 'w21b2-comment-body-missing' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T10:00:00Z"}]') '[]'
CheckE17 'w21b2 key sol r6 S2 sibling (RED): a comment row with no body member is unreadable: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r6: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w21c (key fable r6 B1, blocker): fable's input. w19a's fixture with reviews.json = null (4 bytes): read as "no reviews": ANSWERED by=2498001, exit 0
$r = Run-CaseR 'w21c-reviews-root-null' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan is the parity fix in r2, ETA 2026-10-16')) 'null'
CheckE17 'w21c key fable r6 B1 (RED): a seam reviews.json whose root is null is unreadable: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r6: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w21c2 / w21c3 (B1 twins named by fable): an empty and a whitespace-only reviews.json are failed reads, never "no reviews"
foreach ($w21cc in @(@('w21c2', '', 'empty'), @('w21c3', " `r`n ", 'whitespace-only'))) {
    $r = Run-CaseR "$($w21cc[0])-reviews-blank" 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) $w21cc[1]
    CheckE17 "$($w21cc[0]) key fable r6 B1 twin: an $($w21cc[2]) seam reviews.json is unreadable: UNKNOWN pr=2498, no ANSWERED, exit 20" ((Has $r '^UNKNOWN pr=2498 ') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w21d / w21d2 / w21d3 (key fable r6 B2, blocker; opus r6 hardening 1): a -GhDataDir view.json state that is not EXACTLY OPEN / CLOSED / MERGED was trimmed and upper-cased into CLOSED: NOASK state=CLOSED, exit 0
$w21View = [ordered]@{
    'w21d CLO<U+017F>ED (ToUpperInvariant folds U+017F to S)' = ('{"state":"CLO' + '\' + 'u017fED"}')
    'w21d2 a leading LF (Trim removed it)'                     = '{"state":"\nCLOSED"}'
    'w21d3 lower-case closed (ToUpperInvariant)'               = '{"state":"closed"}'
}
$w21vi = 0
foreach ($wk in $w21View.Keys) {
    $w21vi++
    $r = Run-W20View "w21d-view-$w21vi" ([string]$w21View[$wk])
    CheckE17 "$wk (key fable r6 B2, RED): a view.json state that is not exactly an enum value is UNKNOWN pr=2499 reason=pr-state-unrecognised, no NOASK, exit 20 (r6: NOASK state=CLOSED, exit 0)" ((Has $r '^UNKNOWN pr=2499 reason=pr-state-unrecognised') -and -not (Has $r '^NOASK pr=2499 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w21e / w21e2 (key fable r6 hardening, folded): a later owner ask whose user is {} (or has login null) was read as an outsider and hidden behind the 09:00Z ACK: ANSWERED, exit 0
foreach ($w21ec in @(@('w21e', '{}'), @('w21e2', '{"login":null}'))) {
    $r = Run-W20Fix "$($w21ec[0])-comment-user-no-login" 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":' + $w21ec[1] + ',"created_at":"2026-10-15T10:00:00Z","body":"ACK required: a new blocker"}]') '[]'
    CheckE17 "$($w21ec[0]) key fable r6 hardening (RED): a comment user $($w21ec[1]) has no readable login: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r6: ANSWERED, exit 0)" ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w21f (key opus r6 hardening 2, folded): an owner ask created 08:30Z with "updated_at":null beside "updatedAt":"10:00Z" read as never edited, so the 09:00Z ACK answered it: ANSWERED, exit 0
$r = Run-W20Fix 'w21f-updated-both-spellings' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:30:00Z","updated_at":null,"updatedAt":"2026-10-15T10:00:00Z","body":"ACK required: check the new blocker"}]') '[]'
CheckE17 'w21f key opus r6 hardening 2 (RED): a row carrying updated_at AND updatedAt is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r6: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w21g (guard): the live ghost shape still reads: an outsider row with login '' (GqlLogin of a null author) beside the owner ACK, as a live-shaped -GhDataDir [[..]] page: ANSWERED, exit 0
$r = Run-W21Gd 'w21g-guard-ghost-login-empty' 2498 '{"state":"OPEN"}' ('[[' + $w21Ack + ',{"id":2498003,"user":{"login":""},"created_at":"2026-10-15T09:30:00Z","body":"looks fine"}]]') '[]'
CheckE17 'w21g guard: a live-shaped [[..]] api.json with a ghost row (login empty) still reads: ANSWERED pr=2498 by=2498001, exit 0' ((Has $r '^ANSWERED pr=2498 by=2498001 ') -and -not (Has $r '^UNKNOWN pr=2498 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# w21g2 (guard): a live-shaped reviews text "[]" and an empty page list [] (a PR with no comments) still read as none: the verdict ask is UNANSWERED, exit 10
$r = Run-W21Gd 'w21g2-guard-empty-lists' 2498 '{"state":"OPEN"}' '[]' '[]'
CheckE17 'w21g2 guard: api.json [] and reviews.json [] read as no comments / no reviews: UNANSWERED pr=2498, no UNKNOWN pr=2498, exit 10' ((Has $r '^UNANSWERED pr=2498 ') -and -not (Has $r '^UNKNOWN pr=2498 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-GQL-RESPONSE-SCHEMA-1 r8 (keys on pkg-r7 3ffc3689: sol blockers 1 / 2, fable B1; fable hardening 1 / 2 folded; DEFECT CLASS sweep rows). RED rows fail on the r7 bytes
# (scan f295e2ab; w22a's RED is its function run on the r7 suite 68a8815e by red-k1-probe.ps1, since a row reads its own suite); guard rows (w22a2, w22g, w22g2) hold on both.
# w22a (key sol r7 blocker 1 / fable r7 B1): every scan run in THIS suite passes -OutFile, read from the suite's own source with the parser (a `pwsh ... -File $Script` command, or the
# one -Command string that starts "& '$($Script"), so no run can fall back to the scan's default view, the hub's live digest. It also fails if no scan run is found (never vacuous) or
# if a string in the suite names the live digest.
function Get-SuiteScanRuns([string]$Path) {
    $sTok = $null; $sErr = $null
    $sAst = [Management.Automation.Language.Parser]::ParseFile($Path, [ref]$sTok, [ref]$sErr)
    $sRuns = 0; $sMiss = [Collections.Generic.List[string]]::new(); $sLive = [Collections.Generic.List[string]]::new()
    foreach ($ca in $sAst.FindAll({ param($a) $a -is [Management.Automation.Language.CommandAst] }, $true)) {
        $els = $ca.CommandElements
        #   was (r8 before adversary pass 10): if ($els.Count -lt 1 -or -not [string]::Equals($els[0].Extent.Text, 'pwsh', [StringComparison]::OrdinalIgnoreCase)) { continue }
        # r8 (adversary pass 10 cd93c177 A2, minor): the command NAME is not the test (`& pwsh.exe ...`, a full path or powershell ran the scan unseen). A command is a scan run when
        # it passes -File / -f (or -File:<x>) naming $Script / $ScriptPath, or when it CALLS $Script / $ScriptPath directly (in process, the same default -OutFile).
        if ($els.Count -lt 1) { continue }
        $scanVar = '^\$(Script|ScriptPath)$'
        $isScan = ($els[0].Extent.Text -imatch $scanVar); $hasOut = $false
        for ($i = 1; $i -lt $els.Count; $i++) {
            if ($els[$i] -isnot [Management.Automation.Language.CommandParameterAst]) { continue }
            if (($els[$i].ParameterName -ieq 'File' -or $els[$i].ParameterName -ieq 'f') -and ((($i + 1) -lt $els.Count -and $null -eq $els[$i].Argument -and $els[$i + 1].Extent.Text -imatch $scanVar) -or ($null -ne $els[$i].Argument -and $els[$i].Argument.Extent.Text -imatch $scanVar))) { $isScan = $true }
            if ($els[$i].ParameterName -ieq 'OutFile') { $hasOut = $true }
        }
        if ($isScan) { $sRuns++; if (-not $hasOut) { $sMiss.Add("line $($ca.Extent.StartLineNumber)") } }
    }
    foreach ($sa in $sAst.FindAll({ param($a) $a -is [Management.Automation.Language.ExpandableStringExpressionAst] -or $a -is [Management.Automation.Language.StringConstantExpressionAst] }, $true)) {
        $sv = [string]$sa.Value
        # the -Command call string is double-quoted (it expands $Script); this function's own single-quoted prefix literal is a constant and is not a scan run
        if ($sa -is [Management.Automation.Language.ExpandableStringExpressionAst] -and $sv.StartsWith('& ''$($Script', [StringComparison]::Ordinal)) { $sRuns++; if (-not $sv.Contains(' -OutFile ')) { $sMiss.Add("line $($sa.Extent.StartLineNumber) (-Command)") } }
        if ($sv -match 'heartbeat[\\/]+cos-open-asks\.md') { $sLive.Add("line $($sa.Extent.StartLineNumber)") }
    }
    return @{ runs = $sRuns; missing = @($sMiss); live = @($sLive); parseErrors = @($sErr).Count }
}
$w22a = Get-SuiteScanRuns $PSCommandPath
CheckE17 "w22a key sol r7 blocker 1 / fable r7 B1: every scan run in this suite passes -OutFile (runs=$($w22a.runs)), no string names the live digest, the suite parses (r7: lines 2737 and 2886 had no -OutFile)" (($w22a.parseErrors -eq 0) -and ($w22a.runs -ge 15) -and (@($w22a.missing).Count -eq 0) -and (@($w22a.live).Count -eq 0)) "runs=$($w22a.runs) missing=[$(@($w22a.missing) -join ', ')] live=[$(@($w22a.live) -join ', ')] parseErrors=$($w22a.parseErrors)"
# w22a2 (guard, the same fix seen at run time): the scan runs that had no -OutFile (w19a and Run-W21Gd's w21g2) wrote their view into their own case folder under -WorkRoot
CheckE17 'w22a2 guard: w19a and w21g2 wrote their view into their own case folder under -WorkRoot (out.md present)' ((Test-Path -LiteralPath (Join-Path $w19aDir 'out.md') -PathType Leaf) -and (Test-Path -LiteralPath (Join-Path (Join-Path $WorkRoot 'w21g2-guard-empty-lists') 'out.md') -PathType Leaf)) "w19a=$(Test-Path -LiteralPath (Join-Path $w19aDir 'out.md')) w21g2=$(Test-Path -LiteralPath (Join-Path (Join-Path $WorkRoot 'w21g2-guard-empty-lists') 'out.md'))"
# w22a3 (adversary pass 10 cd93c177 A2, minor; meta): the guard itself, on a synthetic suite under -WorkRoot holding three scan runs with no -OutFile written the ways the first
# guard missed (`& pwsh.exe ... -File $Script`, a direct `& $Script ...`, `-File:$ScriptPath`) and one control run that passes -OutFile: runs=4, missing=3 (r8 before pass 10: runs=0)
$w22a3File = Join-Path $WorkRoot 'w22a3-synthetic-suite.ps1'
[IO.File]::WriteAllText($w22a3File, ('$x = & pwsh.exe -NoProfile -File $Script -FixtureDir $d -Repo $repo 2>&1' + "`n" + '$y = & $Script -FixtureDir $d -Repo $repo' + "`n" + '$z = & powershell -NoProfile -File:$ScriptPath -FixtureDir $d' + "`n" + '$k = & pwsh.exe -NoProfile -File $Script -FixtureDir $d -OutFile $o -Repo $repo' + "`n"), $utf8)
$w22a3 = Get-SuiteScanRuns $w22a3File
CheckE17 "w22a3 adversary pass 10 A2 (meta): the -OutFile guard sees scan runs by -File / a direct call, whatever the command name: synthetic suite runs=4 missing=3 (got runs=$($w22a3.runs) missing=$(@($w22a3.missing).Count))" (($w22a3.parseErrors -eq 0) -and ($w22a3.runs -eq 4) -and (@($w22a3.missing).Count -eq 3)) "runs=$($w22a3.runs) missing=[$(@($w22a3.missing) -join ', ')] parseErrors=$($w22a3.parseErrors)"
# w22b (key sol r7 blocker 2): sol's input verbatim. w21g's OPEN PR 2498 -GhDataDir page with the 09:00Z owner ACK 2498001, its second row replaced by one carrying user someone-else AND
# author layibabalola (an owner ask at 10:00Z); reviews.json []. r7 took user.login (an outsider), so the ACK answered: ANSWERED pr=2498 by=2498001, unknown=0, exit 0.
$r = Run-W21Gd 'w22b-api-user-author-disagree' 2498 '{"state":"OPEN"}' ('[[' + $w21Ack + ',{"id":2498002,"user":{"login":"someone-else"},"author":{"login":"layibabalola"},"created_at":"2026-10-15T10:00:00Z","body":"ACK required: check the new blocker"}]]') '[]'
CheckE17 'w22b key sol r7 blocker 2 (RED): a comment row with user someone-else AND author layibabalola is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r7: ANSWERED by=2498001, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w22b2 (fable r7 hardening 1, the same shape): fable's input, as a -FixtureDir comments.json
$r = Run-W20Fix 'w22b2-fixture-user-author-disagree' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":{"login":"someone-else"},"author":{"login":"layibabalola"},"created_at":"2026-10-15T10:00:00Z","body":"ACK required: a new blocker"}]') '[]'
CheckE17 'w22b2 fable r7 hardening 1 (RED): a fixture comment row with user someone-else AND author layibabalola is unreadable: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r7: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w22b3 (sweep sibling): a ghost-shaped user {"login":""} beside author layibabalola: r7 read login '' (an outsider) and hid the ask: ANSWERED, exit 0
$r = Run-W20Fix 'w22b3-ghost-user-owner-author' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":{"login":""},"author":{"login":"layibabalola"},"created_at":"2026-10-15T10:00:00Z","body":"ACK required: a new blocker"}]') '[]'
CheckE17 'w22b3 sweep (RED): user {"login":""} beside author layibabalola is two author members: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r7: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w22c (fable r7 hardening 2, folded): fable's input. A later row with NO user and NO author member read as an outsider: ANSWERED, exit 0
$r = Run-W20Fix 'w22c-no-author-member' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"created_at":"2026-10-15T10:00:00Z","body":"ACK required: a new blocker"}]') '[]'
CheckE17 'w22c fable r7 hardening 2 (RED): a comment row with neither user nor author is unreadable: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r7: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w22d / w22d2 (DEFECT CLASS sweep: two names for one time in a REVIEW row): an owner review ask dated by created_at 08:00Z beside submitted_at 10:00Z, or by submitted_at 08:00Z beside
# submittedAt 10:00Z, read as made before the 09:00Z ACK: ANSWERED, exit 0
foreach ($w22dc in @(@('w22d', '"created_at":"2026-10-15T08:00:00Z","submitted_at":"2026-10-15T10:00:00Z"', 'created_at beside submitted_at'), @('w22d2', '"submitted_at":"2026-10-15T08:00:00Z","submittedAt":"2026-10-15T10:00:00Z"', 'submitted_at beside submittedAt'))) {
    $r = Run-CaseR "$($w22dc[0])-review-two-times" 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) ('[{"id":95,"user":{"login":"layibabalola"},"state":"COMMENTED",' + $w22dc[1] + ',"body":"ACK required: a new review blocker"}]')
    CheckE17 "$($w22dc[0]) sweep (RED): a review row with $($w22dc[2]) is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r7: ANSWERED, exit 0)" ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w22d3 / w22d4 (adversary pass 10 cd93c177 A1, major): the adversary's input. submittedAt 10:00Z (camel case) beside created_at 08:00Z, and beside createdAt 08:00Z: the first r8
# check saw only the snake-case submitted_at, so created_at / createdAt dated the ask at 08:00Z and the 09:00Z ACK answered it: ANSWERED, exit 0
foreach ($w22dc in @(@('w22d3', '"submittedAt":"2026-10-15T10:00:00Z","created_at":"2026-10-15T08:00:00Z"', 'submittedAt beside created_at'), @('w22d4', '"submittedAt":"2026-10-15T10:00:00Z","createdAt":"2026-10-15T08:00:00Z"', 'submittedAt beside createdAt'))) {
    $r = Run-CaseR "$($w22dc[0])-review-two-times-camel" 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) ('[{"id":95,"user":{"login":"layibabalola"},"state":"COMMENTED",' + $w22dc[1] + ',"body":"ACK required: new blocker"}]')
    CheckE17 "$($w22dc[0]) adversary pass 10 A1 (RED): a review row with $($w22dc[2]) is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r7 and cd93c177: ANSWERED, exit 0)" ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
}
# w22e (DEFECT CLASS sweep: two names for one comment number): the h1a header shape (asks: .../pull/2498#issuecomment-6229932661, reviewed 05:10Z) with the owner ask row carrying
# id 6229932661 AND databaseId 6229932999 (05:02:57Z) and an owner ACK at 05:05:46Z. r7 matched the header by id, moved the ask to 05:02:57Z and the ACK answered it: ANSWERED, exit 0
$r = Run-Case 'w22e-id-databaseid-disagree' 2498 (FeedbackAsks 2498 '2026-10-17T05:10:00Z' "$prUrl/2498#issuecomment-6229932661") @(([ordered]@{ id = 6229932661; databaseId = 6229932999; user = [ordered]@{ login = 'layibabalola' }; created_at = '2026-10-17T05:02:57Z'; body = $cosAsk }), (Comment 6229961676 '2026-10-17T05:05:46Z' 'ACK: plan, the fix lands next round')) 'OPEN'
CheckE17 'w22e sweep (RED): a comment row carrying id AND databaseId is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (r7: ANSWERED by=6229961676, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w22g (guard): one author member still reads: a gh-pr-view row (author only, createdAt) owner ACK beside an outsider's author-only ask: ANSWERED by=2498001, exit 0
$r = Run-W20Fix 'w22g-guard-author-only' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' '[{"id":2498001,"author":{"login":"layibabalola"},"createdAt":"2026-10-15T09:00:00Z","body":"ACK: plan"},{"id":2498004,"author":{"login":"someone-else"},"createdAt":"2026-10-15T10:00:00Z","body":"ACK required: outsider"}]' '[]'
CheckE17 'w22g guard: author-only rows (gh pr view shape) still read: ANSWERED pr=2498 by=2498001, no UNKNOWN pr=2498, exit 0' ((Has $r '^ANSWERED pr=2498 by=2498001 ') -and -not (Has $r '^UNKNOWN pr=2498 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# w22g2 (guard): a REST ghost comment (user null, one member) beside the owner ACK, and an outsider review dated by submitted_at only, still read: ANSWERED by=2498001, exit 0
$r = Run-CaseR 'w22g2-guard-ghost-user-null' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan'), ([ordered]@{ id = 2498003; user = $null; created_at = '2026-10-15T09:30:00Z'; body = 'ghost' })) '[{"id":96,"user":{"login":"someone-else"},"state":"COMMENTED","submitted_at":"2026-10-15T10:00:00Z","body":"fine"}]'
CheckE17 'w22g2 guard: a ghost comment with user null and a submitted_at-only outsider review still read: ANSWERED pr=2498 by=2498001, no UNKNOWN pr=2498, exit 0' ((Has $r '^ANSWERED pr=2498 by=2498001 ') -and -not (Has $r '^UNKNOWN pr=2498 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# ---- COS-SCAN-GQL-RESPONSE-SCHEMA-1 r9 (key sol r8 blocker on pkg-r8b b7a9ae1c): an edit time EARLIER than the creation (or submission) time is contradictory metadata and makes the row
# bad (UNKNOWN comments-unparsable, exit 20). RED rows fail on the pkg-r8b scan 34128a40 (which kept created as updated, bad=false); guard rows (w23g, w23g2) hold on both.
$w23Ask = '{"id":2498002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:00:00Z","updated_at":"2026-10-15T07:00:00Z","body":"ACK required: check the new blocker"}'
# w23a (key sol r8 blocker): sol's input verbatim. pr-2498.md reviewed_utc 08:12Z, verdict not-merge-ready, body "Review body."; state OPEN; reviews []; no open-prs.json; the 09:00Z owner
# ACK 2498001 and an owner ask created 08:00Z with updated_at 07:00Z. pkg-r8b dated the ask 08:00Z, so the ACK answered it: ANSWERED pr=2498 by=2498001, unknown=0, exit 0.
$r = Run-W20Fix 'w23a-comment-edit-before-create' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',' + $w23Ask + ']') '[]'
CheckE17 'w23a key sol r8 blocker (RED): a comment row whose updated_at (07:00Z) predates its created_at (08:00Z) is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (pkg-r8b: ANSWERED by=2498001, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w23a2 (sweep: the camel-case spelling of the same pair, createdAt / updatedAt)
$r = Run-W20Fix 'w23a2-comment-edit-before-create-camel' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":{"login":"layibabalola"},"createdAt":"2026-10-15T08:00:00Z","updatedAt":"2026-10-15T07:00:00Z","body":"ACK required: check the new blocker"}]') '[]'
CheckE17 'w23a2 sweep (RED): a comment row whose updatedAt predates its createdAt is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (pkg-r8b: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w23a3 (sweep: the same row as a live-shaped -GhDataDir [[..]] page, the REST reader)
$r = Run-W21Gd 'w23a3-api-edit-before-create' 2498 '{"state":"OPEN"}' ('[[' + $w21Ack + ',' + $w23Ask + ']]') '[]'
CheckE17 'w23a3 sweep (RED): a -GhDataDir page row whose updated_at predates its created_at is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (pkg-r8b: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w23b (sweep: a REVIEW row, Normalize-ReviewRows copies submitted_at to created_at): an owner review ask submitted 08:00Z with updated_at 07:00Z was dated 08:00Z: ANSWERED, exit 0
$r = Run-CaseR 'w23b-review-edit-before-submit' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) '[{"id":95,"user":{"login":"layibabalola"},"state":"COMMENTED","submitted_at":"2026-10-15T08:00:00Z","updated_at":"2026-10-15T07:00:00Z","body":"ACK required: a new review blocker"}]'
CheckE17 'w23b sweep (RED): a review row whose updated_at predates its submitted_at is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (pkg-r8b: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w23b2 (sweep: a review THREAD comment row in the reviews text, created_at 08:00Z with updated_at 07:00Z)
$r = Run-CaseR 'w23b2-review-comment-edit-before-create' 2498 (Feedback 2498 'not-merge-ready') @((Comment 2498001 '2026-10-15T09:00:00Z' 'ACK: plan')) '[{"id":97,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:00:00Z","updated_at":"2026-10-15T07:00:00Z","body":"ACK required: a new thread blocker"}]'
CheckE17 'w23b2 sweep (RED): a review comment row whose updated_at predates its created_at is contradictory: UNKNOWN pr=2498 reason=comments-unparsable, no ANSWERED, exit 20 (pkg-r8b: ANSWERED, exit 0)' ((Has $r '^UNKNOWN pr=2498 reason=comments-unparsable') -and -not (Has $r '^ANSWERED pr=2498 ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
# w23g (guard): an unedited REST row carries updated_at EQUAL to created_at; it stays readable: the 08:00Z ask is answered by the 09:00Z ACK: ANSWERED by=2498001, no UNKNOWN, exit 0
$r = Run-W20Fix 'w23g-guard-updated-equals-created' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:00:00Z","updated_at":"2026-10-15T08:00:00Z","body":"ACK required: check the new blocker"}]') '[]'
CheckE17 'w23g guard: updated_at equal to created_at is an unedited row, still readable: ANSWERED pr=2498 by=2498001, no UNKNOWN pr=2498, exit 0' ((Has $r '^ANSWERED pr=2498 by=2498001 ') -and -not (Has $r '^UNKNOWN pr=2498 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# w23g2 (guard): the same instant written in another offset (updated_at 10:00:00+02:00 = created_at 08:00:00Z) is equal, not earlier: the compare is by instant, never by text: ANSWERED, exit 0
$r = Run-W20Fix 'w23g2-guard-updated-equal-other-offset' 2498 (Feedback 2498 'not-merge-ready') 'OPEN' ('[' + $w21Ack + ',{"id":2498002,"user":{"login":"layibabalola"},"created_at":"2026-10-15T08:00:00Z","updated_at":"2026-10-15T10:00:00+02:00","body":"ACK required: check the new blocker"}]') '[]'
CheckE17 'w23g2 guard: updated_at 10:00:00+02:00 is the same instant as created_at 08:00:00Z: ANSWERED pr=2498 by=2498001, no UNKNOWN pr=2498, exit 0' ((Has $r '^ANSWERED pr=2498 by=2498001 ') -and -not (Has $r '^UNKNOWN pr=2498 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
# w23p (FIX-ROUND-CLASS-SWEEP-1 item 4, differential against an exact integer oracle): NormalizeComments (loaded with ToUtc and Test-CommentRowShape from the scan) on generated rows. Each row
# is built from two integer tick counts (created, updated) written as ISO text in a random offset (Z, +02:00, -05:30, +14:00) and spelling (snake / camel), and read the two ways the
# scan reads seam rows (default date parsing, and -DateKind String). The deltas cover the edges (1 day, 1 h, 61 s, 1 s, 1 ms, one 100 ns tick, 0, and their opposites) and random spans.
# Oracle (integer ticks only, no date parser): bad <=> updated < created; otherwise created = c and updated = max(c, u). Fixed seed; dates stay in October (no DST edge).
$w23Need = @('ToUtc', 'Test-CommentRowShape', 'NormalizeComments')
$w23Fns = @($pAst.FindAll({ param($x) $x -is [Management.Automation.Language.FunctionDefinitionAst] -and $w23Need -contains $x.Name }, $true))
$w23Mod = if ($w23Fns.Count -eq 3) { New-Module -ScriptBlock ([scriptblock]::Create("`$inv = [Globalization.CultureInfo]::InvariantCulture`n" + ((@($w23Fns | ForEach-Object { $_.Extent.Text })) -join "`n") + "`nExport-ModuleMember -Function *")) } else { $null }
$w23Inv = [Globalization.CultureInfo]::InvariantCulture
$w23Rng = [Random]::new(20261205); $w23Edge = [long[]]@(864000000000, 36000000000, 610000000, 10000000, 10000, 1, 0, -1, -10000, -10000000, -610000000, -36000000000, -864000000000)
$w23Offs = @($null, [timespan]::FromHours(2), [timespan]::FromMinutes(-330), [timespan]::FromHours(14))
$w23Base = [datetimeoffset]::new(2026, 10, 15, 8, 0, 0, [timespan]::Zero).UtcTicks
function Format-W23Time([long]$Ticks, $Off) { $d = [datetimeoffset]::new($Ticks, [timespan]::Zero); if ($null -eq $Off) { return $d.UtcDateTime.ToString("yyyy-MM-dd'T'HH:mm:ss.fffffff'Z'", $w23Inv) }; return $d.ToOffset($Off).ToString("yyyy-MM-dd'T'HH:mm:ss.fffffffzzz", $w23Inv) }
$w23N = 0; $w23NBad = 0; $w23NEq = 0; $w23NGood = 0; $w23Fail = ''
if ($null -ne $w23Mod) {
    foreach ($case in 1..900) {
        $cT = $w23Base + [long]($w23Rng.Next(-43200, 43200)) * 10000000 + [long]$w23Rng.Next(0, 10000000)
        $dT = if ($w23Rng.Next(2) -eq 0) { $w23Edge[$w23Rng.Next($w23Edge.Count)] } else { [long]($w23Rng.Next(-7200000, 7200000)) * 10000 + [long]$w23Rng.Next(-9999, 10000) }
        $uT = $cT + $dT
        $camel = ($w23Rng.Next(2) -eq 0); $cN = if ($camel) { 'createdAt' } else { 'created_at' }; $uN = if ($camel) { 'updatedAt' } else { 'updated_at' }
        $txt = '[{"id":' + (3000000 + $case) + ',"user":{"login":"layibabalola"},"' + $cN + '":"' + (Format-W23Time $cT $w23Offs[$w23Rng.Next($w23Offs.Count)]) + '","' + $uN + '":"' + (Format-W23Time $uT $w23Offs[$w23Rng.Next($w23Offs.Count)]) + '","body":"x"}]'
        $rows = if ($w23Rng.Next(2) -eq 0) { ConvertFrom-Json -InputObject $txt -NoEnumerate } else { ConvertFrom-Json -InputObject $txt -NoEnumerate -DateKind String }
        $got = (& $w23Mod { param($x) NormalizeComments $x } $rows)[0]
        $wantBad = ($uT -lt $cT); $w23N++
        if ($wantBad) { $w23NBad++ } elseif ($uT -eq $cT) { $w23NEq++ } else { $w23NGood++ }
        $ok = if ($wantBad) { [bool]$got.bad } else { (-not $got.bad) -and $null -ne $got.created -and $null -ne $got.updated -and $got.created.UtcTicks -eq $cT -and $got.updated.UtcTicks -eq [Math]::Max($cT, $uT) }
        if (-not $ok) { $w23Fail = "case=$case delta_ticks=$dT want_bad=$wantBad got_bad=$($got.bad) created=$(if ($got.created) { $got.created.UtcTicks }) updated=$(if ($got.updated) { $got.updated.UtcTicks }) row=$txt"; break }
    }
}
CheckE17 "w23p differential (RED; seed 20261205, 900 rows, 4 offsets, 2 spellings, 2 parse routes) against the integer-tick oracle 'bad <=> updated < created, else updated = max': NormalizeComments agrees on every row (n=$w23N bad=$w23NBad equal=$w23NEq later=$w23NGood)" ($null -ne $w23Mod -and $w23N -eq 900 -and $w23NBad -gt 100 -and $w23NEq -gt 10 -and $w23NGood -gt 100 -and $w23Fail -eq '') "n=$w23N bad=$w23NBad equal=$w23NEq later=$w23NGood $w23Fail"
# w13 (B2) by source: in Exec the stopwatch starts BEFORE the timer is armed, and the timer is armed only for what is left of the budget by that stopwatch, so the stopwatch is the earliest clock
# and every late check refuses an answer once it reads the deadline, whatever a late timer callback has done (pkg-r2-3: the timer armed first, the stopwatch after it). Not executable here:
# the input needs the scan thread descheduled between the two and the timer callback delayed past the deadline.
$zSrc5 = [IO.File]::ReadAllText($Script); $zEx5 = if ($zSrc5.IndexOf('function Exec(') -ge 0) { $zSrc5.Substring($zSrc5.IndexOf('function Exec('), [Math]::Min(18000, $zSrc5.Length - $zSrc5.IndexOf('function Exec('))) } else { '' }
$zSw5 = $zEx5.IndexOf('$deadline = [Diagnostics.Stopwatch]::StartNew()'); $zCts5 = $zEx5.IndexOf('$cts = [Threading.CancellationTokenSource]::new(')
$zLate5 = [regex]::Matches($zEx5, [regex]::Escape('if ($cts.IsCancellationRequested -or $deadline.ElapsedMilliseconds -ge [long]$TimeoutSec * 1000) {')).Count
CheckE17 'w13 sol r2 B2 by source (RED): Exec starts the stopwatch before it arms the timer, arms the timer for the budget the stopwatch leaves, and every late check reads the stopwatch (pkg-r2-3: timer first)' (($zSw5 -ge 0) -and ($zCts5 -gt $zSw5) -and $zEx5.Contains('[long]$TimeoutSec * 1000 - $deadline.ElapsedMilliseconds') -and ($zLate5 -eq 3)) "stopwatch=$zSw5 timer=$zCts5 late=$zLate5"
# x4b (B4, meta): the x4 judge refuses a call that timed out in the EXIT wait (a child that never started a descendant: ping -n 6, -TimeoutSec 2, err "TIMEOUT 2s"), with or without a
# record, and accepts only the post-exit pipe-wait branch. pkg-r2-3's x4 accepted any TIMEOUT with an empty census (red-x4.ps1 runs that code on this input).
$x4bOk = $false; $x4bT = 'no module'
if ($null -ne $n5Mod) {
    $x4bRes = & $n5Mod { Exec 'ping.exe' @('-n', '6', '127.0.0.1') 2 $null -RawUtf8 }
    $x4bPipe = [pscustomobject]@{ ok = $false; out = ''; err = 'TIMEOUT 2s (output pipe still open after exit)' }
    $x4bOk = (([string]$x4bRes.err -ceq 'TIMEOUT 2s') -and -not (& $x4Judge $x4bRes 2 $false $false) -and -not (& $x4Judge $x4bRes 2 $true $true) -and (& $x4Judge $x4bPipe 2 $true $true) -and -not (& $x4Judge $x4bPipe 2 $false $true) -and -not (& $x4Judge $x4bPipe 2 $true $false))
    $x4bT = "err=$($x4bRes.err)"
}
CheckE17 'x4b sol r2 B4 (meta): the x4 judge refuses an exit-wait TIMEOUT (no descendant) and a pipe-wait TIMEOUT without a record or with the descendant alive' $x4bOk $x4bT
# x4c (B3, meta): the x4 reap never stops a process it did not record: a process this row starts itself (ping, ~30 s) survives a reap whose record names its pid with another start time
# (pid reuse) and a reap with no record; the probe sees it alive. This row then stops it through the object it started. pkg-r2-3's x4 stopped any ping whose command line matched
# (red-x4.ps1 runs that code against a second suite's ping).
$x4cOk = $false; $x4cT = ''
try {
    $x4cP = Start-Process -FilePath 'ping.exe' -ArgumentList @('-n', '30', '127.0.0.1') -PassThru -WindowStyle Hidden -ErrorAction Stop
    $x4cTk = $x4cP.StartTime.ToUniversalTime().Ticks
    $x4cA = & $x4Reap $true $x4cP.Id ($x4cTk + 1); $x4cB = & $x4Reap $false $x4cP.Id $x4cTk
    $x4cAlive = & $x4Alive $x4cP.Id $x4cTk
    $x4cOk = ($x4cA -eq 0) -and ($x4cB -eq 0) -and $x4cAlive; $x4cT = "reap_other_start=$x4cA reap_no_record=$x4cB alive=$x4cAlive"
    Stop-Process -InputObject $x4cP -Force -ErrorAction SilentlyContinue
} catch { $x4cT = "start-failed $($_.Exception.Message)" }
CheckE17 'x4c sol r2 B3 (meta): the x4 reap stops only the recorded pid with the recorded start time; a process it did not record survives' $x4cOk $x4cT
Write-Output "E1_ROWS total=$e1Total failed=$e1Fail"
Write-Output "E2_ROWS total=$e2Total failed=$e2Fail"
Write-Output "E3_ROWS total=$e3Total failed=$e3Fail"
Write-Output "E4_ROWS total=$e4Total failed=$e4Fail"
Write-Output "E5_ROWS total=$e5Total failed=$e5Fail"
Write-Output "E6_ROWS total=$e6Total failed=$e6Fail"
Write-Output "E7_ROWS total=$e7Total failed=$e7Fail"
Write-Output "E8_ROWS total=$e8Total failed=$e8Fail"
Write-Output "E9_ROWS total=$e9Total failed=$e9Fail"
Write-Output "E10_ROWS total=$e10Total failed=$e10Fail"
Write-Output "E11_ROWS total=$e11Total failed=$e11Fail"
Write-Output "E12_ROWS total=$e12Total failed=$e12Fail"
Write-Output "E13_ROWS total=$e13Total failed=$e13Fail"
Write-Output "E14_ROWS total=$e14Total failed=$e14Fail"
Write-Output "E15_ROWS total=$e15Total failed=$e15Fail"
Write-Output "E16_ROWS total=$e16Total failed=$e16Fail"
Write-Output "E17_ROWS total=$e17Total failed=$e17Fail"

# 20. Advisory agents: pr-<N>.md and pr-<N>-<agent>.md map to the same PR and keep separate source attribution.
$agentAsk = "Reply ACK: <plan or ETA>.`n"
$agentIgnored = @('README.md', 'pr-abc.md', 'pr-601-.md', 'pr-604-Grok.md', 'pr-601-grok_x.md', 'pr-abc-grok.md', 'pr-601-grok.md.bak', 'pr-601-grok.txt')
$agentFiles = @{
    'pr-601.md' = (Feedback 601 'not-merge-ready' $agentAsk)
    'pr-601-grok.md' = (Feedback 601 'not-merge-ready' $agentAsk '2026-10-15T10:00:00Z')
    'pr-601-muse.md' = (Feedback 601 'not-merge-ready' $agentAsk '2026-10-15T11:00:00Z')
    'pr-602-other-agent2.md' = (Feedback 602 'merge-when-ci-green' "Looks good.`n")
    'pr-603-grok.md' = (Feedback 999 'not-merge-ready' $agentAsk)
    '601.state.txt' = 'OPEN'
    '601.comments.json' = '[]'
}
foreach ($name in $agentIgnored) { $agentFiles[$name] = (Feedback 777 'not-merge-ready' $agentAsk) }
$r = Run-Dir 'agents-open' $agentFiles
Check 'agents: original pr-601.md row is unchanged' (Has $r '^UNANSWERED pr=601 head=01234567 ask_utc=2026-10-15T08:12:00Z deadline=2026-10-16T08:12:00Z verdict=not-merge-ready ask_src=header$') $r.text
Check 'agents: grok file maps to PR 601 and names grok and its source' (Has $r '^UNANSWERED pr=601 .* agent=grok source=pr-601-grok\.md ask_src=header$') $r.text
Check 'agents: muse file maps to PR 601 and names muse and its source' (Has $r '^UNANSWERED pr=601 .* agent=muse source=pr-601-muse\.md ask_src=header$') $r.text
Check 'agents: another agent with hyphen and digits is read' (Has $r '^NOASK pr=602 verdict=merge-when-ci-green agent=other-agent2 source=pr-602-other-agent2\.md$') $r.text
Check 'agents: mismatched header on a suffixed file is UNKNOWN with its source' (Has $r '^UNKNOWN pr=603 reason=header-pr-mismatch header_pr=999 agent=grok source=pr-603-grok\.md$') $r.text
Check 'agents: non-matching filenames are ignored' ((Has $r '^SCAN .* files=5$') -and -not (Has $r 'pr=777')) $r.text
Check 'agents: OutFile keeps agent attribution' (([IO.File]::ReadAllText($r.outFile)) -match '(?m)^UNANSWERED pr=601 .* agent=muse source=pr-601-muse\.md ask_src=header$') $r.text

$agentDir = Join-Path $WorkRoot 'agents-open'
function Set-AgentComments([string]$Dir, [int]$Pr, $Comments) {
    [IO.File]::WriteAllText((Join-Path $Dir "$Pr.comments.json"), (ConvertTo-Json -InputObject @($Comments) -Depth 6), $utf8)
}
# An early ACK, an outside account and a non-ACK comment do not close any ask.
Set-AgentComments $agentDir 601 @((Comment 9800 '2026-10-15T08:00:00Z' 'ACK: too early'), (Comment 9801 '2026-10-15T12:00:00Z' 'ACK: outside' 'someone-else'), (Comment 9802 '2026-10-15T12:01:00Z' 'Pushed a fix'))
$r = Run-Scan -Dir $agentDir -Name 'agents-invalid-close'
Check 'agents: early, non-owner and non-ACK replies leave all three asks open' ((Has $r '^COS_OPEN_ASKS unanswered=3 answered=0 skipped=0 unknown=1$') -and $r.exit -eq 20) $r.text

# Remove the unrelated malformed case so the remaining scans exercise closing logic alone.
Remove-Item -LiteralPath (Join-Path $agentDir 'pr-603-grok.md')
Set-AgentComments $agentDir 601 @((Comment 9803 '2026-10-15T10:30:00Z' 'ACK: plan for Dot and Grok'))
$r = Run-Scan -Dir $agentDir -Name 'agents-partial-close'
Check 'agents: ACK closes earlier Dot and Grok asks' ((Has $r '^ANSWERED pr=601 by=9803 .* ask_src=header$') -and (Has $r '^ANSWERED pr=601 by=9803 .* agent=grok source=pr-601-grok\.md ask_src=header$')) $r.text
Check 'agents: later Muse ask remains open after an earlier ACK' ((Has $r '^UNANSWERED pr=601 .* agent=muse source=pr-601-muse\.md ask_src=header$') -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=2 skipped=0 unknown=0$') -and $r.exit -eq 10) $r.text

Set-AgentComments $agentDir 601 @((Comment 9803 '2026-10-15T10:30:00Z' 'ACK: plan for Dot and Grok'), (Comment 9804 '2026-10-15T11:30:00Z' 'DISTINGUISH: Muse ask concerns another head'))
for ($repeat = 1; $repeat -le 2; $repeat++) {
    $r = Run-Scan -Dir $agentDir -Name "agents-closed-$repeat"
    Check "agents: answered or distinguished asks are not re-flagged (scan $repeat)" ((Has $r '^ANSWERED pr=601 by=9804 .* kind=DISTINGUISH .*agent=muse source=pr-601-muse\.md ask_src=header$') -and -not (Has $r '^UNANSWERED ') -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=3 skipped=0 unknown=0$') -and $r.exit -eq 0) $r.text
}
[IO.File]::WriteAllText((Join-Path $agentDir 'pr-601-grok.md'), (Feedback 601 'merge-when-ci-green' "Resolved.`n"), $utf8)
$r = Run-Scan -Dir $agentDir -Name 'agents-marked-closed'
Check 'agents: suffixed file updated to green with no ask is NOASK' ((Has $r '^NOASK pr=601 verdict=merge-when-ci-green agent=grok source=pr-601-grok\.md$') -and $r.exit -eq 0) $r.text
[IO.File]::WriteAllText((Join-Path $agentDir 'pr-601-grok.md'), (Feedback 601 'not-merge-ready' $agentAsk '2026-10-15T12:30:00Z'), $utf8)
$r = Run-Scan -Dir $agentDir -Name 'agents-reopened'
Check 'agents: a newer suffixed ask reopens only that agent row' ((Has $r '^UNANSWERED pr=601 .* agent=grok source=pr-601-grok\.md ask_src=header$') -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=2 skipped=0 unknown=0$') -and $r.exit -eq 10) $r.text

# Git path: each suffixed file is dated by its own bus commit.
$agentBus = Join-Path $WorkRoot 'agents-bus'
$agentBusDir = [IO.Path]::Combine($agentBus, 'cos-feedback', 'mlv-app')
New-Item -ItemType Directory -Path $agentBusDir -Force | Out-Null
& git -C $agentBus init -q -b master 2>&1 | Out-Null
$agentGh = Join-Path $WorkRoot 'agents-gh'
New-Item -ItemType Directory -Path $agentGh -Force | Out-Null
$agentStates = Join-Path $WorkRoot 'agents-states.json'
[IO.File]::WriteAllText($agentStates, '[{"number":601,"state":"OPEN"},{"number":602,"state":"MERGED"}]', $utf8)
[IO.File]::WriteAllText((Join-Path $agentGh '601.view.json'), '{"state":"OPEN"}', $utf8)
[IO.File]::WriteAllText((Join-Path $agentGh '602.view.json'), '{"state":"MERGED"}', $utf8)
$agentJson = ConvertTo-Json -InputObject @((Comment 9810 '2026-10-15T12:00:00Z' 'ACK: plan')) -Depth 6 -Compress
[IO.File]::WriteAllText((Join-Path $agentGh '601.api.json'), ('[' + $agentJson + ']'), $utf8)
[IO.File]::WriteAllText((Join-Path $agentGh '602.api.json'), ('[' + $agentJson + ']'), $utf8)

function Save-AgentCommit([string]$When) {
    $oldA = $env:GIT_AUTHOR_DATE; $oldC = $env:GIT_COMMITTER_DATE
    try {
        $env:GIT_AUTHOR_DATE = $When; $env:GIT_COMMITTER_DATE = $When
        & git -C $agentBus add -A 2>&1 | Out-Null
        & git -C $agentBus -c user.name=t -c user.email=t@example.invalid commit -q -m 'agent fixture' 2>&1 | Out-Null
    } finally { $env:GIT_AUTHOR_DATE = $oldA; $env:GIT_COMMITTER_DATE = $oldC }
}
function Run-AgentBus {
    $ls = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $agentBus -Ref master -OutFile '' -Repo $repo -OwnerLogin layibabalola -PrStateFile $agentStates -GhDataDir $agentGh -FeedbackPath cos-feedback/mlv-app -RepoAlias layibabalola/MLV-App 2>&1
    return @{ exit = $LASTEXITCODE; lines = @($ls | ForEach-Object { "$_" }); text = (@($ls) -join "`n") }
}
[IO.File]::WriteAllText((Join-Path $agentBusDir 'pr-601.md'), (Feedback 601 'not-merge-ready' $agentAsk), $utf8)
[IO.File]::WriteAllText((Join-Path $agentBusDir 'pr-601-grok.md'), (Feedback 601 'not-merge-ready' $agentAsk), $utf8)
[IO.File]::WriteAllText((Join-Path $agentBusDir 'pr-602-muse.md'), ((Feedback 602 'not-merge-ready' $agentAsk) -replace '(?m)^reviewed_utc: .*\r?\n', ''), $utf8)
foreach ($name in $agentIgnored) { [IO.File]::WriteAllText((Join-Path $agentBusDir $name), (Feedback 777 'not-merge-ready' $agentAsk), $utf8) }
Save-AgentCommit '2026-10-15T10:00:00Z'
$r = Run-AgentBus
Check 'agents git: Dot, Grok and Muse files are read and answered asks stay closed' ((Has $r '^ANSWERED pr=601 by=9810 .* ask_src=bus-commit-latest$') -and (Has $r '^ANSWERED pr=601 by=9810 .* agent=grok source=cos-feedback/mlv-app/pr-601-grok\.md ask_src=bus-commit-latest$') -and (Has $r '^ANSWERED pr=602 by=9810 .* state=MERGED agent=muse source=cos-feedback/mlv-app/pr-602-muse\.md ask_src=bus-commit$') -and (Has $r '^COS_OPEN_ASKS unanswered=0 answered=3 skipped=0 unknown=0$') -and $r.exit -eq 0) $r.text
Check 'agents git: non-matching filenames are ignored' ((Has $r '^SCAN .* files=3$') -and -not (Has $r 'pr=777')) $r.text

[IO.File]::WriteAllText((Join-Path $agentBusDir 'pr-601-grok.md'), (Feedback 601 'not-merge-ready' ($agentAsk + "Follow-up question.`n")), $utf8)
Save-AgentCommit '2026-10-15T13:00:00Z'
$r = Run-AgentBus
Check 'agents git: changing only the Grok file reopens only Grok' ((Has $r '^UNANSWERED pr=601 .* ask_utc=2026-10-15T13:00:00Z .* agent=grok source=cos-feedback/mlv-app/pr-601-grok\.md ask_src=bus-commit-latest$') -and (Has $r '^COS_OPEN_ASKS unanswered=1 answered=2 skipped=0 unknown=0$') -and $r.exit -eq 10) $r.text
[IO.File]::WriteAllText((Join-Path $agentGh '601.api.json'), ('[' + (ConvertTo-Json -InputObject @((Comment 9811 '2026-10-15T14:00:00Z' 'ACK: follow-up plan')) -Depth 6 -Compress) + ']'), $utf8)
$r = Run-AgentBus
Check 'agents git: newer ACK closes the follow-up suffixed ask' ((Has $r '^COS_OPEN_ASKS unanswered=0 answered=3 skipped=0 unknown=0$') -and $r.exit -eq 0) $r.text

# COS-READERS-ALL-ADVISORS-1 r1: one ask, one answer (case 1) and merged PRs with an ask only on the thread (case 2). CheckA1 rows: run with -ScriptPath <the pre-change scanner> for the RED side.
$a1Total = 0; $a1Fail = 0
function CheckA1([string]$Name, [bool]$Ok, [string]$Detail = '') {
    $script:a1Total++
    if ($Ok) { $script:pass++; Write-Output "PASS [A1] $Name" } else { $script:fail++; $script:a1Fail++; Write-Output "FAIL [A1] $Name :: $Detail" }
}
$askA = Comment 8100000001 '2026-11-10T03:00:00Z' "Please ACK or DISTINGUISH: item A.`n"
$askB = Comment 8100000002 '2026-11-10T03:30:00Z' "Please ACK or DISTINGUISH: item B.`n"
$urlA = "https://github.com/$repo/pull/820#issuecomment-8100000001"   # r2: a link counts only for the scanned repository, so the inputs name it
$urlB = "https://github.com/$repo/pull/820#issuecomment-8100000002"
function A1Reply([string]$Body, [string]$At = '2026-11-10T04:00:00Z', [long]$Id = 8100000009, [string]$Login = 'layibabalola') { return (Comment $Id $At $Body $Login) }
function A1Thread([string]$Name, $Comments) { return (Run-Thread $Name @{ 800 = $busGreen800 } @{ 820 = @($Comments) } @(800, 820)) }
function A1Open($R, [string]$AskId) { return ((Has $R "^UNANSWERED pr=820 head=unknown ask_utc=\S+ deadline=\S+ ask_comment=$AskId ask_src=thread$") -and -not (Has $R '^ANSWERED pr=820 ') -and $R.exit -eq 10) }
function A1Done($R, [string]$By = '8100000009') { return ((Has $R "^ANSWERED pr=820 by=$By \S+ author=layibabalola kind=(ACK|DISTINGUISH) ask_src=thread$") -and -not (Has $R '^UNANSWERED ') -and $R.exit -eq 0) }

$r = A1Thread 'a1-link-a' @($askA, $askB, (A1Reply "ACK: fixed, see $urlA`n"))
CheckA1 'two asks, an ACK that links only ask A: ask B stays UNANSWERED' (A1Open $r '8100000002') $r.text
$r = A1Thread 'a1-id-a' @($askA, $askB, (A1Reply "DISTINGUISH: 8100000001 does not apply`n"))
CheckA1 'two asks, a DISTINGUISH that names only ask A by its id: ask B stays UNANSWERED' (A1Open $r '8100000002') $r.text
$r = A1Thread 'a1-link-b' @($askA, $askB, (A1Reply "ACK: see $urlB`n"))
CheckA1 'two asks, an ACK that links only the NEWER ask B: ask A stays UNANSWERED' (A1Open $r '8100000001') $r.text
$r = A1Thread 'a1-both' @($askA, $askB, (A1Reply "ACK: $urlA and $urlB fixed`n"))
CheckA1 'two asks, one reply that names both: ANSWERED' (A1Done $r) $r.text
$r = A1Thread 'a1-nameless-two' @($askA, $askB, (A1Reply "ACK: on it`n"))
CheckA1 'two asks, a reply that names none: nothing is cleared, the newest ask is the row' (A1Open $r '8100000002') $r.text
$r = A1Thread 'a1-nameless-each' @($askA, (A1Reply "ACK: A on it`n" '2026-11-10T03:10:00Z' 8100000008), $askB, (A1Reply "ACK: B on it`n"))
CheckA1 'a nameless reply while exactly one ask is open answers it (twice in turn): ANSWERED' (A1Done $r) $r.text
$r = A1Thread 'a1-named-then-nameless' @($askA, $askB, (A1Reply "ACK: see $urlA`n" '2026-11-10T03:45:00Z' 8100000008), (A1Reply "ACK: the other one too`n"))
CheckA1 'after a reply names ask A, a later nameless reply answers the one ask left open' (A1Done $r) $r.text   # by= is the reply that answered the newest ask
$r = A1Thread 'a1-quoted' @($askA, $askB, (A1Reply "ACK: on it`n> see $urlA`n"))
CheckA1 'a link in a quoted line does not name an ask: two asks stay open' (A1Open $r '8100000002') $r.text
$r = A1Thread 'a1-outsider' @($askA, $askB, (A1Reply "ACK: $urlA $urlB`n" -Login 'outsider'))
CheckA1 'a reply from another account that names both does not count' (A1Open $r '8100000002') $r.text
$r = A1Thread 'a1-single' @($askA, (A1Reply "ACK: on it`n"))
CheckA1 'a one-ask PR keeps its ANSWERED row for a nameless reply' ((Has $r '^ANSWERED pr=820 by=8100000009 2026-11-10T04:00:00Z author=layibabalola kind=ACK ask_src=thread$') -and $r.exit -eq 0) $r.text

# case 1 on a bus PR: two owner comment asks, a bus file with no ask of its own
$busA = Comment 8100000001 '2026-10-15T09:00:00Z' "Reply ACK: <plan or ETA> for item A.`n"
$busB = Comment 8100000002 '2026-10-15T09:30:00Z' "Reply ACK: <plan or ETA> for item B.`n"
$r = Run-Case 'a1-bus-link-a' 830 (Feedback 830 'merge-when-ci-green') @($busA, $busB, (A1Reply "ACK: see issuecomment-8100000001`n" '2026-10-15T10:00:00Z'))
CheckA1 'bus PR, two comment asks, an ACK that names only ask A: UNANSWERED dated by ask B' ((Has $r '^UNANSWERED pr=830 head=01234567 ask_utc=2026-10-15T09:30:00Z .* ask_src=comment$') -and -not (Has $r '^ANSWERED pr=830 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'a1-bus-both' 831 (Feedback 831 'merge-when-ci-green') @($busA, $busB, (A1Reply "ACK: issuecomment-8100000001 and issuecomment-8100000002`n" '2026-10-15T10:00:00Z'))
CheckA1 'bus PR, one reply names both comment asks: ANSWERED' ((Has $r '^ANSWERED pr=831 by=8100000009 .* ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = Run-Case 'a1-bus-single' 832 (Feedback 832 'merge-when-ci-green') @($busA, (A1Reply "ACK: plan`n" '2026-10-15T10:00:00Z'))
CheckA1 'bus PR with one comment ask keeps its ANSWERED row' ((Has $r '^ANSWERED pr=832 by=8100000009 2026-10-15T10:00:00Z author=layibabalola kind=ACK ask_src=comment$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"

# case 2: merged PRs. $Merged = @{ pr = days since the merge }; $Threads = @{ pr = comments }.
function A1Merged([string]$Name, [hashtable]$Threads, [hashtable]$Merged, [string]$RawMerged = '') {
    $dir = Join-Path $WorkRoot $Name
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $dir 'pr-800.md'), $busGreen800, $utf8)
    foreach ($k in $Threads.Keys) { [IO.File]::WriteAllText((Join-Path $dir "$k.comments.json"), (ConvertTo-Json -InputObject @($Threads[$k]) -Depth 6), $utf8) }
    $rows = @($Merged.Keys | ForEach-Object { [ordered]@{ number = $_; mergedAt = [datetime]::UtcNow.AddDays(-$Merged[$_]).ToString('yyyy-MM-ddTHH:mm:ssZ') } })
    $mj = if ($RawMerged) { $RawMerged } else { ConvertTo-Json -InputObject $rows -Depth 4 }
    [IO.File]::WriteAllText((Join-Path $dir 'merged-prs.json'), $mj, $utf8)
    return Run-Scan -Dir $dir -Name $Name
}
$r = A1Merged 'a1-m-ask' @{ 820 = @($askA) } @{ 820 = 2 }
CheckA1 'a PR merged 2 days ago with no bus file and an ask on its thread: UNANSWERED, exit 10' ((A1Open $r '8100000001') -and (Has $r '^SCAN .* files=2$')) "exit=$($r.exit) $($r.text)"
$r = A1Merged 'a1-m-answered' @{ 820 = @($askA, (A1Reply "ACK: fixed in a follow-up`n")) } @{ 820 = 2 }
CheckA1 'the same with an owner reply: ANSWERED' (A1Done $r) $r.text
$r = A1Merged 'a1-m-two' @{ 820 = @($askA, $askB, (A1Reply "ACK: see $urlA`n")) } @{ 820 = 2 }
CheckA1 'a merged PR with two asks and a reply naming one: the other stays UNANSWERED' (A1Open $r '8100000002') $r.text
$r = A1Merged 'a1-m-outsider' @{ 820 = @($askA, (A1Reply "ACK: not mine`n" -Login 'outsider')) } @{ 820 = 2 }
CheckA1 'a merged PR: a reply from another account does not count' (A1Open $r '8100000001') $r.text
$r = A1Merged 'a1-m-old' @{ 820 = @($askA) } @{ 820 = 20 }
CheckA1 'a PR merged 20 days ago is outside the window: no row, exit 0' (-not (Has $r '^\w+ pr=820\b') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = A1Merged 'a1-m-noask' @{ 820 = @((Comment 8100000003 '2026-11-10T03:00:00Z' "Merged. Thanks all.`n"), (Comment 8100000004 '2026-11-10T03:05:00Z' $pubRound)) } @{ 820 = 2 }
CheckA1 'a merged PR with no ask adds no row' (-not (Has $r '^\w+ pr=820\b') -and (Has $r '^SCAN .* files=1$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$r = A1Merged 'a1-m-busfile' @{ 800 = @($askA) } @{ 800 = 2 }
CheckA1 'a merged PR that has a bus file is not read again by the thread pass' (-not (Has $r 'ask_src=thread') -and (Has $r '^SCAN .* files=1$')) $r.text
$r = A1Merged 'a1-m-badlist' @{} @{} '[{"number":820,"mergedAt":"last week"}]'
CheckA1 'an unreadable merged list is UNKNOWN, exit 20, never clean' ((Has $r '^UNKNOWN pr=- reason=merged-list-unreadable entries=-$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = A1Merged 'a1-m-nocomments' @{} @{ 820 = 2 }
CheckA1 'a merged PR whose thread cannot be read is UNKNOWN, exit 20' ((Has $r '^UNKNOWN pr=820 reason=thread-comments-missing$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"

# case 2 live (fake gh, GraphQL): the merge time rides in the one PR-state list call
function A1Live([string]$Name, [string]$FakeDir, [string]$ListJson) {
    $dir = Join-Path $b1Root $Name; $bus3 = Join-Path $dir 'bus'
    New-Item -ItemType Directory -Path (Join-Path $bus3 'cos-feedback\mlv-app') -Force | Out-Null
    & git -C $bus3 init -q -b master 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $bus3 'cos-feedback\mlv-app\pr-850.md'), (Feedback 850 'merge-when-ci-green' "Looks good.`n"), $utf8)
    & git -C $bus3 add cos-feedback 2>&1 | Out-Null
    & git -C $bus3 -c user.name=t -c user.email=t@example.invalid commit -q -m 'a1 fixture' 2>&1 | Out-Null
    $list = Join-Path $dir 'list.json'; [IO.File]::WriteAllText($list, $ListJson, $utf8)
    $env:COS_FAKE_DIR = $FakeDir
    $lines = & pwsh -NoProfile -NonInteractive -File $Script -BusRoot $bus3 -Ref master -OutFile (Join-Path $dir 'out.md') -Repo $repo -PrStateFile $list -GhExe $fakeCmd 2>&1
    $code = $LASTEXITCODE
    $env:COS_FAKE_DIR = ''
    return @{ exit = $code; lines = @($lines | ForEach-Object { "$_" }); text = (@($lines) -join "`n") }
}
$recent = [datetime]::UtcNow.AddDays(-2).ToString('yyyy-MM-ddTHH:mm:ssZ')
$st850 = '{"mergedAt":null,"number":850,"state":"OPEN"}'
$fdA = New-FakeDir 'a1-live'; FakeRate $fdA 5000 5000
FakeStd $fdA 850 @()
FakeStd $fdA 851 @((GN 8100000001 '2026-11-10T03:00:00Z' "Please ACK or DISTINGUISH: item A.`n")) -State 'MERGED'
$r = A1Live 'a1l-merged' $fdA ('[' + $st850 + ',{"mergedAt":"' + $recent + '","number":851,"state":"MERGED"}]')
CheckA1 'live: a recently merged PR with no bus file is read and its ask is UNANSWERED' ((Has $r '^UNANSWERED pr=851 head=unknown ask_utc=2026-11-10T03:00:00Z .* ask_comment=8100000001 ask_src=thread$') -and -not (Has $r '^UNKNOWN ')) "exit=$($r.exit) $($r.text)"
$r = A1Live 'a1l-nulltime' $fdA ('[' + $st850 + ',{"mergedAt":null,"number":851,"state":"MERGED"}]')
CheckA1 'live: a merged entry with no merge time is UNKNOWN, exit 20' ((Has $r '^UNKNOWN pr=- reason=merged-list-unreadable entries=1$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$many = @($st850) + @(1001..5999 | ForEach-Object { '{"mergedAt":null,"number":' + $_ + ',"state":"CLOSED"}' })
$r = A1Live 'a1l-cut' $fdA ('[' + ($many -join ',') + ']')
CheckA1 'live: a PR list at its 5000 limit is UNKNOWN, exit 20' ((Has $r '^UNKNOWN pr=- reason=merged-list-cut entries=5000 limit=5000$') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"

# adversary pass 8709b289 (A1 to A9)
$r = A1Thread 'a1-adv1-foreign-link' @($askA, $askB, (A1Reply "ACK: https://github.com/o/r/pull/999#pullrequestreview-8100000001 and issuecomment-8100000002`n"))
CheckA1 'A1 a review link on another PR does not name the comment ask with the same id' (A1Open $r '8100000001') $r.text
$r = Run-Case 'a1-adv2-review' 833 (Feedback 833 'merge-when-ci-green') @((Comment 8100000002 '2026-10-15T09:30:00Z' "Please ACK or DISTINGUISH: comment B.`n"), (A1Reply "ACK: on it`n" '2026-10-15T10:00:00Z'))
[IO.File]::WriteAllText((Join-Path $WorkRoot 'a1-adv2-review\833.reviews.json'), (ConvertTo-Json -InputObject @([ordered]@{ id = 8100000001; user = [ordered]@{ login = 'layibabalola' }; state = 'COMMENTED'; submitted_at = '2026-10-15T09:00:00Z'; body = "ACK required: review A" }) -Depth 6), $utf8)
[IO.File]::WriteAllText((Join-Path $WorkRoot 'a1-adv2-review\open-prs.json'), '[{"number":833}]', $utf8)
$r = Run-Scan -Dir (Join-Path $WorkRoot 'a1-adv2-review') -Name 'a1-adv2-review'
CheckA1 'A2 a review ask and a comment ask: one nameless reply answers neither' ((Has $r '^UNANSWERED pr=833 ') -and -not (Has $r '^ANSWERED pr=833 ') -and $r.exit -eq 10) "exit=$($r.exit) $($r.text)"
$r = A1Thread 'a1-adv4-by' @($askA, $askB, (A1Reply "DISTINGUISH: issuecomment-8100000001`n" '2026-11-10T03:45:00Z' 8100000008), (A1Reply "ACK: issuecomment-8100000002`n"))
CheckA1 'A4 by= and kind= name the reply that answered the newest ask' ((Has $r '^ANSWERED pr=820 by=8100000009 2026-11-10T04:00:00Z author=layibabalola kind=ACK ask_src=thread$') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$fdE = New-FakeDir 'a1-empty'; FakeRate $fdE 5000 5000; FakeStd $fdE 850 @(); FakeStd $fdE 851 @() -State 'MERGED'
PutFx $fdE 'rest.json' '[]'
$r = A1Live 'a1l-empty' $fdE ('[' + $st850 + ',{"mergedAt":"' + $recent + '","number":851,"state":"MERGED"}]')
CheckA1 'A5 an empty merged thread is cross-checked against REST before it counts as no ask' ((@(Get-Content -LiteralPath (Join-Path $fdE 'calls.log')) -match '^rest .*issues/851/comments').Count -ge 1) "exit=$($r.exit) $($r.text)"
$old = [datetime]::UtcNow.AddDays(-30).ToString('yyyy-MM-ddTHH:mm:ssZ')
$r = A1Live 'a1l-dupkey' $fdA ('[' + $st850 + ',{"mergedAt":"' + $recent + '","mergedAt":"' + $old + '","number":851,"state":"MERGED"}]')
CheckA1 'A6 a repeated mergedAt key is UNKNOWN, exit 20' ((Has $r '^UNKNOWN pr=- reason=merged-list-unreadable ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = A1Live 'a1l-duprow' $fdA ('[' + $st850 + ',{"mergedAt":"' + $recent + '","number":851,"state":"MERGED"},{"mergedAt":"' + $old + '","number":851,"state":"MERGED"}]')
CheckA1 'A6 two merge times for one PR are UNKNOWN, exit 20' ((Has $r '^UNKNOWN pr=- reason=merged-list-unreadable ') -and $r.exit -eq 20) "exit=$($r.exit) $($r.text)"
$r = A1Merged 'a1-m-fenced' @{ 820 = @((Comment 8100000001 '2026-11-10T03:00:00Z' "``````md`n## Grok CoS ask`n```````nRetained as an example only.`n")) } @{ 820 = 2 }
CheckA1 'A8 a fenced example heading on a merged PR is not an ask' (-not (Has $r '^\w+ pr=820\b') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"

# adversary pass 160215bd (A1, A2, A4, A5, A6)
$r = A1Thread 'a1-b1-query-url' @($askA, $askB, (A1Reply "ACK: https://github.com/o/r/pull/999?diff=split#issuecomment-8100000001 and issuecomment-8100000002`n"))
CheckA1 'B-A1 a query string does not hide that the link is on another PR' (A1Open $r '8100000001') $r.text
$r = Run-Case 'a1-b2-inline' 834 (Feedback 834 'merge-when-ci-green') @((Comment 8100000002 '2026-10-15T09:30:00Z' "Reply ACK: <plan or ETA> for B.`n"), (A1Reply "ACK: https://github.com/$repo/pull/834/files#discussion_r8100000001 and issuecomment-8100000002`n" '2026-10-15T10:00:00Z'))
[IO.File]::WriteAllText((Join-Path $WorkRoot 'a1-b2-inline\834.reviews.json'), (ConvertTo-Json -InputObject @([ordered]@{ id = 8100000001; user = [ordered]@{ login = 'layibabalola' }; state = 'COMMENTED'; submitted_at = '2026-10-15T09:00:00Z'; body = "ACK required: inline A" }) -Depth 6), $utf8)
$r = Run-Scan -Dir (Join-Path $WorkRoot 'a1-b2-inline') -Name 'a1-b2-inline'
CheckA1 'B-A2 a discussion_r link names its inline ask' ((Has $r '^ANSWERED pr=834 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$fdA2 = New-FakeDir 'a1-floor'; FakeRate $fdA2 4000 100; FakeStd $fdA2 850 @()
$dirF = Join-Path $b1Root 'a1l-floor'; $busF = Join-Path $dirF 'bus'
New-Item -ItemType Directory -Path (Join-Path $busF 'cos-feedback\mlv-app') -Force | Out-Null
& git -C $busF init -q -b master 2>&1 | Out-Null
foreach ($nm in @('pr-850.md') + @(1..19 | ForEach-Object { "pr-850-advisor$_.md" })) { [IO.File]::WriteAllText((Join-Path $busF "cos-feedback\mlv-app\$nm"), (Feedback 850 'not-merge-ready'), $utf8) }
& git -C $busF add cos-feedback 2>&1 | Out-Null
& git -C $busF -c user.name=t -c user.email=t@example.invalid commit -q -m 'a1 floor' 2>&1 | Out-Null
[IO.File]::WriteAllText((Join-Path $dirF 'list.json'), '[{"number":850,"state":"OPEN"}]', $utf8)
$env:COS_FAKE_DIR = $fdA2
$fl = @(& pwsh -NoProfile -NonInteractive -File $Script -BusRoot $busF -Ref master -OutFile (Join-Path $dirF 'out.md') -Repo $repo -PrStateFile (Join-Path $dirF 'list.json') -GhExe $fakeCmd 2>&1 | ForEach-Object { "$_" })
$env:COS_FAKE_DIR = ''
CheckA1 'B-A5 twenty advisor files of one PR count one live read in the floor' (-not ($fl -match '^UNKNOWN pr=- reason=rate-limit') -and [bool]($fl -match ';floor=100;')) ($fl -join "`n")
$r = A1Merged 'a1-b6-fence' @{ 820 = @((Comment 8100000001 '2026-11-10T03:00:00Z' "````````markdown`n```````n## Grok CoS ask`n````````n")) } @{ 820 = 2 }
CheckA1 'B-A6 a shorter inner fence does not close a longer one' (-not (Has $r '^\w+ pr=820\b') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"
$a4Body = "Reply ACK: <plan or ETA> for A.`n"
$a4Cs = @((CommentU 8100000001 '2026-10-15T08:00:00Z' '2026-10-15T11:00:00Z' $a4Body), (A1Reply "ACK: A on it`n" '2026-10-15T09:00:00Z' 8100000008), (Comment 8100000002 '2026-10-15T10:00:00Z' "Reply ACK: <plan or ETA> for B.`n"), (A1Reply "ACK: B on it`n" '2026-10-15T12:00:00Z'))
$a4Hist = EditsJson 8100000001 '2026-10-15T08:00:00Z' '2026-10-15T11:00:00Z' @(@('2026-10-15T08:00:00Z', "Reply ACK: <plan or ETA> for A.`r`n"), @('2026-10-15T11:00:00Z', $a4Body))
$r = Run-CaseE 'a1-b4-crlf' 835 (Feedback 835 'merge-when-ci-green' "All good.`n" '2026-10-15T07:00:00Z') $a4Cs @{ '8100000001.edits.json' = $a4Hist }
CheckA1 'B-A4 a CRLF-only edit does not reopen an ask answered before a second one was asked' ((Has $r '^ANSWERED pr=835 by=8100000009 ') -and $r.exit -eq 0) "exit=$($r.exit) $($r.text)"

Write-Output "TESTS passed=$pass failed=$fail"
Write-Output "A1_ROWS total=$a1Total failed=$a1Fail"
Write-Output "V1_ROWS total=$v1Total failed=$v1Fail"
Write-Output "U1_ROWS total=$u1Total failed=$u1Fail"
Write-Output "RED_ROWS total=$redTotal failed=$redFail"
Write-Output "R3_ROWS total=$r3Total failed=$r3Fail"
Write-Output "R1_ROWS total=$r1Total failed=$r1Fail"
$shapesGreen = @('a', 'b', 'c', 'd' | Where-Object { $shapeRows[$_] -gt 0 -and $shapeFail[$_] -eq 0 }).Count
Write-Output "SHAPES green=$shapesGreen/4 (a rows=$($shapeRows.a) failed=$($shapeFail.a); b rows=$($shapeRows.b) failed=$($shapeFail.b); c rows=$($shapeRows.c) failed=$($shapeFail.c); d rows=$($shapeRows.d) failed=$($shapeFail.d))"
exit $(if ($fail -eq 0) { 0 } else { 1 })
