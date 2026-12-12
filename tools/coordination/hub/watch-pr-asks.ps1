# watch-pr-asks.ps1 - PR-ASK-ETAG-WATCHER-NEAR-REALTIME-1: wake the owning worker on a new, unhandled owner-account ACK ask.
#   pwsh -NoProfile -File watch-pr-asks.ps1 -StateFile <json outside the worktree> [-Repo owner/name] [-OwnerLogin <login>] [-BranchPrefix product/] [-Loop -IntervalSec 30 -MaxPasses 0]
#   pwsh -NoProfile -File watch-pr-asks.ps1 -StateFile <json> -AssertNoUnhandled <pr>        (pre-push check; read-only on the state file)
# Rule (mlv-app/near-realtime-pr-ask-ack-and-self-reply-filter): watch issues/<pr>/comments AND pulls/<pr>/comments of every open factory PR, bus file or not;
# ignore self-replies by their ACK: / DISTINGUISH: first line or the mlvapp-factory-ack marker, NEVER by login (Dot, Grok and Muse post under the owner account);
# dedupe by comment id + revision (updated_at); a reply resolves only the ask it names; zero unhandled asks before every push.
#
# Measured on this account (PR #1070, 2026-12-12): a conditional GET that answers 304 does not count against the primary rate limit, and `gh api` exits 1 on a 304, so every
# call is decided by the status line of `gh api -i`, never by the exit code. A 304 carries no body, so each endpoint's owner rows (id, times, kind; no text) are cached in the state file.
# An endpoint that answers a `Link: rel="next"` is never trusted to a 304 (the list is ascending, so a new comment lands past page 1): it is re-read in full on every pass.
#
# Ask test: the scan's own HasAskText, extracted from cos-open-ask-scan.ps1 by AST at start-up (-ScanScript). There is no second regex here, so the two cannot drift.
#   An owner comment is an ANSWER when it starts (after whitespace) with ACK: or DISTINGUISH: (case-sensitive) or holds the marker; else an ASK when HasAskText matches (the scan's rule for an OPEN PR).
#   An ask is dated by its newest edit (updated_at, as the scan does) and is HANDLED only by an owner ANSWER issue comment strictly newer than it that NAMES it (its comment id or URL, or a quoted line only it carries);
#   an answer that names nothing resolves the one ask that stood when it was posted (created before it, edits ignored) only when exactly one stood and that ask was not edited after it (two or more stay open; a quoted line two asks share is ambiguous); an answer that names an id
#   that is no ask here resolves nothing. An ACK inside a review thread answers nothing (scan rule). See Get-UnhandledAsks.
#   Only owner-account rows count. A comment edited into an ask after its first sight still counts for -AssertNoUnhandled; the wake line is deduped by comment id + updated_at (once per revision).
# Output (stdout, one typed line each):
#   WATCH pass=<n> at=<utc> repo=<slug> prs=<polled>
#   NEWASK pr=<n> branch=<head> src=<issue|review> comment=<id> created=<utc> updated=<utc>      (new, unhandled, first seen now)
#   UNKNOWN pr=<n|-> reason=<why>                                                              (a failed or unreadable call is never "no asks")
#   WATCH_DONE new=<n> unknown=<n> unhandled=<n> calls=<n> not_modified=<n>
#   -AssertNoUnhandled: UNHANDLED pr=<n> src=<issue|review> comment=<id> ask_utc=<utc> ... then ASSERT pr=<n> unhandled=<k> unknown=<u>
# Exit: 0 clean | 10 new ask(s) (watch) or unhandled ask(s) (assert) | 20 anything UNKNOWN (wins over 10) | 2 refused start (state file inside the worktree).
# Every gh call is bounded (-GhTimeoutSec, process tree killed on overrun). ASCII only, PowerShell 7.
# -FixtureDir test seam: <key>.resp.txt holds the raw `gh api -i` text for key open-prs | issues-<n> | pulls-<n> (page N>1: <key>.p<N>); absent or FAIL = a failed call; requests are logged to requests.log.
param(
    [Parameter(Mandatory = $true)][string]$StateFile,
    [string]$Repo,
    [string]$OwnerLogin,
    [string[]]$BranchPrefix = @('product/'),
    [int]$AssertNoUnhandled = 0,
    [switch]$Loop,
    [int]$IntervalSec = 30,
    [int]$MaxPasses = 0,
    [string]$AckMarker = 'mlvapp-factory-ack',
    [string]$ScanScript = (Join-Path $PSScriptRoot 'cos-open-ask-scan.ps1'),
    [string]$FixtureDir = '',
    [string]$GhExe = 'gh',
    [int]$GhTimeoutSec = 60,
    [int]$Concurrency = 8,
    [int]$MaxPages = 10,
    [string]$ProfilePath = (Join-Path $PSScriptRoot 'hub-profile.json')
)
$ErrorActionPreference = 'Continue'
$inv = [Globalization.CultureInfo]::InvariantCulture
$assertMode = $PSBoundParameters.ContainsKey('AssertNoUnhandled')

# ---------------------------------------------------------------- the state file must live outside the worktree
$repoRoot = $null
for ($d = [IO.DirectoryInfo]::new($PSScriptRoot); $null -ne $d; $d = $d.Parent) {
    if (Test-Path -LiteralPath (Join-Path $d.FullName '.git')) { $repoRoot = $d.FullName; break }
}
$stateFull = [IO.Path]::GetFullPath($StateFile)
if ($repoRoot) {
    $rootWithSep = $repoRoot.TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
    if ($stateFull.StartsWith($rootWithSep, [StringComparison]::OrdinalIgnoreCase)) {
        Write-Output "ERROR state-file-inside-worktree state=$stateFull worktree=$repoRoot (pass a path under .claude-state of the board, never inside a worktree)"
        exit 2
    }
}

# ---------------------------------------------------------------- profile-backed parameters
if (-not $Repo -or -not $OwnerLogin) {
    try {
        Import-Module (Join-Path $PSScriptRoot 'HubProfile.psm1') -Force -ErrorAction Stop
        $hubProfile = Get-HubProfile -Path $ProfilePath
        if (-not $Repo) { $Repo = [string]$hubProfile.repoSlug }
        if (-not $OwnerLogin) { $OwnerLogin = [string]$hubProfile.ownerLogin }
    } catch {
        Write-Output "UNKNOWN pr=- reason=hub-profile-unreadable path=$ProfilePath"
        Write-Output 'WATCH_DONE new=0 unknown=1 unhandled=0 calls=0 not_modified=0'
        exit 20
    }
}

# ---------------------------------------------------------------- the ask test is the scan's own function
$askLoaded = $false
try {
    $tok = $null; $perr = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($ScanScript, [ref]$tok, [ref]$perr)
    $fn = $ast.Find({ param($a) $a -is [Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -eq 'HasAskText' }, $true)
    if ($fn) { . ([scriptblock]::Create($fn.Extent.Text)); $askLoaded = $true }
} catch { $askLoaded = $false }
if (-not $askLoaded) {
    Write-Output "UNKNOWN pr=- reason=ask-detector-missing scan=$ScanScript"
    Write-Output 'WATCH_DONE new=0 unknown=1 unhandled=0 calls=0 not_modified=0'
    exit 20
}

# ---------------------------------------------------------------- helpers
function ToUtc($v) {
    if ($null -eq $v) { return $null }
    try {
        $s = ([string]$v).Trim()
        if ($s -eq '') { return $null }
        return [datetimeoffset]::Parse($s, $inv, ([Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal))
    } catch { return $null }
}
function Fmt($d) { if ($null -eq $d) { 'UNKNOWN' } else { $d.UtcDateTime.ToString("yyyy-MM-dd'T'HH:mm:ss'Z'", $inv) } }

# One gh process, bounded; the whole process tree is killed on overrun.
function Start-GhProcess([string[]]$GhArgs) {
    $h = [pscustomobject]@{ p = $null; out = $null; err = $null; sw = [Diagnostics.Stopwatch]::StartNew(); res = $null }
    try {
        $psi = [Diagnostics.ProcessStartInfo]::new($GhExe)
        foreach ($a in $GhArgs) { $psi.ArgumentList.Add($a) }
        $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false
        $psi.StandardOutputEncoding = [Text.Encoding]::UTF8; $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
        $h.p = [Diagnostics.Process]::Start($psi)
        $h.out = $h.p.StandardOutput.ReadToEndAsync(); $h.err = $h.p.StandardError.ReadToEndAsync()
    } catch { $h.res = [pscustomobject]@{ text = ''; err = "EXEC_ERROR $($_.Exception.Message)" } }
    return $h
}
function Step-GhProcess($H) {
    if ($null -ne $H.res) { return $true }
    if ($H.p.HasExited) {
        $H.p.WaitForExit()
        # the pipes are read under a bound too: a grandchild that kept them open must not hang the pass
        if (-not ($H.out.Wait(10000) -and $H.err.Wait(10000))) {
            try { $H.p.Kill($true) } catch {}
            $H.res = [pscustomobject]@{ text = ''; err = 'READ_TIMEOUT 10s' }
            return $true
        }
        $H.res = [pscustomobject]@{ text = [string]$H.out.Result; err = [string]$H.err.Result }
        return $true
    }
    if ($H.sw.Elapsed.TotalSeconds -gt $GhTimeoutSec) {
        try { $H.p.Kill($true) } catch {}
        $H.res = [pscustomobject]@{ text = ''; err = "TIMEOUT ${GhTimeoutSec}s" }
        return $true
    }
    return $false
}

# A raw `gh api -i` answer -> @{ kind = ok | notmod | fail; etag; link; body; err }. The status line decides; the exit code is never read (gh exits 1 on a 304).
function Read-GhAnswer($Res) {
    $text = [string]$Res.text
    if ($text.Trim() -eq '' -or $text.Trim() -eq 'FAIL') {
        $e = ([string]$Res.err).Trim() -replace '\s+', ' '
        return @{ kind = 'fail'; err = $(if ($e) { $e } else { 'unreadable' }) }
    }
    $m = [regex]::Match($text, '\r?\n\r?\n')
    $head = if ($m.Success) { $text.Substring(0, $m.Index) } else { $text }
    $body = if ($m.Success) { $text.Substring($m.Index + $m.Length) } else { '' }
    $lines = $head -split '\r?\n'
    $sm = [regex]::Match($lines[0], '^HTTP/\S+\s+(\d{3})')
    if (-not $sm.Success) { return @{ kind = 'fail'; err = 'no-status-line' } }
    $hdr = @{}
    foreach ($l in ($lines | Select-Object -Skip 1)) {
        $hm = [regex]::Match($l, '^([^:\s]+)\s*:\s*(.*?)\s*$')
        if ($hm.Success) { $hdr[$hm.Groups[1].Value.ToLowerInvariant()] = $hm.Groups[2].Value }
    }
    $etag = if ($hdr.ContainsKey('etag')) { [string]$hdr['etag'] } else { '' }
    $link = if ($hdr.ContainsKey('link')) { [string]$hdr['link'] } else { '' }
    $status = [int]$sm.Groups[1].Value
    if ($status -eq 304) { return @{ kind = 'notmod'; etag = $etag; link = $link; body = ''; err = '' } }
    if ($status -eq 200) { return @{ kind = 'ok'; etag = $etag; link = $link; body = $body; err = '' } }
    return @{ kind = 'fail'; err = "http-$status" }
}

# Request descriptor: key (fixture name / label), endpoint path (with its own query), page, etag to send.
function New-Req([string]$Key, [string]$Endpoint, [int]$Page, [string]$Etag) {
    $sep = if ($Endpoint.Contains('?')) { '&' } else { '?' }
    $a = [Collections.Generic.List[string]]::new()
    $a.Add('api'); $a.Add('-i')
    if ($Etag) { $a.Add('-H'); $a.Add("If-None-Match: $Etag") }
    $a.Add("$Endpoint${sep}per_page=100&page=$Page")
    return @{ key = $Key; endpoint = $Endpoint; page = $Page; etag = $Etag; args = $a.ToArray() }
}
$script:calls = 0; $script:notmod = 0
function Invoke-Reqs([object[]]$Reqs) {
    # returns hashtable "<key>#<page>" -> answer
    $answers = @{}
    $script:calls += @($Reqs).Count
    if ($FixtureDir) {
        foreach ($r in $Reqs) {
            $inm = if ($r.etag) { $r.etag } else { '-' }
            [IO.File]::AppendAllText((Join-Path $FixtureDir 'requests.log'), "GET $($r.key) page=$($r.page) inm=$inm`n")
            $name = if ($r.page -gt 1) { "$($r.key).p$($r.page)" } else { $r.key }
            $f = Join-Path $FixtureDir "$name.resp.txt"
            $res = if (Test-Path -LiteralPath $f) { [pscustomobject]@{ text = [IO.File]::ReadAllText($f, [Text.Encoding]::UTF8); err = '' } } else { [pscustomobject]@{ text = ''; err = 'fixture-missing' } }
            $answers["$($r.key)#$($r.page)"] = Read-GhAnswer $res
        }
    } else {
        $queue = [Collections.Generic.Queue[object]]::new(); foreach ($r in $Reqs) { $queue.Enqueue($r) }
        $active = [Collections.Generic.List[object]]::new()
        while ($queue.Count -gt 0 -or $active.Count -gt 0) {
            while ($active.Count -lt [Math]::Max(1, $Concurrency) -and $queue.Count -gt 0) {
                $r = $queue.Dequeue()
                $active.Add(@{ req = $r; h = (Start-GhProcess $r.args) })
            }
            foreach ($a in @($active)) {
                if (Step-GhProcess $a.h) {
                    $answers["$($a.req.key)#$($a.req.page)"] = Read-GhAnswer $a.h.res
                    [void]$active.Remove($a)
                }
            }
            if ($active.Count -gt 0) { Start-Sleep -Milliseconds 15 }
        }
    }
    foreach ($k in $answers.Keys) { if ($answers[$k].kind -eq 'notmod') { $script:notmod++ } }
    return $answers
}

function Test-NextLink([string]$Link) { return [bool]($Link -and $Link -match '<[^>]*>\s*;\s*rel="next"') }

# Parse a page body to a list of rows; $null = unparsable (an error object, a bare value, a non-array).
function ConvertTo-RowList([string]$Body) {
    try {
        $v = ConvertFrom-Json -InputObject $Body -NoEnumerate -DateKind String -ErrorAction Stop
    } catch { return $null }
    if ($v -isnot [array]) { return $null }
    $rows = [Collections.Generic.List[object]]::new()
    foreach ($r in $v) {
        if ($r -isnot [pscustomobject]) { return $null }
        $rows.Add($r)
    }
    return , $rows
}

# Resolve one endpoint from its page-1 answer: follows `next` pages (unconditionally) up to -MaxPages.
# Returns @{ kind = ok | notmod | fail; rows; etag; multipage; err }.
function Resolve-Endpoint($Req, $First, [scriptblock]$ParseRows) {
    if ($First.kind -eq 'fail') { return @{ kind = 'fail'; err = $First.err } }
    if ($First.kind -eq 'notmod') { return @{ kind = 'notmod'; etag = $Req.etag } }
    $all = [Collections.Generic.List[object]]::new()
    $rows = & $ParseRows $First.body
    if ($null -eq $rows) { return @{ kind = 'fail'; err = 'unparsable'; unparsable = $true } }
    foreach ($r in $rows) { $all.Add($r) }
    $link = $First.link; $page = 1; $multi = $false
    while (Test-NextLink $link) {
        $multi = $true
        $page++
        if ($page -gt $MaxPages) { return @{ kind = 'fail'; err = "more-than-$MaxPages-pages" } }
        $rq = New-Req $Req.key $Req.endpoint $page ''
        $ans = (Invoke-Reqs @($rq))["$($Req.key)#$page"]
        if ($ans.kind -ne 'ok') { return @{ kind = 'fail'; err = "page-$page-$($ans.kind)-$($ans.err)" } }
        $more = & $ParseRows $ans.body
        if ($null -eq $more) { return @{ kind = 'fail'; err = "page-$page-unparsable"; unparsable = $true } }
        foreach ($r in $more) { $all.Add($r) }
        $link = $ans.link
    }
    return @{ kind = 'ok'; rows = $all; etag = $(if ($multi) { '' } else { $First.etag }); multipage = $multi }
}

# ---------------------------------------------------------------- reply targeting (Dot pr-1072 blocker)
# A reply names the ask it answers by comment id or URL (#issuecomment-<id>, #discussion_r<id>, /comments/<id>, "comment <id>" with 6+ digits) or by quoting one of its lines.
function Get-NamedCommentIds([string]$Body) {
    $ids = [Collections.Generic.List[string]]::new()
    foreach ($pat in @('(?i)issuecomment-(\d+)', '(?i)discussion_r(\d+)', '(?i)/comments/(\d+)', '(?i)\bcomment(?:\s+id)?\s*[:#=]?\s*(\d{6,})\b')) {
        foreach ($m in [regex]::Matches($Body, $pat)) { $v = $m.Groups[1].Value; if (-not $ids.Contains($v)) { $ids.Add($v) } }
    }
    return $ids.ToArray()
}
# Hashes of the comment's lines (>= 20 chars once lower-cased and whitespace-collapsed): its own lines when -Quoted is $false, the lines it quotes ("> ..." with the quote marks removed) when $true.
function Get-LineHashes([string]$Body, [bool]$Quoted) {
    $hs = [Collections.Generic.List[string]]::new()
    foreach ($ln in ($Body -split '\r?\n')) {
        $t = $ln.TrimStart()
        $isQuote = $t.StartsWith('>')
        if ($isQuote -ne $Quoted) { continue }
        if ($isQuote) { $t = $t -replace '^(?:>\s*)+', '' }
        $s = ($t.ToLowerInvariant() -replace '\s+', ' ').Trim()
        if ($s.Length -lt 20) { continue }
        if ($s.Length -gt 160) { $s = $s.Substring(0, 160) }
        $h = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($s))).Substring(0, 16).ToLowerInvariant()
        if (-not $hs.Contains($h) -and $hs.Count -lt 40) { $hs.Add($h) }
    }
    return $hs.ToArray()
}
# The asks of one PR that no owner reply has resolved, issue asks first, then review asks (both modes read this one function).
# A reply resolves an ask only when it is NEWER than the ask's last edit (strict) and either
#   - names it (a comment id / URL in the reply, or a quoted line that only that ask carries): then it resolves exactly the asks it names, and one that names no ask here resolves nothing; or
#   - names nothing: then it resolves the one ask that stood when it was posted (created before it; asks answered earlier or posted after it do not stand; a later edit does not remove an ask from the set it saw), and only when exactly one stood and its revision is not newer than the reply; with two or more it resolves none, and an edit of B never lets the old reply transfer to A (Dot r2 B2).
# A quoted line that two asks share names neither (ambiguous). Every doubt keeps the ask open: a wake is cheap, a silence is not. Review-thread replies answer nothing (the scan's rule).
function Get-UnhandledAsks($IssueRows, $PullRows) {
    $asks = [Collections.Generic.List[object]]::new()
    foreach ($c in @($IssueRows)) { if ($c.kind -eq 'ask') { $asks.Add(@{ src = 'issue'; row = $c; made = (ToUtc $c.created); at = (ToUtc $c.updated); done = $false }) } }
    foreach ($c in @($PullRows)) { if ($c.kind -eq 'ask') { $asks.Add(@{ src = 'review'; row = $c; made = (ToUtc $c.created); at = (ToUtc $c.updated); done = $false }) } }
    $carriers = @{}
    foreach ($a in $asks) { foreach ($h in @($a.row.qh)) { if ($h) { if (-not $carriers.ContainsKey([string]$h)) { $carriers[[string]$h] = [Collections.Generic.List[object]]::new() }; $carriers[[string]$h].Add($a) } } }
    $answers = @(@($IssueRows) | Where-Object { $_.kind -eq 'answer' } | Sort-Object { ToUtc $_.created }, { $_.id })
    foreach ($r in $answers) {
        $at = ToUtc $r.created
        $named = [Collections.Generic.List[object]]::new()
        $targeted = $false
        foreach ($t in @($r.ids)) {
            if (-not $t) { continue }
            $targeted = $true
            foreach ($a in $asks) { if ([string]$a.row.id -eq [string]$t -and -not $named.Contains($a)) { $named.Add($a) } }
        }
        foreach ($h in @($r.qh)) {
            if (-not $h -or -not $carriers.ContainsKey([string]$h)) { continue }
            $targeted = $true
            if ($carriers[[string]$h].Count -eq 1 -and -not $named.Contains($carriers[[string]$h][0])) { $named.Add($carriers[[string]$h][0]) }
        }
        if ($targeted) {
            foreach ($a in $named) { if ($a.at -lt $at) { $a.done = $true } }
        } else {
            # The asks that STOOD when this reply was posted are the ones that already existed then (created before it), whatever their later edits: an ask edited after the reply
            # still counted as one of the asks the reply saw. Counting by the ask's current updated time let an edit of B make A look like the sole ask (Dot r2 B2).
            $standing = @($asks | Where-Object { -not $_.done -and $_.made -lt $at })
            # the reply answers the one standing ask only for the revision it saw: an edit after the reply keeps that ask open (the old reply never answers the new revision)
            if ($standing.Count -eq 1 -and $standing[0].at -lt $at) { $standing[0].done = $true }
        }
    }
    return @($asks | Where-Object { -not $_.done })
}

# ---------------------------------------------------------------- comment rows -> compact owner rows (no text is kept)
# kind: answer (ACK: / DISTINGUISH: first, or the marker) beats ask (HasAskText, the scan's own test). A row with no id or no usable time is unparsable.
function ConvertTo-OwnerRows($Rows) {
    $byId = @{}
    foreach ($c in $Rows) {
        $id = ''
        if ($c.PSObject.Properties['id'] -and $null -ne $c.id) { $id = [string]$c.id }
        if (-not $id) { return $null }
        $created = if ($c.PSObject.Properties['created_at']) { ToUtc $c.created_at } else { $null }
        if ($null -eq $created) { return $null }
        $updated = $created
        if ($c.PSObject.Properties['updated_at'] -and $null -ne $c.updated_at -and ([string]$c.updated_at).Trim() -ne '') {
            $u = ToUtc $c.updated_at
            if ($null -eq $u) { return $null }
            if ($u -gt $created) { $updated = $u }
        }
        $login = ''
        if ($c.PSObject.Properties['user'] -and $c.user -and $c.user.PSObject.Properties['login']) { $login = [string]$c.user.login }
        if ($login.Trim() -ine $OwnerLogin) { continue }
        $body = if ($c.PSObject.Properties['body'] -and $null -ne $c.body) { [string]$c.body } else { '' }
        $kind = ''
        # a GitHub quote reply opens with its "> ..." lines: they are skipped before the ACK: / DISTINGUISH: first-line test (the scan, the merge gate, does not skip them)
        if ($body -cmatch '^(?:[ \t]*>[^\r\n]*(?:\r?\n|$)|[ \t]*\r?\n)*\s*(ACK|DISTINGUISH):' -or $body.Contains($AckMarker, [StringComparison]::Ordinal)) { $kind = 'answer' }
        elseif (HasAskText $body) { $kind = 'ask' }
        if (-not $kind) { continue }
        $row = @{ id = $id; created = (Fmt $created); updated = (Fmt $updated); kind = $kind; ids = @(); qh = @() }
        # reply targeting keeps hashes and ids only, never text: an answer names the comment ids it addresses and hashes the lines it quotes; an ask hashes its own lines
        if ($kind -eq 'answer') { $row.ids = @(Get-NamedCommentIds $body); $row.qh = @(Get-LineHashes $body $true) }
        else { $row.qh = @(Get-LineHashes $body $false) }
        if (-not $byId.ContainsKey($id) -or (ToUtc $byId[$id].updated) -lt $updated) { $byId[$id] = $row }
    }
    return , @($byId.Values | Sort-Object { ToUtc $_.created }, { $_.id })
}
$ownerRowsParser = { param($b) ConvertTo-RowList $b }

# ---------------------------------------------------------------- state
function New-State { return @{ schema = 'pr-ask-etag-state.v1'; list = $null; prs = @{} } }
$stateWarn = ''
$state = New-State
if (Test-Path -LiteralPath $stateFull) {
    try {
        $loaded = ConvertFrom-Json -InputObject ([IO.File]::ReadAllText($stateFull, [Text.Encoding]::UTF8)) -AsHashtable -DateKind String -ErrorAction Stop
        if ($loaded -is [hashtable] -and $loaded['schema'] -eq 'pr-ask-etag-state.v1' -and $loaded['prs'] -is [hashtable]) { $state = $loaded }
        else { $stateWarn = 'state-unreadable not-a-state-file' }
    } catch { $stateWarn = 'state-unreadable not-json' }
}
function Save-State {
    if ($assertMode) { return $true }   # assert is read-only on the state: it never consumes a wake and never races the watcher's write
    try {
        $dir = Split-Path -Parent $stateFull
        if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        $tmp = "$stateFull.tmp-$PID"
        [IO.File]::WriteAllText($tmp, ($state | ConvertTo-Json -Depth 10), [Text.UTF8Encoding]::new($false))
        [IO.File]::Move($tmp, $stateFull, $true)
        return $true
    } catch { return $false }
}

function Get-CachedEntry($Entry) { if ($Entry -is [hashtable] -and $Entry.ContainsKey('rows') -and $null -ne $Entry['rows']) { return $Entry }; return $null }

# ---------------------------------------------------------------- one pass
function Invoke-Pass([int]$PassNo) {
    $out = [Collections.Generic.List[string]]::new()
    $new = 0; $unknown = 0; $unhandledTotal = 0
    $script:calls = 0; $script:notmod = 0
    if ($stateWarn -and $PassNo -eq 1 -and -not $assertMode) { $out.Add("UNKNOWN pr=- reason=$stateWarn path=$stateFull (started from an empty state; every open ask is re-evaluated)"); $unknown++ }

    # 1. open PR list (one conditional call)
    $listCache = Get-CachedEntry $state['list']
    $listReq = New-Req 'open-prs' "repos/$Repo/pulls?state=open" 1 $(if ($listCache -and $listCache['etag'] -and -not $listCache['multipage']) { [string]$listCache['etag'] } else { '' })
    $first = (Invoke-Reqs @($listReq))['open-prs#1']
    $listParser = { param($b) ConvertTo-RowList $b }
    $lr = Resolve-Endpoint $listReq $first $listParser
    $prs = $null
    if ($lr.kind -eq 'ok') {
        $prs = [Collections.Generic.List[object]]::new()
        foreach ($r in $lr.rows) {
            $ref = ''
            if ($r.PSObject.Properties['head'] -and $r.head -and $r.head.PSObject.Properties['ref']) { $ref = [string]$r.head.ref }
            if ($null -ne $r.number) { $prs.Add(@{ n = [int]$r.number; branch = $ref }) }
        }
        $state['list'] = @{ etag = $lr.etag; multipage = [bool]$lr.multipage; rows = @($prs) }
    } elseif ($lr.kind -eq 'notmod' -and $listCache) {
        $prs = @($listCache['rows'])
    } elseif ($lr.kind -eq 'notmod') {
        $out.Add('UNKNOWN pr=- reason=open-pr-list-not-modified-without-cache'); $unknown++
    } else {
        $out.Add("UNKNOWN pr=- reason=open-pr-list-$($lr.err)"); $unknown++
    }
    if ($null -eq $prs) {
        $out.Add("WATCH_DONE new=0 unknown=$unknown unhandled=0 calls=$($script:calls) not_modified=$($script:notmod)")
        return @{ lines = $out; new = 0; unknown = $unknown; unhandled = 0 }
    }

    # 2. targets
    if ($assertMode) {
        $hit = @($prs | Where-Object { [int]$_.n -eq $AssertNoUnhandled })
        if ($hit.Count -eq 0) { $out.Add("UNKNOWN pr=$AssertNoUnhandled reason=pr-not-open"); $unknown++ }
        $targets = $hit
    } else {
        $targets = @($prs | Where-Object { $b = [string]$_.branch; @($BranchPrefix | Where-Object { $_ -and $b.StartsWith($_, [StringComparison]::Ordinal) }).Count -gt 0 })
        $out.Add("WATCH pass=$PassNo at=$(Fmt ([datetimeoffset]::UtcNow)) repo=$Repo prs=$($targets.Count)")
    }

    # 3. page-1 calls for every target endpoint (conditional where a single-page cache exists), several at a time
    $reqs = [Collections.Generic.List[object]]::new()
    foreach ($t in $targets) {
        $pe = $state['prs'][[string]$t.n]
        foreach ($ep in @('issues', 'pulls')) {
            $cache = if ($pe -is [hashtable]) { Get-CachedEntry $pe[$ep] } else { $null }
            $etag = if ($cache -and $cache['etag'] -and -not $cache['multipage']) { [string]$cache['etag'] } else { '' }
            $reqs.Add((New-Req "$ep-$($t.n)" "repos/$Repo/$ep/$($t.n)/comments" 1 $etag))
        }
    }
    $answers = if ($reqs.Count -gt 0) { Invoke-Reqs @($reqs) } else { @{} }

    # 4. evaluate each PR
    foreach ($t in $targets) {
        $n = [int]$t.n
        if (-not $state['prs'].ContainsKey([string]$n) -or $state['prs'][[string]$n] -isnot [hashtable]) { $state['prs'][[string]$n] = @{ issues = $null; pulls = $null; emitted = @{} } }
        $pe = $state['prs'][[string]$n]
        if ($pe['emitted'] -isnot [hashtable]) { $pe['emitted'] = @{} }
        $okAll = $true
        $owner = @{}
        foreach ($ep in @('issues', 'pulls')) {
            $req = $reqs | Where-Object { $_.key -eq "$ep-$n" } | Select-Object -First 1
            $res = Resolve-Endpoint $req $answers["$ep-$n#1"] $ownerRowsParser
            $cache = Get-CachedEntry $pe[$ep]
            if ($res.kind -eq 'ok') {
                $rowsOwner = ConvertTo-OwnerRows $res.rows
                if ($null -eq $rowsOwner) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable endpoint=$ep"); $unknown++; $okAll = $false; continue }
                $pe[$ep] = @{ etag = $res.etag; multipage = [bool]$res.multipage; rows = @($rowsOwner) }
                $owner[$ep] = @($rowsOwner)
            } elseif ($res.kind -eq 'notmod') {
                if ($null -eq $cache) { $out.Add("UNKNOWN pr=$n reason=not-modified-without-cache endpoint=$ep"); $unknown++; $okAll = $false; continue }
                $owner[$ep] = @($cache['rows'])
            } elseif ($res.unparsable) {
                $out.Add("UNKNOWN pr=$n reason=comments-unparsable endpoint=$ep"); $unknown++; $okAll = $false
            } else {
                $out.Add("UNKNOWN pr=$n reason=gh-failed endpoint=$ep $($res.err)"); $unknown++; $okAll = $false
            }
        }
        if (-not $okAll) { continue }
        # handled = a later owner ANSWER issue comment that names the ask, or the one untargeted ACK that can only mean it (Get-UnhandledAsks); asks from either endpoint
        foreach ($a in (Get-UnhandledAsks $owner['issues'] $owner['pulls'])) {
            $askUtc = ToUtc $a.row.updated
            $unhandledTotal++
            if ($assertMode) { $out.Add("UNHANDLED pr=$n src=$($a.src) comment=$($a.row.id) ask_utc=$(Fmt $askUtc)"); continue }
            # wake dedupe = comment id + revision (updated_at): an ask edited after its wake wakes once more per edit
            $ekey = "$($a.src):$($a.row.id)@$([string]$a.row.updated)"
            if ($pe['emitted'].ContainsKey($ekey)) { continue }
            $pe['emitted'][$ekey] = [string]$a.row.updated
            $new++
            $out.Add("NEWASK pr=$n branch=$($t.branch) src=$($a.src) comment=$($a.row.id) created=$($a.row.created) updated=$($a.row.updated)")
        }
    }

    # 5. forget PRs that are no longer open (the list was read this pass)
    if (-not $assertMode) {
        $openSet = @{}; foreach ($p in $prs) { $openSet[[string]$p.n] = $true }
        foreach ($k in @($state['prs'].Keys)) { if (-not $openSet.ContainsKey($k)) { $state['prs'].Remove($k) } }
    }
    if ($assertMode) { $out.Add("ASSERT pr=$AssertNoUnhandled unhandled=$unhandledTotal unknown=$unknown") }
    else { $out.Add("WATCH_DONE new=$new unknown=$unknown unhandled=$unhandledTotal calls=$($script:calls) not_modified=$($script:notmod)") }
    return @{ lines = $out; new = $new; unknown = $unknown; unhandled = $unhandledTotal }
}

# ---------------------------------------------------------------- main
$worst = 0; $pass = 0
while ($true) {
    $pass++
    $r = Invoke-Pass $pass
    foreach ($l in $r.lines) { Write-Output $l }
    # a state that cannot be saved loses the dedupe and the etags: say so (UNKNOWN, exit 20), never carry on silently
    if (-not (Save-State)) { Write-Output "UNKNOWN pr=- reason=state-write-failed path=$stateFull"; $r.unknown++ }
    $code = if ($r.unknown -gt 0) { 20 } elseif ($r.new -gt 0 -or ($assertMode -and $r.unhandled -gt 0)) { 10 } else { 0 }
    if ($code -gt $worst) { $worst = $code }
    if ($assertMode -or -not $Loop) { break }
    if ($MaxPasses -gt 0 -and $pass -ge $MaxPasses) { break }
    if ($IntervalSec -gt 0) { Start-Sleep -Seconds $IntervalSec }
}
exit $worst
