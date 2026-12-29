# Test-CosOpenAskList.ps1 - COS-READERS-ALL-ADVISORS-1 r2: an open ask outlives the 14-day window, a reply names what it answers, and what could not be read is printed.
# Fixtures only: no network, and nothing is posted (gh is cos-reply-fixtures\stub-gh.ps1 or a fake .cmd). The rows of one part need nothing of another part, so the parts can run at the same time.
#   pwsh -NoProfile -File Test-CosOpenAskList.ps1 [-Part list|helper|loss|recovery|rules|surface|unit|all] [-ScriptPath <scan>] [-HelperPath <Post-CosReply.ps1>]
# RED side: -ScriptPath <the scan of r1 (1e1ecaac)>. That scan has no list, so the list parameters are left out for it and the clock is moved by moving the merge times; every row then judges the
# behaviour, not a parameter error.
param(
    [ValidateSet('all', 'list', 'helper', 'loss', 'recovery', 'rules', 'surface', 'unit')][string]$Part = 'all',
    [string]$ScriptPath = (Join-Path $PSScriptRoot 'cos-open-ask-scan.ps1'),
    [string]$HelperPath = (Join-Path $PSScriptRoot 'Post-CosReply.ps1'),
    [string]$WorkRoot = (Join-Path ([IO.Path]::GetTempPath()) "cos-ask-list-test-$PID")
)
$utf8 = [Text.UTF8Encoding]::new($false)
$WorkRoot = Join-Path $WorkRoot $Part
New-Item -ItemType Directory -Path $WorkRoot -Force | Out-Null
$hasList = [IO.File]::ReadAllText($ScriptPath).Contains('$AskListFile')
$slug = 'SuperDimensionalSpaceFortress/MLV-App'
$pass = 0; $fail = 0
function Check([string]$Name, [bool]$Ok, [string]$Detail = '') { if ($Ok) { $script:pass++; Write-Output "PASS $Name" } else { $script:fail++; Write-Output "FAIL $Name :: $(($Detail -replace '\s+', ' ').Trim())" } }
function Cm([long]$Id, [string]$At, [string]$Body, [string]$Login = 'layibabalola') { return [ordered]@{ id = $Id; user = [ordered]@{ login = $Login }; created_at = $At; body = $Body } }
function Url([int]$Pr, [string]$Tail) { return "https://github.com/$slug/pull/$Pr#$Tail" }
$askA = Cm 8100000001 '2026-11-10T03:00:00Z' "Please ACK or DISTINGUISH: item A.`n"
$askB = Cm 8100000002 '2026-11-10T03:30:00Z' "Please ACK or DISTINGUISH: item B.`n"
function Put([string]$Path, $Rows) { [IO.File]::WriteAllText($Path, (ConvertTo-Json -InputObject @($Rows) -Depth 6), $utf8) }
# A fixture folder with one green bus record (PR 800), the threads and, in days before now, the merges.
function New-Dir([string]$Name, [hashtable]$Threads, [hashtable]$Merged = @{}, [int[]]$Open = @(800)) {
    $d = Join-Path $WorkRoot $Name; New-Item -ItemType Directory -Path $d -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $d 'pr-800.md'), "schema: cos-feedback.v1`nproject: mlv-app`nrepo: $slug`npr: 800`nhead: 0123456789abcdef0123456789abcdef01234567`nreviewed_utc: 2026-10-15T08:12:00Z`nevent: pr-updated`nverdict: merge-when-ci-green`n`n# CoS feedback`n`nAll good.`n", $utf8)
    foreach ($k in $Threads.Keys) { Put (Join-Path $d "$k.comments.json") $Threads[$k] }
    if ($Open.Count -gt 0) { [IO.File]::WriteAllText((Join-Path $d 'open-prs.json'), "[$($Open -join ',')]", $utf8) }
    Put (Join-Path $d '800.comments.json') @(); [IO.File]::WriteAllText((Join-Path $d '800.state.txt'), 'OPEN', $utf8)
    $md = [ordered]@{}; foreach ($k in $Merged.Keys) { $md["$k"] = $Merged[$k] }
    [IO.File]::WriteAllText((Join-Path $d 'merged-days.json'), (ConvertTo-Json -InputObject $md), $utf8)
    return $d
}
# $Later: the scan runs this many days after the merges were written.
function Scan([string]$Dir, [string]$List, [int]$Later = 0, [string[]]$Extra = @()) {
    $md = ConvertFrom-Json -AsHashtable ([IO.File]::ReadAllText((Join-Path $Dir 'merged-days.json')))
    $shift = if ($hasList) { 0 } else { $Later }
    $rows = @($md.Keys | Sort-Object { [int]$_ } | ForEach-Object { [ordered]@{ number = [int]$_; mergedAt = [datetime]::UtcNow.Date.AddDays(-$md[$_] - $shift).ToString('yyyy-MM-ddTHH:mm:ssZ') } })
    Put (Join-Path $Dir 'merged-prs.json') $rows
    $a = @('-NoProfile', '-NonInteractive', '-File', $ScriptPath, '-FixtureDir', $Dir, '-OutFile', '', '-Repo', $slug)
    if ($hasList) { if ($List) { $a += @('-AskListFile', $List) }; if ($Later) { $a += @('-NowUtc', [datetime]::UtcNow.AddDays($Later).ToString('yyyy-MM-ddTHH:mm:ssZ')) }; $a += $Extra }
    $o = @(& pwsh @a 2>&1 | ForEach-Object { "$_" })
    return @{ exit = $LASTEXITCODE; lines = $o; text = ($o -join "`n") }
}
function Has($R, [string]$Rx) { return [bool]@($R.lines | Where-Object { $_ -cmatch $Rx }).Count }
function Listed([string]$List) { if (-not (Test-Path -LiteralPath $List)) { return @() }; return @((ConvertFrom-Json ([IO.File]::ReadAllText($List))).asks | ForEach-Object { "$($_.pr)/$($_.id)" }) }
# the row counts the merge gate checks: one header, one footer, files= and the footer agree with the rows, the exit code agrees with the footer
function GateShape($R) {
    $row = @($R.lines | Where-Object { $_ -cmatch '^(UNANSWERED|ANSWERED|NOASK|UNKNOWN|SKIP) pr=\d+' }).Count
    $f = [regex]::Match($R.text, '(?m)^COS_OPEN_ASKS unanswered=(\d+) answered=(\d+) skipped=0 unknown=(\d+)$'); $s = [regex]::Match($R.text, '(?m)^SCAN .* at=\S+( needs_read=\d+)? files=(\d+)$')
    if (-not $f.Success -or -not $s.Success -or [int]$s.Groups[2].Value -ne $row) { return $false }
    $n = { param($k) @($R.lines | Where-Object { $_ -cmatch "^$k pr=" }).Count }
    if ((& $n 'UNANSWERED') -ne [int]$f.Groups[1].Value -or (& $n 'ANSWERED') -ne [int]$f.Groups[2].Value -or (& $n 'UNKNOWN') -ne [int]$f.Groups[3].Value) { return $false }
    return ($R.exit -eq $(if ([int]$f.Groups[3].Value -gt 0) { 20 } elseif ([int]$f.Groups[1].Value -gt 0) { 10 } else { 0 }))
}
function Do-Part([string]$P) { return ($Part -ceq 'all' -or $Part -ceq $P) }

if (Do-Part 'list') {
    $d = New-Dir 'window' @{ 820 = @($askA) } @{ 820 = 2 }; $l = Join-Path $d 'list.json'
    $r = Scan $d $l
    Check 'list: an ask on a merged thread is found and kept' ((Has $r '^UNANSWERED pr=820 .* ask_comment=8100000001 ask_src=thread$') -and (Has $r '^OPEN_ASK pr=820 kind=comment id=8100000001 ') -and $r.exit -eq 10 -and (Listed $l) -contains '820/8100000001') $r.text
    Check 'list: header, footer, files= and exit agree' (GateShape $r) $r.text
    $r = Scan $d $l 40
    Check 'list: 40 days later, past the window, the ask is still UNANSWERED' ((Has $r '^UNANSWERED pr=820 .* ask_comment=8100000001 ask_src=thread$') -and $r.exit -eq 10) $r.text
    Check 'list: past the window header, footer, files= and exit agree' (GateShape $r) $r.text
    Put (Join-Path $d '820.comments.json') @($askA, (Cm 8100000009 '2026-11-10T04:00:00Z' "ACK: $(Url 820 'issuecomment-8100000001') is done`n"))
    $r = Scan $d $l 40
    Check 'list: the reply that names it closes it and takes it off the list' (-not (Has $r '^(UNANSWERED|OPEN_ASK) ') -and $r.exit -eq 0 -and (Test-Path -LiteralPath $l) -and @(Listed $l).Count -eq 0) $r.text
    $r = Scan $d $l 41
    Check 'list: a closed ask does not come back' (-not (Has $r '^(UNANSWERED|OPEN_ASK) ') -and $r.exit -eq 0 -and (Test-Path -LiteralPath $l)) $r.text

    $d = New-Dir 'gone' @{ 821 = @($askA) } @{ 821 = 2 }; $l = Join-Path $d 'list.json'
    [void](Scan $d $l); Put (Join-Path $d '821.comments.json') @((Cm 8100000005 '2026-11-10T05:00:00Z' "Merged.`n"))
    $r = Scan $d $l 40
    Check 'list: an ask whose comment is gone from the thread stays open' ((Has $r '^UNANSWERED pr=821 .* ask_comment=8100000001 ') -and $r.exit -eq 10) $r.text
    Put (Join-Path $d '821.comments.json') @((Cm 8100000001 '2026-11-10T03:00:00Z' "(text removed)`n"))
    $r = Scan $d $l 40
    Check 'list: an ask whose text was edited away stays open' ((Has $r '^UNANSWERED pr=821 .* ask_comment=8100000001 ') -and $r.exit -eq 10) $r.text

    $d = New-Dir 'open' @{ 822 = @($askA) } @{} @(800, 822); $l = Join-Path $d 'list.json'
    [void](Scan $d $l); [IO.File]::WriteAllText((Join-Path $d 'open-prs.json'), '[800]', $utf8)
    $r = Scan $d $l
    Check 'list: an ask found while the PR was open is kept when the PR is closed without a merge' ((Has $r '^UNANSWERED pr=822 .* ask_comment=8100000001 ') -and $r.exit -eq 10) $r.text
}

if (Do-Part 'helper') {
    $stub = Join-Path $PSScriptRoot 'cos-reply-fixtures\stub-gh.ps1'
    $d = New-Dir 'two' @{ 820 = @($askA, $askB); 823 = @($askA); 824 = @((Cm 8100000007 '2026-11-10T03:00:00Z' "Please ACK or DISTINGUISH: C.`n")) } @{ 820 = 2 }
    $log = Join-Path $WorkRoot 'gh.log'; $sent = Join-Path $WorkRoot 'sent.md'; $body = Join-Path $WorkRoot 'body.md'
    $takesId = [IO.File]::ReadAllText($HelperPath).Contains('$AskId')
    function Reply([int]$Pr, [string]$Text, [string]$Id = '') {
        [IO.File]::WriteAllText($body, $Text, $utf8); [IO.File]::WriteAllText($log, '', $utf8); if (Test-Path -LiteralPath $sent) { [IO.File]::Delete($sent) }
        $env:STUB_GH_LOG = $log; $env:STUB_GH_BODY = $sent
        $a = @('-NoProfile', '-NonInteractive', '-File', $HelperPath, '-Pr', "$Pr", '-BodyFile', $body, '-GhExe', $stub, '-ScanPath', $ScriptPath)
        if ($takesId) { $a += @('-AskFixtureDir', $d); if ($Id) { $a += @('-AskId', $Id) } }
        $o = @(& pwsh @a 2>&1 | ForEach-Object { "$_" }); $x = $LASTEXITCODE
        $env:STUB_GH_LOG = ''; $env:STUB_GH_BODY = ''
        return @{ exit = $x; text = ($o -join "`n"); calls = @([IO.File]::ReadAllLines($log) | Where-Object { $_ }).Count; sent = $(if (Test-Path -LiteralPath $sent) { [IO.File]::ReadAllText($sent) } else { '' }) }
    }
    $r = Reply 820 "ACK: on it, ETA tomorrow.`n"
    Check 'helper: two asks open and no id: refused, nothing posted' ($r.exit -eq 2 -and $r.calls -eq 0 -and $r.text -match 'reason=ask-id-needed open=8100000001,8100000002') "exit=$($r.exit) calls=$($r.calls) $($r.text)"
    $r = Reply 820 "ACK: on it.`n" '8100000007'
    Check 'helper: an id that is an ask of another PR is refused' ($r.exit -eq 2 -and $r.calls -eq 0 -and $r.text -match 'reason=ask-not-open id=8100000007') "exit=$($r.exit) calls=$($r.calls) $($r.text)"
    $r = Reply 820 "ACK: on it.`n" '81x'
    Check 'helper: an id that is no number is refused' ($r.exit -eq 2 -and $r.calls -eq 0 -and $r.text -match 'reason=bad-ask-id') "exit=$($r.exit) calls=$($r.calls) $($r.text)"
    $r = Reply 820 "ACK: done, and $(Url 820 'issuecomment-8100000002') too.`n" '8100000001'
    Check 'helper: a text that would close another ask too is refused' ($r.exit -eq 2 -and $r.calls -eq 0 -and $r.text -match 'reason=reply-closes-other-asks closes=8100000001,8100000002 want=8100000001') "exit=$($r.exit) calls=$($r.calls) $($r.text)"
    $r = Reply 823 "ACK: on it, ETA tomorrow.`n"
    Check 'helper: one ask open and no id: posted unchanged, as before' ($r.exit -eq 0 -and $r.calls -eq 1 -and $r.sent -ceq "ACK: on it, ETA tomorrow.`n") "exit=$($r.exit) calls=$($r.calls) $($r.text)"
    $r = Reply 899 "ACK: on it.`n"
    Check 'helper: open asks that cannot be read: exit 3, nothing posted' ($r.exit -eq 3 -and $r.calls -eq 0 -and $r.text -match 'reason=open-asks-unreadable') "exit=$($r.exit) calls=$($r.calls) $($r.text)"
    # the text the real helper sends is the text the scan reads
    $r = Reply 820 "ACK: on it, ETA tomorrow.`n" '8100000001'
    Check 'helper: with an id the reply is posted once and links the ask' ($r.exit -eq 0 -and $r.calls -eq 1 -and $r.sent.StartsWith("ACK: on it, ETA tomorrow.`n") -and $r.sent.Contains((Url 820 'issuecomment-8100000001'))) "exit=$($r.exit) calls=$($r.calls) $($r.text)"
    $l = Join-Path $d 'list.json'; [void](Scan $d $l)
    Put (Join-Path $d '820.comments.json') @($askA, $askB, (Cm 8100000009 '2026-11-10T04:00:00Z' $r.sent))
    $s = Scan $d $l
    Check 'helper + scan: the sent reply closes the named ask, the other stays open' ((Has $s '^OPEN_ASK pr=820 kind=comment id=8100000002 ') -and -not (Has $s '^OPEN_ASK pr=820 kind=comment id=8100000001 ') -and (Has $s '^UNANSWERED pr=820 .* ask_comment=8100000002 ') -and $s.exit -eq 10 -and ((Listed $l) -join ',') -ceq '820/8100000002') "sent=$($r.sent) $($s.text)"
    $r = Reply 820 "ACK: B too.`n" '8100000001'
    Check 'helper: an ask that is answered already is refused' ($r.exit -eq 2 -and $r.calls -eq 0 -and $r.text -match 'reason=ask-not-open id=8100000001 open=8100000002') "exit=$($r.exit) calls=$($r.calls) $($r.text)"
}

if (Do-Part 'loss') {
    $d = New-Dir 'lost' @{ 820 = @($askA) } @{ 820 = 2 }; $l = Join-Path $d 'list.json'
    [void](Scan $d $l)
    $good = if (Test-Path -LiteralPath $l) { [IO.File]::ReadAllBytes($l) } else { [byte[]]::new(0) }
    $lossRow = { param([string]$Name, [string]$State, $R) Check "loss: $Name is UNKNOWN, exit 20, never clean" ((Has $R "^UNKNOWN pr=- reason=ask-list-$State\b") -and $R.exit -eq 20) $R.text }
    [IO.File]::WriteAllBytes($l, [byte[]]@($good | Select-Object -First ([int]($good.Length / 2))))
    & $lossRow 'a list that is cut' 'unreadable' (Scan $d $l 40)
    $r = Scan $d $l 40
    Check 'loss: after it the kept copy brings the ask back' ((Has $r '^UNANSWERED pr=820 .* ask_comment=8100000001 ') -and (Listed $l) -contains '820/8100000001') $r.text
    if (Test-Path -LiteralPath $l) { [IO.File]::Delete($l) }
    & $lossRow 'a list that is missing after it existed' 'missing' (Scan $d $l 40)
    [void](Scan $d $l 40)
    $fs = [IO.File]::Open($l, [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
    try { $r = Scan $d $l 40 } finally { $fs.Dispose() }
    & $lossRow 'a list that another process has locked' 'locked' $r
    Check 'loss: header, footer, files= and exit agree on such a run' (GateShape $r) $r.text
    $t = @{}; foreach ($i in 900..979) { $t[$i] = @($askA) + @(foreach ($j in 1..4) { Cm (8400000000 + $i * 10 + $j) '2026-11-10T03:10:00Z' ("a long line of plain words`n" * 400) }) }
    $dm = New-Dir 'late' $t @{} (@(800) + @(900..979)); $lm = Join-Path $dm 'list.json'
    [void](Scan $dm $lm); $r = Scan $dm $lm 0 @('-BudgetSec', '1'); $late = @($r.lines | Where-Object { $_ -cmatch '^UNKNOWN pr=9\d\d reason=listed-ask-unread ids=8100000001 why=budget header_pr=9\d\d$' }).Count
    Check 'loss: a run that has no time left says which listed asks it did not judge, and keeps all 80' ($late -gt 0 -and $r.exit -eq 20 -and @(Listed $lm).Count -eq 80 -and ($late + @($r.lines | Where-Object { $_ -cmatch '^OPEN_ASK pr=9' }).Count) -eq 80) "late=$late listed=$(@(Listed $lm).Count) $(@($r.lines)[-1])"
    $r = Scan $d (Join-Path $l 'below-a-file.json')
    & $lossRow 'a list that cannot be written' 'unsaved' $r

    # two real scans at the same time, one list, two different asks
    $l2 = Join-Path $WorkRoot 'both.json'
    $d1 = New-Dir 'c1' @{ 830 = @($askA) } @{ 830 = 2 }; $d2 = New-Dir 'c2' @{ 831 = @($askB) } @{ 831 = 2 }
    foreach ($x in $d1, $d2) { [void](Scan $x (Join-Path $x 'warm.json')) }   # writes merged-prs.json
    $ps = @(foreach ($x in $d1, $d2) {
            $si = [Diagnostics.ProcessStartInfo]::new('pwsh'); $si.RedirectStandardOutput = $true; $si.UseShellExecute = $false
            foreach ($a in @('-NoProfile', '-NonInteractive', '-File', $ScriptPath, '-FixtureDir', $x, '-OutFile', '', '-Repo', $slug) + @(if ($hasList) { '-AskListFile'; $l2 })) { $si.ArgumentList.Add($a) }
            [Diagnostics.Process]::Start($si)
        })
    foreach ($x in $ps) { [void]$x.StandardOutput.ReadToEnd(); $x.WaitForExit() }
    Check 'loss: two scans at once keep both asks' (((Listed $l2 | Sort-Object) -join ',') -ceq '830/8100000001,831/8100000002') ((Listed $l2) -join ',')
}

if (Do-Part 'recovery') {
    $t = @{}; $m = @{}; foreach ($i in 0..4) { $t[840 + $i] = @((Cm (8200000000 + $i) '2026-09-01T03:00:00Z' "Please ACK or DISTINGUISH: old $i.`n")); $m[840 + $i] = 60 - $i }
    $d = New-Dir 'old' $t $m; $l = Join-Path $d 'list.json'; $two = @('-RecoveryPerRun', '2')
    $r = Scan $d $l 0 $two
    Check 'recovery: run 1 stops at its limit, finds the old asks and says how many PRs are left' ((Has $r '^COS_RECOVERY pr=842 complete=no left=3 read=2$') -and (Has $r '^UNKNOWN pr=842 reason=recovery-incomplete left=3 header_pr=842$') -and (Has $r '^UNANSWERED pr=840 ') -and (Has $r '^UNANSWERED pr=841 ') -and -not (Has $r '^UNANSWERED pr=842 ') -and $r.exit -eq 20) $r.text
    Check 'recovery: header, footer, files= and exit agree' (GateShape $r) $r.text
    $r = Scan $d $l 0 $two
    Check 'recovery: run 2 goes on at the marker' ((Has $r '^COS_RECOVERY pr=844 complete=no left=1 read=2$') -and (Has $r '^UNANSWERED pr=843 ') -and -not (Has $r '^UNANSWERED pr=844 ') -and $r.exit -eq 20) $r.text
    $r = Scan $d $l 0 $two
    Check 'recovery: run 3 reaches the end, says so, and every old ask is listed' ((Has $r '^COS_RECOVERY pr=844 complete=yes left=0 read=1$') -and -not (Has $r '^UNKNOWN ') -and $r.exit -eq 10 -and @(Listed $l).Count -eq 5) $r.text
    $r = Scan $d $l 0 $two
    Check 'recovery: a finished pass reads nothing again and the asks stay open' ((Has $r '^COS_RECOVERY pr=844 complete=yes left=0 read=0$') -and (Has $r '^COS_OPEN_ASKS unanswered=5 ')) $r.text

    if (Test-Path -LiteralPath $l) { [IO.File]::Delete($l) }
    $r = Scan $d $l 0 $two; $r2 = Scan $d $l 0 $two
    Check 'recovery: after the list is lost the pass starts again and the scan is not clean until it has ended' ((Has $r '^UNKNOWN pr=- reason=ask-list-missing\b') -and $r.exit -eq 20 -and (Has $r2 '^COS_RECOVERY pr=84\d complete=no left=\d read=2$') -and $r2.exit -eq 20) "$($r.text) || $($r2.text)"

    $t.Remove(841); $d = New-Dir 'hole' $t $m; $l = Join-Path $d 'list.json'
    $r = Scan $d $l
    $r2 = Scan $d $l
    Check 'recovery: a PR that cannot be read stops the pass; the marker does not pass it' ((Has $r '^COS_RECOVERY pr=841 complete=no left=4 read=1 why=thread-comments-missing$') -and (Has $r2 '^COS_RECOVERY pr=841 complete=no left=4 read=0 ') -and $r2.exit -eq 20) "$($r.text) || $($r2.text)"
    $r = Scan $d $l 0 @('-BudgetSec', '600')
    Check 'recovery: a caller with its own budget reads none of the backlog and is still told of it' ((Has $r '^COS_RECOVERY pr=841 complete=no left=4 read=0$') -and $r.exit -eq 20) $r.text
}

if (Do-Part 'rules') {
    $rule = {
        param([string]$Name, $Comments, [bool]$Open)
        $script:ri = 1 + [int]$script:ri; $d = New-Dir "r$($script:ri)" @{ 820 = @($Comments) } @{} @(800, 820)
        $r = Scan $d (Join-Path $d 'list.json')
        Check "rules: $Name" ($(if ($Open) { (Has $r '^UNANSWERED pr=820 ') -and -not (Has $r '^ANSWERED pr=820 ') -and $r.exit -eq 10 } else { (Has $r '^ANSWERED pr=820 ') -and -not (Has $r '^UNANSWERED ') -and $r.exit -eq 0 })) $r.text
    }
    $re = { param([string]$T) Cm 8100000009 '2026-11-10T04:00:00Z' $T }
    & $rule 'a link to the same id in another repository names no ask here (1e1ecaac:A1)' @($askA, $askB, (& $re "ACK: https://github.com/other/repo/pull/820#issuecomment-8100000001 and #issuecomment-8100000002`n")) $true
    & $rule 'an id inside a longer word names no ask (1e1ecaac:A1)' @($askA, $askB, (& $re "ACK: xissuecomment-8100000001suffix and #issuecomment-8100000002`n")) $true
    & $rule 'one open ask, a reply that answers an ask of another PR (1e1ecaac:A2)' @($askA, (& $re "ACK: replying only to $(Url 999 'issuecomment-8100000099')`n")) $true
    & $rule 'one open ask, a plain reply: answered' @($askA, (& $re "ACK: on it`n")) $false
    & $rule 'one open ask, a reply that links it: answered' @($askA, (& $re "ACK: $(Url 820 'issuecomment-8100000001')`n")) $false
    & $rule 'an owner comment that says ACK requested is an ask (1e1ecaac:A8)' @((Cm 8100000001 '2026-11-10T03:00:00Z' "ACK requested for the export follow-up.`n")) $true

    $hdr = "schema: cos-feedback.v1`nproject: mlv-app`nrepo: $slug`npr: 820`nhead: 0123456789abcdef0123456789abcdef01234567`nreviewed_utc: 2026-11-10T03:30:00Z`nevent: pr-updated`nverdict: VERDICT`n"
    $busRule = {
        param([string]$Name, [string]$Record, $Comments, [string]$Row, [int]$Exit)
        $script:ri = 1 + [int]$script:ri; $d = New-Dir "b$($script:ri)" @{ 820 = @($Comments) }
        [IO.File]::WriteAllText((Join-Path $d 'pr-820.md'), $Record, $utf8); [IO.File]::WriteAllText((Join-Path $d '820.state.txt'), 'OPEN', $utf8)
        $r = Scan $d (Join-Path $d 'list.json')
        Check "rules: $Name" ((Has $r $Row) -and $r.exit -eq $Exit) $r.text
    }
    $green = $hdr.Replace('VERDICT', 'merge-when-ci-green') + "`nAll good.`n"; $asks = $hdr.Replace('VERDICT', 'not-merge-ready')
    & $busRule 'bus PR, one comment ask, a reply that names another comment (1e1ecaac:A3)' $green @((Cm 8100000001 '2026-11-10T03:00:00Z' "ACK required: verify export`n"), (& $re "ACK: only for issuecomment-8100000099`n")) '^UNANSWERED pr=820 .* ask_src=comment$' 10
    & $busRule 'the asks: line of a record that points to a comment with no ask does not move its time (1e1ecaac:A13)' ($asks + "asks: $(Url 820 'issuecomment-8100000001')`n`nReview complete.`n") @((Cm 8100000001 '2026-11-10T03:00:00Z' "The meeting moved to Friday.`n"), (Cm 8100000003 '2026-11-10T03:10:00Z' "ACK: calendar updated`n")) '^UNANSWERED pr=820 .* ask_src=header$' 10
    & $busRule 'the ask of a record is not closed by a reply that names only another comment' ($asks + "`nReview complete.`n") @((& $re "ACK: issuecomment-8100000099 is handled`n")) '^UNANSWERED pr=820 .* ask_src=header$' 10
    & $busRule 'the ask of a record is closed by a reply that names its file' ($asks + "`nReview complete.`n") @((& $re "ACK: pr-820.md and issuecomment-8100000099 are handled`n")) '^ANSWERED pr=820 .* ask_src=header$' 0
    & $busRule 'the ask of a record is printed with its file and commit, open' ($asks + "`nReview complete.`n") @() '^COS_BUS_ASK pr=820 file=pr-820\.md commit=\S+ state=open$' 10
    & $busRule 'the ask of a record is printed with its file and commit, answered' ($asks + "`nReview complete.`n") @((& $re "ACK: on it`n")) '^COS_BUS_ASK pr=820 file=pr-820\.md commit=\S+ state=answered$' 0
}

if (Do-Part 'surface') {
    $rv = [ordered]@{ id = 8300000001; user = [ordered]@{ login = 'layibabalola' }; state = 'COMMENTED'; submitted_at = '2026-11-10T03:00:00Z'; body = 'ACK required: verify the follow-up export' }
    $in = [ordered]@{ id = 8300000002; user = [ordered]@{ login = 'layibabalola' }; created_at = '2026-11-10T03:05:00Z'; body = 'ACK required: this line' }
    $d = New-Dir 'rev' @{ 820 = @(); 850 = @() } @{ 850 = 2 } @(800, 820); $l = Join-Path $d 'list.json'
    Put (Join-Path $d '820.reviews.json') @($rv); Put (Join-Path $d '850.reviews.json') @($in)
    $r = Scan $d $l
    Check 'surface: an ask in a review of an open PR with no bus file is found (1e1ecaac:A7)' ((Has $r '^UNANSWERED pr=820 .* ask_comment=8300000001 ask_src=review$') -and (Has $r '^OPEN_ASK pr=820 .*#pullrequestreview-8300000001$')) $r.text
    Check 'surface: an ask in an inline review comment of a merged PR is found (1e1ecaac:A7)' ((Has $r '^UNANSWERED pr=850 .* ask_comment=8300000002 ask_src=review$') -and (Has $r '^OPEN_ASK pr=850 .*#discussion_r8300000002$') -and $r.exit -eq 10) $r.text
    $d = New-Dir 'cap' @{ 820 = @(); 850 = @() } @{ 850 = 2 } @(800, 820)
    Put (Join-Path $d '820.reviews.json') @($rv)
    $r = Scan $d (Join-Path $d 'list.json') 0 @('-ReviewReadMax', '0')
    Check 'surface: reviews past the read limit are printed as not covered' ((Has $r '^COS_SCAN_NOT_COVERED pr=820 surface=review why=review-read-limit$') -and (Has $r '^COS_SCAN_NOT_COVERED pr=850 surface=review why=review-read-limit$')) $r.text

    # live path, fake gh: the reviews and the inline comments of a PR come in one call
    $f = Join-Path $WorkRoot 'gh'; New-Item -ItemType Directory -Path $f -Force | Out-Null
    [IO.File]::WriteAllText((Join-Path $f 'fake.ps1'), @'
$a = @($args); $n = ''; $q = ''; foreach ($x in $a) { if ($x -like 'n=*') { $n = $x.Substring(2) } elseif ($x -like 'query=*') { $q = $x } }
$k = if ($a[1] -eq 'rate_limit') { 'rate' } elseif ($q.Contains(' p821:pullRequest(number:821)')) { 'batch' } elseif ($q.Contains('timelineItems(')) { "c$n" } elseif ($q.Contains('reviews(first') -and $q.Contains('reviewThreads(first')) { "both$n" } elseif ($q) { "other$n" } else { 'rest' }
[IO.File]::AppendAllText((Join-Path $PSScriptRoot 'calls.log'), "$k`n")
$t = if ($k -eq 'rest') { '[[]]' } else { [IO.File]::ReadAllText((Join-Path $PSScriptRoot "$k.json")) }
[Console]::Out.Write($t)
'@, [Text.Encoding]::ASCII)
    [IO.File]::WriteAllText((Join-Path $f 'gh.cmd'), "@echo off`r`npwsh -NoProfile -NonInteractive -File `"$f\fake.ps1`" %*`r`nexit /b %errorlevel%`r`n", [Text.Encoding]::ASCII)
    [IO.File]::WriteAllText((Join-Path $f 'rate.json'), '{"resources":{"core":{"limit":5000,"remaining":5000,"reset":0},"graphql":{"limit":5000,"remaining":5000,"reset":0}}}', $utf8)
    $pg = '"pageInfo":{"hasNextPage":false,"endCursor":null}'
    foreach ($n in 800, 820) { [IO.File]::WriteAllText((Join-Path $f "c$n.json"), "{`"data`":{`"repository`":{`"pullRequest`":{`"state`":`"OPEN`",`"timelineItems`":{$pg,`"nodes`":[]}}}}}", $utf8) }
    [IO.File]::WriteAllText((Join-Path $f 'both820.json'), "{`"data`":{`"repository`":{`"pullRequest`":{`"reviews`":{$pg,`"nodes`":[]},`"reviewThreads`":{$pg,`"nodes`":[{`"id`":`"T1`",`"comments`":{$pg,`"nodes`":[{`"databaseId`":8300000002,`"author`":{`"login`":`"layibabalola`"},`"createdAt`":`"2026-11-10T03:05:00Z`",`"lastEditedAt`":null,`"body`":`"ACK required: this line`"}]}}]}}}}}", $utf8)
    $bus = Join-Path $WorkRoot 'bus'; New-Item -ItemType Directory -Path (Join-Path $bus 'cos-feedback\mlv-app') -Force | Out-Null
    [IO.File]::Copy((Join-Path $d 'pr-800.md'), (Join-Path $bus 'cos-feedback\mlv-app\pr-800.md'), $true)
    & git -C $bus init -q -b master 2>&1 | Out-Null; & git -C $bus add cos-feedback 2>&1 | Out-Null; & git -C $bus -c user.name=t -c user.email=t@example.invalid commit -q -m fixture 2>&1 | Out-Null
    [IO.File]::WriteAllText((Join-Path $f 'prs.json'), '[{"number":800,"state":"CLOSED"},{"number":820,"state":"OPEN"}]', $utf8)
    $a = @('-NoProfile', '-NonInteractive', '-File', $ScriptPath, '-BusRoot', $bus, '-Ref', 'master', '-OutFile', '', '-Repo', $slug, '-PrStateFile', (Join-Path $f 'prs.json'), '-GhExe', (Join-Path $f 'gh.cmd')) + @(if ($hasList) { '-AskListFile'; (Join-Path $f 'list.json') })
    $o = @(& pwsh @a 2>&1 | ForEach-Object { "$_" }); $r = @{ exit = $LASTEXITCODE; lines = $o; text = ($o -join "`n") }
    $calls = @([IO.File]::ReadAllLines((Join-Path $f 'calls.log')))
    Check 'surface: live, an inline ask of an open PR with no bus file is found' ((Has $r '^UNANSWERED pr=820 .* ask_comment=8300000002 ask_src=review$') -and $r.exit -eq 10) $r.text
    Check 'surface: live, that took one call for reviews and inline comments together' (@($calls | Where-Object { $_ -ceq 'both820' }).Count -eq 1 -and @($calls | Where-Object { $_ -clike 'other*' }).Count -eq 0) ($calls -join ',')

    # up to 10 PRs in one call: a good answer needs no single call; an answer that is not whole, or none, gives the same asks from the single calls
    $cA = '{"id":"IC_1","databaseId":8300000005,"author":{"login":"layibabalola"},"createdAt":"2026-11-10T03:00:00Z","lastEditedAt":null,"body":"Please ACK or DISTINGUISH: item C."}'
    $tl = "`"state`":`"OPEN`",`"timelineItems`":{$pg,`"nodes`":[$cA]}"; $rvs = "`"reviews`":{$pg,`"nodes`":[]},`"reviewThreads`":{$pg,`"nodes`":[]}"
    $b820 = "`"state`":`"OPEN`",`"timelineItems`":{$pg,`"nodes`":[]}," + ([regex]::Match([IO.File]::ReadAllText((Join-Path $f 'both820.json')), '"pullRequest":\{(.*)\}\}\}\}$').Groups[1].Value)
    [IO.File]::WriteAllText((Join-Path $f 'c821.json'), "{`"data`":{`"repository`":{`"pullRequest`":{$tl}}}}", $utf8); [IO.File]::WriteAllText((Join-Path $f 'both821.json'), "{`"data`":{`"repository`":{`"pullRequest`":{$rvs}}}}", $utf8)
    [IO.File]::WriteAllText((Join-Path $f 'prs.json'), '[{"number":800,"state":"CLOSED"},{"number":820,"state":"OPEN"},{"number":821,"state":"OPEN"}]', $utf8)
    $seenRows = @()
    foreach ($c in @(@{ n = 'whole'; t = "{`"data`":{`"repository`":{`"p820`":{$b820},`"p821`":{$tl,$rvs}}}}"; single = 0 }, @{ n = 'without one PR''s reviews'; t = "{`"data`":{`"repository`":{`"p820`":{$b820},`"p821`":{$tl}}}}"; single = 2 },
            @{ n = 'with the PRs in the wrong order'; t = "{`"data`":{`"repository`":{`"p821`":{$tl,$rvs},`"p820`":{$b820}}}}"; single = 4 }, @{ n = 'with an errors list'; t = "{`"data`":{`"repository`":{`"p820`":{$b820},`"p821`":{$tl,$rvs}}},`"errors`":[{`"message`":`"x`"}]}"; single = 4 }, @{ n = 'missing'; t = ''; single = 4 })) {
        [IO.File]::WriteAllText((Join-Path $f 'calls.log'), '', $utf8); $bf = Join-Path $f 'batch.json'; if ($c.t) { [IO.File]::WriteAllText($bf, $c.t, $utf8) } else { [IO.File]::Delete($bf) }
        if ($hasList) { $a[$a.IndexOf('-AskListFile') + 1] = Join-Path $f "list-$($seenRows.Count).json" }
        $o = @(& pwsh @a 2>&1 | ForEach-Object { "$_" }); $x = $LASTEXITCODE; $calls = @([IO.File]::ReadAllLines((Join-Path $f 'calls.log'))); $rows = @($o | Where-Object { $_ -cnotmatch '^SCAN ' }) -join "`n"; $seenRows += $rows
        Check "surface: many PRs in one call, the answer $($c.n): both asks are found, $($c.single) single calls" ($x -eq 10 -and $rows -ceq $seenRows[0] -and $rows -cmatch '(?m)^OPEN_ASK pr=820 kind=review id=8300000002 ' -and $rows -cmatch '(?m)^OPEN_ASK pr=821 kind=comment id=8300000005 ' -and @($calls | Where-Object { $_ -ceq 'batch' }).Count -eq 1 -and @($calls | Where-Object { $_ -cmatch '^(c|both)\d' }).Count -eq $c.single) "exit=$x calls=$($calls -join ',') $rows"
    }

    # merge times that contradict the state
    foreach ($c in @(@{ n = 'a merge time on a CLOSED PR'; j = '{"mergedAt":"2026-11-27T12:00:00Z","number":820,"state":"CLOSED"}' }, @{ n = 'a merge time in the future'; j = '{"mergedAt":"2099-01-01T00:00:00Z","number":820,"state":"MERGED"}' })) {
        [IO.File]::WriteAllText((Join-Path $f 'prs.json'), "[{`"number`":800,`"state`":`"CLOSED`"},$($c.j)]", $utf8)
        $a[$a.IndexOf('-GhExe') + 1] = Join-Path $f 'gh.cmd'; $o = @(& pwsh @a 2>&1 | ForEach-Object { "$_" }); $x = $LASTEXITCODE
        Check "surface: $($c.n) is UNKNOWN, exit 20 (1e1ecaac:A14)" (($o -join "`n") -cmatch '(?m)^UNKNOWN pr=- reason=merged-list-unreadable entries=1$' -and $x -eq 20) ($o -join ' ')
    }
}

if (Do-Part 'unit') {
    $lib = Join-Path (Split-Path -Parent $ScriptPath) 'CosAskList.ps1'
    if (-not (Test-Path -LiteralPath $lib)) { Check 'unit: the list functions exist' $false $lib }
    else {
        . $lib
        $mk = { param([int]$P, [string]$I) [pscustomobject]@{ pr = $P; kind = 'comment'; id = $I; utc = '2026-11-10T03:00:00Z'; url = "https://x/$P#$I" } }
        $f = Join-Path $WorkRoot 'u.json'
        $one = Read-AskList $f $slug; $two = Read-AskList $f $slug      # two runs start before either has written
        $s1 = Save-AskList $f $slug $one @((& $mk 1 '11')) @() '2026-12-01T00:00:00.0000001Z' '2026-01-01T00:00:00Z' 5 5000
        $s2 = Save-AskList $f $slug $two @((& $mk 2 '22')) @() '2026-12-01T00:00:00.0000002Z' '' 0 5000
        $now = Read-AskList $f $slug
        Check 'unit: two interleaved first runs lose neither ask nor marker' ($s1.ok -and $s2.ok -and $now.asks.Count -eq 2 -and $now.markPr -eq 5) (Get-Content -Raw $f)
        # an older run may not take off what a later run saw open
        [void](Save-AskList $f $slug $now @((& $mk 1 '11')) @() '2026-12-05T00:00:00.0000000Z' '' 0 5000)
        [void](Save-AskList $f $slug $now @() @((& $mk 1 '11'), (& $mk 2 '22')) '2026-12-04T00:00:00.0000000Z' '' 0 5000)
        $k = Read-AskList $f $slug
        Check 'unit: an older run does not take off an ask that a later run saw open' (($k.asks.Values | ForEach-Object { $_.id }) -join ',' -ceq '11') (Get-Content -Raw $f)
        $txt = [IO.File]::ReadAllText($f); $bad = @(for ($i = 0; $i -lt $txt.TrimEnd().Length; $i++) { if ($null -ne (ConvertFrom-AskListText $txt.Substring(0, $i) $slug)) { $i } })
        Check 'unit: no cut of the list at any character reads as a list' ($null -ne (ConvertFrom-AskListText $txt $slug) -and $bad.Count -eq 0) ($bad -join ',')
        Check 'unit: a changed entry, another repository and an entry taken out are refused' ($null -eq (ConvertFrom-AskListText $txt.Replace('"11"', '"12"') $slug) -and $null -eq (ConvertFrom-AskListText $txt 'o/r') -and $null -eq (ConvertFrom-AskListText ($txt -replace '(?s)"asks": \[.*\]', '"asks": []') $slug)) $txt
        # the wait for the other run, swept over the budget: never past the budget, never past the cap, never negative
        $w = @(foreach ($b in -5, 0, 0.001, 0.4, 1, 9.999, 10, 10.001, 60, 86400) { $x = Get-AskListWaitMs $b; if ($x -lt 0 -or $x -gt 10000 -or $x -gt [Math]::Max(0, $b * 1000) -or ($b -ge 10 -and $x -ne 10000)) { "$b=$x" } })
        Check 'unit: the wait for the list is never longer than the budget left or 10 s (10 points)' ($w.Count -eq 0) ($w -join ',')
        # a held mutex: the save gives up at its limit and says so
        $rs = [runspacefactory]::CreateRunspace(); $rs.ThreadOptions = 'ReuseThread'; $rs.Open(); $psh = [powershell]::Create(); $psh.Runspace = $rs
        $nm = 'cos-ask-list-' + ([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes([IO.Path]::GetFullPath($f).ToLowerInvariant()))) -replace '-', '').Substring(0, 40)
        [void]$psh.AddScript("`$global:m = [Threading.Mutex]::new(`$false, 'Global\$nm'); [void]`$global:m.WaitOne()").Invoke()
        $s3 = Save-AskList $f $slug $now @((& $mk 3 '33')) @() '2026-12-06T00:00:00.0000000Z' '' 0 50
        [void]$psh.Commands.Clear(); [void]$psh.AddScript('$global:m.ReleaseMutex()').Invoke(); $rs.Dispose()
        Check 'unit: a list held by another run is reported, not overwritten' (-not $s3.ok -and $s3.why -clike 'mutex-busy*' -and [IO.File]::ReadAllText($f) -ceq $txt) "$($s3.why)"
    }
    # functions of the scan, loaded alone
    $tok = $null; $er = $null; $ast = [Management.Automation.Language.Parser]::ParseFile($ScriptPath, [ref]$tok, [ref]$er)
    foreach ($fn in 'Remove-FencedBlocks', 'Get-ReplyLinks', 'Test-ReplyNamesAsk') { $fa = $ast.Find({ param($x) $x -is [Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -ceq $fn }, $true); if ($null -ne $fa) { . ([scriptblock]::Create($fa.Extent.Text)) } }
    # Differential: whatever heading the Markdown parser shows at the top level is still in the text after the hidden blocks are taken out (a visible ask is never skipped).
    $rnd = [Random]::new(20261229); $pieces = @('```', '````', '~~~', '~~~~', '```md', '``` a ` b', '~~~`', '  ```', '   ~~~', '- item', '  text', '- ```', '<!--', '-->', '<!-- x -->', '    code', '> ```', 'text', '', '', '', '<div>', '</details>', '<span>x', '<pre>', '</pre>', '<https://example.invalid>', ' <p>', '1. ```', '   text', '<!')
    $lost = @(); $shown = 0
    for ($i = 0; $i -lt 12000; $i++) {
        $ls = @(foreach ($j in 1..$rnd.Next(3, 14)) { if ($rnd.Next(4) -eq 0) { "## CoS ask $j" } else { $pieces[$rnd.Next($pieces.Count)] } }); $doc = $ls -join "`n"
        $vis = @([Markdig.Markdown]::Parse($doc) | Where-Object { $_ -is [Markdig.Syntax.HeadingBlock] -and -not $_.IsSetext } | ForEach-Object { $ls[$_.Line] })
        $kept = @((Remove-FencedBlocks $doc) -split "`n"); $shown += $vis.Count
        foreach ($h in $vis) { if ($kept -cnotcontains $h) { $lost += ($doc -replace "`n", '\n') } }
    }
    Check "unit: 12000 random documents, $shown visible headings: none is taken out with a hidden block" ($lost.Count -eq 0 -and $shown -gt 1000) "lost=$($lost.Count) first=$(@($lost)[0])"
    foreach ($h in @("<!--`n## Grok CoS ask`n-->`nRelease notes only.", "~~~md`n~~~```n## Grok CoS ask`n~~~", "~~~`n~~`n## Grok CoS ask", "<details>`n`n~~~`n## Grok CoS ask`n~~~")) { Check 'unit: a hidden heading is taken out (1e1ecaac:A6)' (-not (Remove-FencedBlocks $h).Contains('Grok')) $h }
    # Differential: a link names the ask exactly when repository, PR, kind and whole id are all the ask's (expected value by construction)
    $Repo = $slug; $RepoAlias = @('old/name'); $wrong = @(); $cnt = 0
    foreach ($rp in @(@($slug, 1), @($slug.ToLowerInvariant(), 1), @('old/name', 1), @('other/repo', 0))) { foreach ($pn in @(@(820, 1), @(82, 0), @(8200, 0))) { foreach ($mid in '', '/files', '?diff=split') { foreach ($kd in @(@('issuecomment-', 1), @('discussion_r', 0), @('pullrequestreview-', 0))) { foreach ($idv in @(@('8100000001', 1), @('810000000', 0), @('81000000012', 0), @('8100000001x', 0))) { foreach ($wrap in '{0}', '({0})', '[x]({0}).', 'see {0}, ok') {
                            $cnt++; $txt = 'ACK: ' + ($wrap -f "https://github.com/$($rp[0])/pull/$($pn[0])$mid#$($kd[0])$($idv[0])"); $want = [bool]($rp[1] * $pn[1] * $kd[1] * $idv[1])
                            if ((Test-ReplyNamesAsk $txt '8100000001' 'comment' 820) -ne $want) { $wrong += $txt }
                        } } } } } }
    Check "unit: $cnt links: named exactly when repository, PR, kind and id are the ask's" ($wrong.Count -eq 0) "wrong=$($wrong.Count) first=$(@($wrong)[0])"
}
Write-Output "TESTS part=$Part passed=$pass failed=$fail"
exit $(if ($fail -eq 0) { 0 } else { 1 })
