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
#   Only owner-account rows count. A comment edited into an ask after its first sight still counts for -AssertNoUnhandled; the wake line is deduped by comment id + updated_at + a body
#   digest (once per revision, at least once while the ask stays unhandled: a wake is saved 'pending' before it is printed and 'delivered' after).
#   History doubt keeps asks open: a comment edited (or deleted, once a warm pass saw it) after a reply may have been an ask when the reply was posted; a time in the reply's own second
#   may be before or after it. LIMITS: a comment deleted before the watcher first saw it leaves no trace; a descendant of gh that outlives its exited parent may survive the kill.
# Output (stdout, one typed line each):
#   WATCH pass=<n> at=<utc> repo=<slug> prs=<polled>
#   NEWASK pr=<n> branch=<head> src=<issue|review> comment=<id> created=<utc> updated=<utc>      (new, unhandled, first seen now)
#   UNKNOWN pr=<n|-> reason=<why>                                                              (a failed or unreadable call is never "no asks")
#   WATCH_DONE new=<n> unknown=<n> unhandled=<n> calls=<n> not_modified=<n>                       (last line of a watch pass; WARN state-delivered-mark-not-saved may follow it)
#   -AssertNoUnhandled: UNHANDLED pr=<n> src=<issue|review> comment=<id> ask_utc=<utc> ... then ASSERT pr=<n> unhandled=<k> unknown=<u>
# Exit: 0 clean | 10 new ask(s) (watch) or unhandled ask(s) (assert) | 20 anything UNKNOWN (wins over 10) | 2 refused start (state file inside the worktree, or the fixture log).
# Every gh call is bounded (-GhTimeoutSec 1..3600, process tree killed on overrun); -MaxPages 1..100, -Concurrency 1..64. ASCII only, PowerShell 7.5+ (refused by name below it).
# -FixtureDir test seam: <key>.resp.txt holds the raw `gh api -i` text for key open-prs | issues-<n> | pulls-<n> (page N>1: <key>.p<N>); absent or FAIL = a failed call; requests are logged to requests.log.
#   The k-th request (k >= 2, counted per pass) of one name reads <name>.r<k>.resp.txt when that file exists, so a fixture can change between two reads of the same page.
# A multi-page endpoint is read twice and trusted only when the second read starts with the rows (id + updated_at) of the first (a deletion between page reads shifts a comment off both pages);
# every issues endpoint is read completely, all its pages, before the first review endpoint. A line the owner QUOTES ("> ...") is never read for ids, URLs or the marker: it hashes to a
# line and, when it holds a comment link, marks the reply as targeted without naming an ask. A 304 is trusted only when its ETag (if it has one) is the one that was sent.
param(
    [Parameter(Mandatory = $true)][string]$StateFile,
    [string]$Repo,
    [string]$OwnerLogin,
    [string[]]$BranchPrefix = @('product/'),
    [int]$AssertNoUnhandled = 0,
    [switch]$Loop,
    [ValidateRange(0, 86400)][int]$IntervalSec = 30,
    [ValidateRange(0, 2147483647)][int]$MaxPasses = 0,
    [ValidateNotNullOrEmpty()][ValidatePattern('\S')][string]$AckMarker = 'mlvapp-factory-ack',
    [string]$ScanScript = (Join-Path $PSScriptRoot 'cos-open-ask-scan.ps1'),
    [string]$FixtureDir = '',
    [string]$GhExe = 'gh',
    [ValidateRange(1, 3600)][int]$GhTimeoutSec = 60,
    [ValidateRange(1, 64)][int]$Concurrency = 8,
    [ValidateRange(1, 100)][int]$MaxPages = 10,
    [string]$ProfilePath = (Join-Path $PSScriptRoot 'hub-profile.json')
)
$ErrorActionPreference = 'Continue'
$inv = [Globalization.CultureInfo]::InvariantCulture
$assertMode = $PSBoundParameters.ContainsKey('AssertNoUnhandled')
# An early stop prints the one typed summary of its mode (A19): ASSERT for -AssertNoUnhandled, WATCH_DONE otherwise.
function Stop-Early([string]$Line, [int]$Code = 20) {
    Write-Output $Line
    if ($assertMode) { Write-Output "ASSERT pr=$AssertNoUnhandled unhandled=0 unknown=1" }
    else { Write-Output 'WATCH_DONE new=0 unknown=1 unhandled=0 calls=0 not_modified=0' }
    exit $Code
}
# ConvertFrom-Json -DateKind (every response and the state file) needs PowerShell 7.5 (A15): an older host is refused by name, never read as unparsable responses.
if ($PSVersionTable.PSVersion -lt [version]'7.5') { Stop-Early "UNKNOWN pr=- reason=powershell-7.5-required version=$($PSVersionTable.PSVersion)" }

# ---------------------------------------------------------------- the state file must live outside the worktree
# Compared by PHYSICAL location: every existing link or junction in either path is replaced by its final target, so an alias into the worktree is still inside it (A14).
# \\?\C:\x and \\.\C:\x name C:\x, and \\?\UNC\h\s\x names \\h\s\x: the extended spellings are folded to the plain one, so a prefix test sees one place under every spelling (pass 5 A4).
function Get-PlainFullPath([string]$Path) {
    $full = [IO.Path]::GetFullPath($Path)
    if ($full.StartsWith('\\?\UNC\', [StringComparison]::OrdinalIgnoreCase)) { return '\\' + $full.Substring(8) }
    if ($full.StartsWith('\\?\', [StringComparison]::Ordinal) -or $full.StartsWith('\\.\', [StringComparison]::Ordinal)) { return $full.Substring(4) }
    return $full
}
function Resolve-RealPath([string]$Path) {
    $full = Get-PlainFullPath $Path
    $root = [IO.Path]::GetPathRoot($full)
    $cur = $root
    foreach ($part in ($full.Substring($root.Length) -split '[\\/]' | Where-Object { $_ })) {
        $next = Join-Path $cur $part
        if (Test-Path -LiteralPath $next) {
            $info = Get-Item -LiteralPath $next -Force
            if ($info.LinkTarget) {
                try { $t = $info.ResolveLinkTarget($true); if ($t) { $next = $t.FullName } } catch {}
            }
        }
        $cur = $next
    }
    return $cur
}
$repoRoot = $null
for ($d = [IO.DirectoryInfo]::new($PSScriptRoot); $null -ne $d; $d = $d.Parent) {
    if (Test-Path -LiteralPath (Join-Path $d.FullName '.git')) { $repoRoot = $d.FullName; break }
}
$stateFull = Get-PlainFullPath $StateFile
if ($repoRoot) {
    $rootWithSep = (Resolve-RealPath $repoRoot).TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
    if ((Resolve-RealPath $stateFull).StartsWith($rootWithSep, [StringComparison]::OrdinalIgnoreCase) -or $stateFull.StartsWith($rootWithSep, [StringComparison]::OrdinalIgnoreCase)) {
        Write-Output "ERROR state-file-inside-worktree state=$stateFull worktree=$repoRoot (pass a path under .claude-state of the board, never inside a worktree)"
        exit 2
    }
}
# From here on the state is read, locked and written at its PHYSICAL path, so an alias (a symlink to the same file) shares one lock and one file (A11).
$stateFull = Resolve-RealPath $stateFull
# The fixture seam logs every request to <FixtureDir>\requests.log: a state file there would be written by assert too (A21).
if ($FixtureDir -and [string]::Equals($stateFull, (Resolve-RealPath (Join-Path $FixtureDir 'requests.log')), [StringComparison]::OrdinalIgnoreCase)) {
    Write-Output "ERROR state-file-is-the-fixture-request-log state=$stateFull"
    exit 2
}

# One watcher per state file (A9): an exclusive lock held for the life of the process. Assert mode is read-only on the state and takes none.
$lockStream = $null
if (-not $assertMode) {
    try {
        $lockDir = Split-Path -Parent $stateFull
        if ($lockDir -and -not (Test-Path -LiteralPath $lockDir)) { New-Item -ItemType Directory -Path $lockDir -Force | Out-Null }
        $lockStream = [IO.File]::Open("$stateFull.lock", [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
    } catch {
        Stop-Early "UNKNOWN pr=- reason=state-locked path=$stateFull.lock (another watcher holds this state file, or it cannot be locked)"
    }
}

# ---------------------------------------------------------------- profile-backed parameters
if (-not $Repo -or -not $OwnerLogin) {
    try {
        Import-Module (Join-Path $PSScriptRoot 'HubProfile.psm1') -Force -ErrorAction Stop
        $hubProfile = Get-HubProfile -Path $ProfilePath
        # a profile value must BE a string: a JSON true is not the login "True" (pass 5 A13; HubProfile.psm1 itself still accepts it, OPEN there)
        if (-not $Repo) { if ($hubProfile.repoSlug -isnot [string]) { throw 'repoSlug is not a string' }; $Repo = [string]$hubProfile.repoSlug }
        if (-not $OwnerLogin) { if ($hubProfile.ownerLogin -isnot [string]) { throw 'ownerLogin is not a string' }; $OwnerLogin = [string]$hubProfile.ownerLogin }
    } catch {
        Stop-Early "UNKNOWN pr=- reason=hub-profile-unreadable path=$ProfilePath"
    }
}
# trimmed ONCE, so the cache binding and the row classifier read the same login (A5)
$OwnerLogin = ([string]$OwnerLogin).Trim()
$Repo = ([string]$Repo).Trim()
if (-not $OwnerLogin -or $Repo -notmatch '^[\w.-]+/[\w.-]+$') { Stop-Early "UNKNOWN pr=- reason=repo-or-owner-missing repo=$Repo" }

# ---------------------------------------------------------------- the ask test is the scan's own function
# Before it is compiled, the function must parse with no error and pass the AST allowlist (A14): only -split / -match / -and / -or / -not, foreach, if, return,
# literals and variables. A CommandAst, a method call, a type literal, an expandable string, a script block or an assignment is refused, so the compiled text runs nothing.
function Test-AskFunctionAst($Fn) {
    $allowedTypes = @('FunctionDefinitionAst', 'ScriptBlockAst', 'ParamBlockAst', 'ParameterAst', 'TypeConstraintAst', 'NamedBlockAst', 'StatementBlockAst', 'ForEachStatementAst',
        'IfStatementAst', 'ReturnStatementAst', 'PipelineAst', 'CommandExpressionAst', 'ParenExpressionAst', 'VariableExpressionAst', 'StringConstantExpressionAst', 'ConstantExpressionAst')
    foreach ($n in $Fn.FindAll({ $true }, $true)) {
        $t = $n.GetType().Name
        if ($t -eq 'BinaryExpressionAst') { if (@('Isplit', 'Split', 'Imatch', 'Cmatch', 'Match', 'And', 'Or') -notcontains [string]$n.Operator) { return $false } }
        elseif ($t -eq 'UnaryExpressionAst') { if ([string]$n.TokenKind -ne 'Not') { return $false } }
        elseif ($allowedTypes -notcontains $t) { return $false }
    }
    return $true
}
$askLoaded = $false
try {
    $tok = $null; $perr = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($ScanScript, [ref]$tok, [ref]$perr)
    # exactly ONE definition: with two, the first (the one extracted) and the last (the one a normal run leaves in scope) could differ (pass 6 A12)
    $fns = @($ast.FindAll({ param($a) $a -is [Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -eq 'HasAskText' }, $true))
    $fn = if ($fns.Count -eq 1) { $fns[0] } else { $null }
    if ($fn -and @($perr).Count -eq 0 -and (Test-AskFunctionAst $fn)) {
        $askFnText = [string]$fn.Extent.Text
        . ([scriptblock]::Create($fn.Extent.Text))
        $askLoaded = $true
    }
} catch { $askLoaded = $false }
if (-not $askLoaded) { Stop-Early "UNKNOWN pr=- reason=ask-detector-missing scan=$ScanScript (absent, unparsable, or outside the AST allowlist)" }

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
    $h = [pscustomobject]@{ p = $null; out = $null; err = $null; sw = [Diagnostics.Stopwatch]::StartNew(); res = $null; killAt = $null; rootGone = $false; treeKilled = $false }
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
# Kill the process tree WITHOUT waiting (r6 B7): every overdue call is cut off on the loop turn that sees it overdue, so no call waits behind another call's cleanup. The kill is then
# CONFIRMED on later turns by Step-GhProcess (root gone, or a fixed 100 ms grace from the kill, which adds ' kill-unconfirmed'), never by a blocking wait here.
# LIMIT (A10): when the root has already exited, Kill($true) can no longer find its descendants (Windows keeps no parent link to walk), so a descendant still holding a pipe may survive.
# A tree kill that threw and fell back to the root alone (A13) may leave descendants alive just the same. In both cases the error says descendant-may-survive.
function Request-GhKill($H) {
    $H.rootGone = $false
    try { $H.rootGone = [bool]$H.p.HasExited } catch {}
    $H.treeKilled = $false
    try { $H.p.Kill($true); $H.treeKilled = $true } catch {}
    try { if (-not $H.p.HasExited) { Stop-Process -Id $H.p.Id -Force -ErrorAction SilentlyContinue } } catch {}
    $H.killAt = $H.sw.Elapsed.TotalSeconds
}
# Never blocks: one call is bounded by -GhTimeoutSec on its own stopwatch, from its start to the moment its answer (exit AND both pipes) is seen complete. The stopwatch is read
# in the completed branch too, before the answer is accepted, so an answer seen after the bound is refused; the process's own start/exit clock is never used (A9).
# An overdue call is killed on the turn that sees it (Request-GhKill) and finishes on a later turn: once its root is gone, or 100 ms after the kill, whichever comes first.
function Step-GhProcess($H) {
    if ($null -ne $H.res) { return $true }
    if ($null -ne $H.killAt) {
        $rootExited = $false
        try { $rootExited = [bool]$H.p.HasExited } catch { $rootExited = $true }
        if (-not $rootExited -and ($H.sw.Elapsed.TotalSeconds - $H.killAt) -lt 0.1) { return $false }
        $suffix = ''
        if (-not $rootExited) { $suffix += ' kill-unconfirmed' }
        if ($H.rootGone -or -not $H.treeKilled) { $suffix += ' descendant-may-survive' }
        $H.res = [pscustomobject]@{ text = ''; err = "TIMEOUT ${GhTimeoutSec}s$suffix" }
        return $true
    }
    if ($H.p.HasExited -and $H.out.IsCompleted -and $H.err.IsCompleted) {
        # read AFTER completion was seen: the answer was complete no later than this reading, so a reading past the bound refuses it
        if ($H.sw.Elapsed.TotalSeconds -gt $GhTimeoutSec) { $H.res = [pscustomobject]@{ text = ''; err = "TIMEOUT ${GhTimeoutSec}s (answer completed late)" }; return $true }
        $H.res = [pscustomobject]@{ text = [string]$H.out.Result; err = [string]$H.err.Result }
        return $true
    }
    if ($H.sw.Elapsed.TotalSeconds -gt $GhTimeoutSec) { Request-GhKill $H }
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
    $sm = [regex]::Match($lines[0], '^HTTP/\S+\s+(\d{3})(?:\s|$)')   # exactly three digits: "2009" is no 200 (A6)
    if (-not $sm.Success) { return @{ kind = 'fail'; err = 'no-status-line' } }
    $hdr = @{}
    foreach ($l in ($lines | Select-Object -Skip 1)) {
        $hm = [regex]::Match($l, '^([^:\s]+)\s*:\s*(.*?)\s*$')
        if ($hm.Success) {
            # a repeated header is JOINED (RFC 9110 list form), never overwritten: a second Link line must not hide a rel="next" on the first (pass 3 A9)
            $hk = $hm.Groups[1].Value.ToLowerInvariant()
            $hdr[$hk] = if ($hdr.ContainsKey($hk)) { "$($hdr[$hk]), $($hm.Groups[2].Value)" } else { $hm.Groups[2].Value }
        }
    }
    $etag = if ($hdr.ContainsKey('etag')) { [string]$hdr['etag'] } else { '' }
    $link = if ($hdr.ContainsKey('link')) { [string]$hdr['link'] } else { '' }
    $status = [int]$sm.Groups[1].Value
    # hasEtag: an ETag line that is present but empty is a contradiction, not an omission (pass 5 A11)
    if ($status -eq 304) { return @{ kind = 'notmod'; etag = $etag; hasEtag = $hdr.ContainsKey('etag'); link = $link; body = ''; err = '' } }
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
$script:calls = 0; $script:notmod = 0; $script:fxSeen = @{}
function Invoke-Reqs([object[]]$Reqs) {
    # returns hashtable "<key>#<page>" -> answer
    $answers = @{}
    $script:calls += @($Reqs).Count
    if ($FixtureDir) {
        foreach ($r in $Reqs) {
            $inm = if ($r.etag) { $r.etag } else { '-' }
            [IO.File]::AppendAllText((Join-Path $FixtureDir 'requests.log'), "GET $($r.key) page=$($r.page) inm=$inm`n")
            $name = if ($r.page -gt 1) { "$($r.key).p$($r.page)" } else { $r.key }
            # the k-th request of one name (k >= 2) reads <name>.r<k>.resp.txt when it exists, so a fixture can change between two reads of the same page
            $script:fxSeen[$name] = 1 + [int]$script:fxSeen[$name]
            $f = Join-Path $FixtureDir "$name.r$($script:fxSeen[$name]).resp.txt"
            if ($script:fxSeen[$name] -lt 2 -or -not (Test-Path -LiteralPath $f)) { $f = Join-Path $FixtureDir "$name.resp.txt" }
            $res = if (Test-Path -LiteralPath $f) { [pscustomobject]@{ text = [IO.File]::ReadAllText($f, [Text.Encoding]::UTF8); err = '' } } else { [pscustomobject]@{ text = ''; err = 'fixture-missing' } }
            $answers["$($r.key)#$($r.page)"] = Read-GhAnswer $res
        }
    } else {
        $queue = [Collections.Generic.Queue[object]]::new(); foreach ($r in $Reqs) { $queue.Enqueue($r) }
        $active = [Collections.Generic.List[object]]::new()
        # one start per turn of the loop, and every active call is stepped between starts, so a slow start never delays the bound check of the calls already running (pass 3 A11).
        # LIMIT: Process.Start itself is synchronous; a start that stalls inside the OS cannot be cut short from this thread (the stall ends the call as TIMEOUT once it returns).
        while ($queue.Count -gt 0 -or $active.Count -gt 0) {
            if ($active.Count -lt $Concurrency -and $queue.Count -gt 0) {
                $r = $queue.Dequeue()
                $active.Add(@{ req = $r; h = (Start-GhProcess $r.args) })
            }
            foreach ($a in @($active)) {
                if (Step-GhProcess $a.h) {
                    $answers["$($a.req.key)#$($a.req.page)"] = Read-GhAnswer $a.h.res
                    [void]$active.Remove($a)
                }
            }
            if ($active.Count -gt 0 -and ($queue.Count -eq 0 -or $active.Count -ge $Concurrency)) { Start-Sleep -Milliseconds 15 }
        }
    }
    foreach ($k in $answers.Keys) { if ($answers[$k].kind -eq 'notmod') { $script:notmod++ } }
    return $answers
}

# rel="next" in any link-value of the field, quoted or bare, after any other parameters, and as one of several space-separated relation types (pass 3 A9)
function Test-NextLink([string]$Link) {
    if (-not $Link) { return $false }
    foreach ($seg in ($Link -split '<')) {
        if ($seg -match '(?i);\s*rel\s*=\s*(?:"[^"]*(?<![^\s"])next(?![^\s"])[^"]*"|next(?![\w-]))') { return $true }
    }
    return $false
}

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

# One row's identity in a page read: its id (or PR number) and its revision time. Two reads of the same pages are compared by these, never by text.
# The WHOLE row, as compact JSON: a same-second edit of the text, a changed user or a changed field type between two reads is a difference too (pass 5 A1).
function Get-RowSig($Row) { return [string](ConvertTo-Json -InputObject $Row -Compress -Depth 8) }
# Same validator, weak or strong form: a 304 that echoes another entity tag than the one sent says nothing about the representation that is cached (r6 H1).
function Test-SameEtag([string]$A, [string]$B) { return [bool]($A -and $B -and ($A -creplace '^W/', '') -ceq ($B -creplace '^W/', '')) }
# Resolve one endpoint from its page-1 answer: follows `next` pages (unconditionally) up to -MaxPages.
# Returns @{ kind = ok | notmod | fail; rows; etag; multipage; err }.
# Offset pages are not one snapshot: a comment deleted between two page reads moves the next comment across the page boundary, so it is on neither page (r6 B4). A multi-page
# read is therefore read a SECOND time, every page, and trusted only when the second read starts with exactly the rows (id + revision time) of the first (rows appended at the end
# are fine: the list only grows there). LIMIT: this does not prove one instant; two deletions that cancel between the reads are not seen.
function Resolve-Endpoint($Req, $First, [scriptblock]$ParseRows) {
    if ($First.kind -eq 'fail') { return @{ kind = 'fail'; err = $First.err } }
    # a 304 is trusted only as the answer to the If-None-Match THIS pass sent, and never with a next-page link (the list goes on past page 1) (A8); an untrusted 304 is
    # reported by the caller as not-modified-without-cache (UNKNOWN), never answered from a cache. A 304 that carries a different entity tag is a contradiction (r6 H1).
    if ($First.kind -eq 'notmod') {
        # GitHub's 304 carries the entity tag (measured live, r6: a 200 sent W/"x", the 304 answered "x"), so a 304 WITHOUT one proves nothing either (pass 6 A4)
        $echoOk = [bool]$First.hasEtag -and (Test-SameEtag ([string]$First.etag) ([string]$Req.etag))
        return @{ kind = 'notmod'; etag = $Req.etag; trusted = [bool]($Req.etag -and $echoOk -and -not (Test-NextLink $First.link)) }
    }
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
    if ($multi) {
        $sigs = @($all | ForEach-Object { Get-RowSig $_ })
        $again = [Collections.Generic.List[string]]::new()
        $allAgain = [Collections.Generic.List[object]]::new()
        $lastLink = ''
        for ($pg = 1; $pg -le $page; $pg++) {
            $rq2 = New-Req $Req.key $Req.endpoint $pg ''
            $ans2 = (Invoke-Reqs @($rq2))["$($Req.key)#$pg"]
            if ($ans2.kind -ne 'ok') { return @{ kind = 'fail'; err = "recheck-page-$pg-$($ans2.kind)-$($ans2.err)" } }
            $more2 = & $ParseRows $ans2.body
            if ($null -eq $more2) { return @{ kind = 'fail'; err = "recheck-page-$pg-unparsable"; unparsable = $true } }
            foreach ($r in $more2) { $again.Add((Get-RowSig $r)); $allAgain.Add($r) }
            $lastLink = $ans2.link
        }
        $same = ($again.Count -ge $sigs.Count)
        for ($i = 0; $same -and $i -lt $sigs.Count; $i++) { if ($sigs[$i] -cne $again[$i]) { $same = $false } }
        if (-not $same) { return @{ kind = 'fail'; err = 'pages-changed-during-read (a comment was deleted or moved between page reads)' } }
        # the list grew a page while it was read: the page budget is spent, so the read is incomplete (pass 6 A2)
        if (Test-NextLink $lastLink) { return @{ kind = 'fail'; err = 'pages-grew-during-read (the recheck advertises another page)' } }
        # the rows returned are the SECOND read's: it starts with every row of the first (checked above) and holds what was appended since
        $all = $allAgain
    }
    # a FULL first page (100 rows = per_page) may be followed by a page that did not exist when it was read, and a new row there leaves page 1 unchanged: its tag is never kept, so the
    # next pass reads it unconditionally and sees the Link (pass 5 A5)
    $full = (@($rows).Count -ge 100)
    return @{ kind = 'ok'; rows = $all; etag = $(if ($multi -or $full -or -not (Test-EtagShape ([string]$First.etag))) { '' } else { $First.etag }); multipage = $multi }
}

# ---------------------------------------------------------------- reply targeting (Dot pr-1072 blocker)
# A reply names the ask it answers by comment id or URL (#issuecomment-<id>, #discussion_r<id>, /comments/<id>, "comment <id>" with 6+ digits) or by quoting one of its lines.
# A github.com / api.github.com URL that names another repository, or another PR or issue number of this one, names nothing on PR <Pr>: it is blanked before the id scan (A3).
#   A blanked URL that pointed at a COMMENT is still a target (the reply addressed a comment, just not one here): $script:ForeignHit is set, and the reply is then targeted
#   and resolves nothing by it, never read as a bare ACK (pass 3 A4).
function Remove-ForeignRefs([string]$Body, [long]$Pr) {
    $script:ForeignHit = $false
    $sb = [Text.StringBuilder]::new(); $last = 0
    foreach ($m in [regex]::Matches($Body, '(?i)https?://(?:www\.|api\.)?github\.com/(?:repos/)?([\w.-]+)/([\w.-]+)([^\s<>()\[\]"'']*)')) {
        $foreign = -not [string]::Equals("$($m.Groups[1].Value)/$($m.Groups[2].Value)", $Repo, [StringComparison]::OrdinalIgnoreCase)
        if (-not $foreign) {
            $pm = [regex]::Match($m.Groups[3].Value, '(?i)^/(?:pull|pulls|issues)/(\d+)(?!\d)')
            if ($pm.Success -and $pm.Groups[1].Value -ne [string]$Pr) { $foreign = $true }
        }
        if ($foreign -and $m.Groups[3].Value -match '(?i)(issuecomment-|discussion_r|/comments/)\d') { $script:ForeignHit = $true }
        [void]$sb.Append($Body, $last, $m.Index - $last)
        [void]$sb.Append($(if ($foreign) { ' ' } else { $m.Value }))
        $last = $m.Index + $m.Length
    }
    [void]$sb.Append($Body, $last, $Body.Length - $last)
    # a URL on ANY other host (not github.com / api.github.com, and not a look-alike such as github.com.example) names nothing on this PR either, and a comment link in it is a target
    # that resolves nothing, never an id read out of its path (pass 6 A6)
    $res = $sb.ToString()
    $otherHost = '(?i)https?://(?!(?:www\.|api\.)?github\.com(?![\w.-]))[^\s<>()\[\]"'']*'
    foreach ($m in [regex]::Matches($res, $otherHost)) { if ($m.Value -match '(?i)(issuecomment-|discussion_r|/comments/)\d') { $script:ForeignHit = $true } }
    return [regex]::Replace($res, $otherHost, ' ')
}
# What the owner AUTHORED vs what the owner QUOTED (r6 B2): a line that starts with ">" (after whitespace) is quoted context, the same line test Get-LineHashes uses.
# Ids, URLs and the marker are read from the authored lines only; a comment link inside a quote only marks the reply as targeted (qr), it never names an ask.
# Which lines are quoted: a line that starts with ">" is, and so is every non-blank line that follows a quoted line before the next blank line (markdown lazy continuation: the renderer
# puts "> a" + "b" into one blockquote), pass 5 A3. The same flags feed Get-LineHashes, so ids, marker and line hashes always agree on what was quoted.
function Get-QuoteFlags([string[]]$Lines) {
    $flags = [bool[]]::new(@($Lines).Count); $prev = $false
    for ($i = 0; $i -lt @($Lines).Count; $i++) {
        $t = ([string]$Lines[$i]).TrimStart()
        if ($t.StartsWith('>')) { $flags[$i] = $true; $prev = $true }
        elseif ($t -eq '') { $prev = $false }
        else { $flags[$i] = $prev }
    }
    return , $flags
}
function Split-AuthoredQuoted([string]$Body) {
    $a = [Collections.Generic.List[string]]::new(); $q = [Collections.Generic.List[string]]::new()
    $lines = @($Body -split '\r?\n'); $flags = Get-QuoteFlags $lines
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($flags[$i]) { $q.Add(($lines[$i].TrimStart() -replace '^(?:>\s*)+', '')) } else { $a.Add($lines[$i]) }
    }
    return @{ authored = ($a -join "`n"); quoted = ($q -join "`n") }
}
function Get-NamedCommentIds([string]$Body, [long]$Pr) {
    $ids = [Collections.Generic.List[string]]::new()
    $Body = Remove-ForeignRefs $Body $Pr
    if ($script:ForeignHit) { $ids.Add('c:0') }   # a comment on another PR or repo: targeted, and id 0 is no comment here
    # an id is a whole token on BOTH sides: a word character or hyphen before the fragment ("notissuecomment-") or after the digits ("comments/5000001-notes") makes it part of
    # something longer (A3, r4 A4); the prose form needs a separator between "comment" and the digits ("comment5000001" names nothing).
    # Each id is TYPED by its namespace (pass 3 A5): i: an issue comment (#issuecomment-, issues/comments/), r: a review comment (#discussion_r, pulls/comments/), c: either
    # (a bare /comments/ or prose); an untyped id that matches asks in both namespaces is ambiguous and resolves neither (Get-UnhandledAsks).
    foreach ($pt in @(@('i', '(?i)(?<![\w-])issuecomment-(\d+)(?![\w\-])'), @('r', '(?i)(?<![\w-])discussion_r(\d+)(?![\w\-])'),
            @('i', '(?i)(?<![\w-])issues/comments/(\d+)(?![\w\-])'), @('r', '(?i)(?<![\w-])pulls/comments/(\d+)(?![\w\-])'), @('c', '(?i)(?<!issues|pulls)/comments/(\d+)(?![\w\-])'),
            @('c', '(?i)(?<![\w-])comment(?:\s+id)?(?:\s*[:#=]\s*|\s+)(\d{6,})(?![\w\-])'))) {
        foreach ($m in [regex]::Matches($Body, $pt[1])) { $v = "$($pt[0]):$($m.Groups[1].Value)"; if (-not $ids.Contains($v)) { $ids.Add($v) } }
    }
    return $ids.ToArray()
}
# Hashes of the comment's lines (>= 20 chars once lower-cased and whitespace-collapsed): its own lines when -Quoted is $false, the lines it quotes ("> ..." with the quote marks removed) when $true.
# Returns @{ h = <hashes>; over = <bool> }. At most $script:LineCap distinct hashes are kept; past it `over` is set and the row is read as a carrier of ANY quoted line (an ask) or as
# a quote that names nothing for sure (an answer), so no line is ever silently dropped (A4).
$script:LineCap = 400
function Get-LineHashes([string]$Body, [bool]$Quoted) {
    $hs = [Collections.Generic.List[string]]::new()
    $over = $false
    $lines = @($Body -split '\r?\n'); $flags = Get-QuoteFlags $lines
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $t = $lines[$i].TrimStart()
        $isQuote = $flags[$i]
        if ($isQuote -ne $Quoted) { continue }
        if ($isQuote) { $t = $t -replace '^(?:>\s*)+', '' }
        $s = ($t.ToLowerInvariant() -replace '\s+', ' ').Trim()
        if ($s.Length -lt 20) { continue }
        # the whole line is hashed: two long lines that differ only after some prefix are different lines (A5)
        $h = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($s))).Substring(0, 16).ToLowerInvariant()
        if ($hs.Contains($h)) { continue }
        if ($hs.Count -ge $script:LineCap) { $over = $true; continue }
        $hs.Add($h)
    }
    return @{ h = $hs.ToArray(); over = $over }
}
# The asks of one PR that no owner reply has resolved, issue asks first, then review asks (both modes read this one function).
# A reply resolves an ask only when it is NEWER than the ask's last edit (strict) and either
#   - names it (a comment id / URL in the reply, or a quoted line that only that ask carries): then it resolves exactly the asks it names, and one that names no ask here resolves nothing; or
#   - names nothing: then it resolves the one ask that stood when it was posted (created before it; asks answered earlier or posted after it do not stand; a later edit does not remove an ask from the set it saw), and only when exactly one stood and its revision is not newer than the reply; with two or more it resolves none, and an edit of B never lets the old reply transfer to A (Dot r2 B2).
# A quoted line that two asks share names neither (ambiguous). Every doubt keeps the ask open: a wake is cheap, a silence is not. Review-thread replies answer nothing (the scan's rule).
# -NoBare: one endpoint was read over several pages, which are not one snapshot (a deletion between page reads shifts an older comment past the page boundary), so the set
# of asks that stood is not known and an untargeted reply resolves nothing (pass 3 A13/A14).
function Get-UnhandledAsks($IssueRows, $PullRows, [bool]$NoBare = $false) {
    # Only the CURRENT text of each comment is known. A comment edited after a reply (updated later than the reply) may have said something else when that reply was posted: it may have been
    # an ask, and its lines may have been others. So such a comment never narrows a decision about the reply: it counts as a possible standing ask and a possible carrier of any quoted line
    # ($unsure below), which keeps asks open (A1, A2). An answer edited after it was first posted is judged as of its last edit (A3): that is when its current text came into being.
    # r5: the comments that may have said something else are ALL owner rows edited after they were posted (kind=edited, an EDITED ANSWER on either endpoint, and the tombstone of a
    # comment deleted since an earlier pass, dated when its absence was first seen) (A1). GitHub stamps whole seconds, so every comparison with the reply's time is CONSERVATIVE:
    # a comment stamped in the reply's own second may have come before it (stands, may carry) and may have been edited after it (unsure) (A2). Only "strictly older" is reliable.
    $asks = [Collections.Generic.List[object]]::new()
    $edited = [Collections.Generic.List[object]]::new()
    foreach ($pair in @(@('issue', $IssueRows), @('review', $PullRows))) {
        foreach ($c in @($pair[1])) {
            $made = ToUtc $c.created; $upd = ToUtc $c.updated
            if ($c.kind -eq 'ask') { $asks.Add(@{ src = $pair[0]; id = [string]$c.id; row = $c; made = $made; at = $upd; done = $false; over = [bool]$c['qx'] }) }
            # every other owner row, answers included whatever their stamps: one stamped in the reply's own second may have been an ask edited inside that second (pass 3 A2)
            else { $edited.Add(@{ src = $pair[0]; id = [string]$c.id; made = $made; at = $upd }) }
        }
    }
    $answers = @(@($IssueRows) | Where-Object { $_.kind -eq 'answer' } | Sort-Object { ToUtc $_.updated }, { ToUtc $_.created }, { $_.id })
    foreach ($r in $answers) {
        $at = ToUtc $r.created      # an ask resolves only when its last edit is older than the reply was first posted
        $eff = ToUtc $r.updated     # the moment this reply's current text existed: the asks that stood and the lines they carried are judged at this time
        $self = [string]$r.id
        # may have existed by then (made at or before) and may have changed since (updated at or after); the reply itself is not one of them
        $others = @(@($asks) + @($edited) | Where-Object { -not ($_.src -eq 'issue' -and $_.id -eq $self) })
        $unsure = @($others | Where-Object { $_.made -le $eff -and $_.at -ge $eff }).Count
        # an ask past the line cap may carry any quoted line (A4)
        $unsureQ = $unsure + @($asks | Where-Object { $_.over -and $_.made -le $eff -and $_.at -lt $eff }).Count
        $named = [Collections.Generic.List[object]]::new()
        $targeted = $false
        foreach ($t in @($r.ids)) {
            if (-not $t) { continue }
            $targeted = $true
            $ns, $tid = ([string]$t) -split ':', 2
            # only an ask that may have existed when the reply's text was written can be named by it (pass 5 A9): one created later is not a candidate, typed or not
            $hit = @($asks | Where-Object { $_.id -eq $tid -and $_.made -le $eff -and ($ns -eq 'c' -or ($ns -eq 'i' -and $_.src -eq 'issue') -or ($ns -eq 'r' -and $_.src -eq 'review')) })
            # an untyped id that is an ask in BOTH namespaces names neither (pass 3 A5). It stays ambiguous when the same id in the OTHER namespace is a comment that is no ask NOW but
            # may have been one when this reply was posted (edited since, or deleted: $edited holds both): a later edit of that comment never makes the id unique (r6 B3).
            if ($ns -eq 'c' -and $hit.Count -eq 1) {
                $rival = @($edited | Where-Object { $_.id -eq $tid -and $_.src -ne $hit[0].src -and $_.made -le $eff -and $_.at -ge $eff })
                if ($rival.Count -gt 0) { continue }
            }
            if ($hit.Count -eq 1 -and -not $named.Contains($hit[0])) { $named.Add($hit[0]) }
        }
        # an answer whose quoted lines overflow the cap quotes something: it is targeted, but its quotes name nothing for sure (A4)
        # an answer that quotes a comment link (qr) was pointed at something too: it is targeted, and the quoted link names nothing (r6 B2)
        if ($r['qx'] -or $r['qr']) { $targeted = $true }
        foreach ($h in @($r.qh)) {
            if (-not $h -or $r['qx']) { continue }
            # a reliable carrier carried this line, unchanged, strictly before the reply's text existed
            $reliable = @($asks | Where-Object { $_.at -lt $eff -and @($_.row.qh) -contains [string]$h })
            if ($reliable.Count -eq 0 -and $unsureQ -eq 0) { continue }
            $targeted = $true
            if ($reliable.Count -eq 1 -and $unsureQ -eq 0 -and -not $named.Contains($reliable[0])) { $named.Add($reliable[0]) }
        }
        if ($targeted) {
            foreach ($a in $named) { if ($a.at -lt $at) { $a.done = $true } }
        } else {
            # The asks that STOOD when this reply was posted are the ones that already existed then (created before it), whatever their later edits: an ask edited after the reply
            # still counted as one of the asks the reply saw, and so does a comment that was edited into something else after it (A1). Counting by the ask's current updated time let an edit
            # of B make A look like the sole ask (Dot r2 B2).
            $standing = @($asks | Where-Object { -not $_.done -and $_.made -le $eff })
            $phantom = @($edited | Where-Object { -not ($_.src -eq 'issue' -and $_.id -eq $self) -and $_.made -le $eff -and $_.at -ge $eff }).Count
            # the reply answers the one standing ask only for the revision it saw: an edit after the reply keeps that ask open (the old reply never answers the new revision)
            if (-not $NoBare -and $standing.Count -eq 1 -and $phantom -eq 0 -and $standing[0].at -lt $at) { $standing[0].done = $true }
        }
    }
    return @($asks | Where-Object { -not $_.done })
}

# ---------------------------------------------------------------- comment rows -> compact owner rows (no text is kept)
# kind: answer (ACK: / DISTINGUISH: first, or the marker) beats ask (HasAskText, the scan's own test). A row of the wrong SHAPE is unparsable (the whole endpoint is UNKNOWN, never
# "no asks") (A6): the id must be a JSON number, the times readable, user an object whose login is a string; for an owner row the body must be a string.
function ConvertTo-OwnerRows($Rows, [long]$Pr) {
    $byId = @{}; $sigById = @{}; $loginById = @{}
    foreach ($c in $Rows) {
        # the id is a JSON integer (not an array, a float or a string) and both stamps are JSON strings (pass 6 A9)
        if (-not $c.PSObject.Properties['id'] -or ($c.id -isnot [int] -and $c.id -isnot [long]) -or ([string]$c.id) -notmatch '^\d{1,20}$') { return $null }
        $id = [string]$c.id
        if (-not $c.PSObject.Properties['user'] -or $c.user -isnot [pscustomobject] -or -not $c.user.PSObject.Properties['login'] -or $c.user.login -isnot [string]) { return $null }
        if (($c.PSObject.Properties['created_at'] -and $c.created_at -isnot [string]) -or ($c.PSObject.Properties['updated_at'] -and $c.updated_at -isnot [string])) { return $null }
        # two copies of one id under two logins are not one comment, whoever the owner is: the read is unreadable, not narrowed to the owner's copy (pass 6 A8)
        $loginKey = $c.user.login.Trim().ToLowerInvariant()
        if ($loginById.ContainsKey($id) -and $loginById[$id] -cne $loginKey) { return $null }
        $loginById[$id] = $loginKey
        $created = if ($c.PSObject.Properties['created_at']) { ToUtc $c.created_at } else { $null }
        if ($null -eq $created) { return $null }
        # updated_at is required, readable and not before created_at: a missing, blank or reversed revision time is never replaced by the creation time (r5 pass 3 A15)
        $updated = if ($c.PSObject.Properties['updated_at']) { ToUtc $c.updated_at } else { $null }
        if ($null -eq $updated -or $updated -lt $created) { return $null }
        if ($c.user.login.Trim() -ine $OwnerLogin) { continue }
        if (-not $c.PSObject.Properties['body'] -or $c.body -isnot [string]) { return $null }
        $body = [string]$c.body
        $sp = Split-AuthoredQuoted $body
        $kind = ''
        # a GitHub quote reply opens with its "> ..." lines: they are skipped before the ACK: / DISTINGUISH: first-line test (the scan, the merge gate, does not skip them)
        # the marker counts only in the lines the owner authored: a quote of an old answer is no answer (r6 B2)
        # the first authored line is read from the authored text, so a lazy continuation of a quote ("> hi" then "ACK: ok") is no answer (pass 6 A1)
        if ($sp.authored -cmatch '^\s*(ACK|DISTINGUISH):' -or $sp.authored.Contains($AckMarker, [StringComparison]::Ordinal)) { $kind = 'answer' }
        elseif (HasAskText $body) { $kind = 'ask' }
        # an owner comment that is neither may have been an ask at an earlier moment (edited later, or inside its own second, which the whole-second stamps cannot show): it is
        # kept as kind=edited (times only) so that Get-UnhandledAsks counts it among the comments a reply may have seen (A1; pass 3 A2); it is never reported as an ask itself
        if (-not $kind) { $kind = 'edited' }
        $row = @{ id = $id; created = (Fmt $created); updated = (Fmt $updated); kind = $kind; ids = @(); qh = @(); qx = $false; qr = $false }
        # reply targeting keeps hashes and ids only, never text: an answer names the comment ids it addresses (in its AUTHORED lines) and hashes the lines it quotes; an ask hashes its own lines.
        # A comment link inside the quote does not name an ask, but the reply was pointed at something: qr marks it targeted (it never falls back to the bare-ACK rule) (r6 B2).
        if ($kind -eq 'answer') {
            $row.ids = @(Get-NamedCommentIds $sp.authored $Pr)
            $row.qr = [bool](@(Get-NamedCommentIds $sp.quoted $Pr).Count -gt 0)
            $lh = Get-LineHashes $body $true; $row.qh = @($lh.h); $row.qx = [bool]$lh.over
        }
        elseif ($kind -eq 'ask') {
            $lh = Get-LineHashes $body $false; $row.qh = @($lh.h); $row.qx = [bool]$lh.over
            # a digest of the whole body (never the text): the wake key tells two revisions apart even when they share an updated_at second (A20)
            $row.bh = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($body))).Substring(0, 16).ToLowerInvariant()
        }
        # the same id twice (offset pages shifted while they were read): two copies that differ in ANY field that changes a decision cannot be ordered with certainty (GitHub stamps whole
        # seconds, a copy may carry a fractional stamp, and a third copy is compared with the first, never with a dropped one), so the read is unparsable and retried next pass, never
        # resolved by picking one (pass 3 A13, r6 B5, pass 5 A10). The raw stamps are part of the signature: Fmt truncates to the second.
        $sigRow = "$($c.created_at)|$($c.updated_at)|$($row.kind)|$($row['bh'])|$(@($row.qh) -join ',')|$(@($row.ids) -join ',')|qx=$($row.qx)|qr=$($row.qr)"
        if ($byId.ContainsKey($id)) {
            if ($sigById[$id] -cne $sigRow) { return $null }
            continue
        }
        $byId[$id] = $row
        $sigById[$id] = $sigRow
    }
    return , @($byId.Values | Sort-Object { ToUtc $_.created }, { $_.id })
}
$ownerRowsParser = { param($b) ConvertTo-RowList $b }

# ---------------------------------------------------------------- state
function New-State { return @{ schema = 'pr-ask-etag-state.v1'; list = $null; prs = @{} } }
$stateWarn = ''
$state = New-State
if (Test-Path -LiteralPath $stateFull -PathType Leaf) {
    # (a directory in its place is no state file: the pass runs from empty and its save then fails as state-write-failed)
    # A state file that EXISTS but cannot be read right now (locked, permission, I/O) is not an empty state: starting from empty would stage every open ask again and then overwrite
    # the real state once it is readable. The watch stops UNKNOWN and leaves the file alone (A12). Assert stops too (pass 5 A2): the state holds the rows it would need to see a deleted
    # rival, and an assert that went on from an empty state could report a clean push.
    $stateText = $null
    try { $stateText = [IO.File]::ReadAllText($stateFull, [Text.Encoding]::UTF8) }
    catch { Stop-Early "UNKNOWN pr=- reason=state-read-failed path=$stateFull ($($_.Exception.GetType().Name); the state is left as it is)" }
    if ($null -ne $stateText) {
        try {
            # -NoEnumerate: a one-element array root stays an array and is refused, never unwrapped into a state (A7)
            $loaded = ConvertFrom-Json -InputObject $stateText -AsHashtable -NoEnumerate -DateKind String -ErrorAction Stop
            if ($loaded -is [hashtable] -and $loaded['schema'] -ceq 'pr-ask-etag-state.v1' -and $loaded['prs'] -is [hashtable]) { $state = $loaded }
            else { $stateWarn = 'state-unreadable not-a-state-file' }
        } catch { $stateWarn = 'state-unreadable not-json' }
    }
}
# an assert never reads a directory (or any other non-file) as "no history": the history it would have held is unknown (pass 6 A3)
elseif ($assertMode -and (Test-Path -LiteralPath $stateFull)) { $stateWarn = 'state-unreadable not-a-file' }
# A cache (etag + classified rows) is reused only under the settings that built it (A6): owner login, ack marker, repo, the compiled ask function and the row shape. A 304 then
# means "unchanged since a read made under THESE settings"; any other binding drops every etag and row (the emitted wake keys survive: they are about revisions, not settings).
$ownerKey = $OwnerLogin.Trim().ToLowerInvariant()
$askFnHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes([string]$askFnText))).Substring(0, 16).ToLowerInvariant()
# each text is length-prefixed, so a marker that holds "|marker=" can never read as another field (r6 A9); v5: rows carry qr; v6: a full first page keeps no tag (a v5 cache may hold one)
$binding = "rows.v6|owner=$($ownerKey.Length):$ownerKey|marker=$($AckMarker.Length):$AckMarker|repo=$($Repo.Length):$Repo|ask=$askFnHash"
# Rows kept for HISTORY only (pass 3 A3): ids and times, no etag, kind=edited. They answer no 304 (etag '') and classify nothing; they only let the next full read see that
# a comment the watcher saw before is gone (its tombstone), after a binding change or while a PR is closed.
function ConvertTo-HistoryEntry($Entry) {
    if ($Entry -isnot [hashtable] -or $Entry['rows'] -isnot [array]) { return $null }
    $rows = [Collections.Generic.List[object]]::new()
    foreach ($r in $Entry['rows']) {
        if ($r -isnot [hashtable] -or $r['id'] -isnot [string] -or $r['id'] -notmatch '^\d{1,20}$') { continue }
        $c = ToUtc $r['created']; $u = ToUtc $r['updated']
        if ($null -eq $c -or $null -eq $u -or $u -lt $c) { continue }
        $rows.Add(@{ id = $r['id']; created = (Fmt $c); updated = (Fmt $u); kind = 'edited'; ids = @(); qh = @(); qx = $false; qr = $false; tomb = ($r['tomb'] -eq $true) })
    }
    return @{ etag = ''; multipage = $false; rows = @($rows) }
}
# compared CASE-EXACTLY (-cne): the marker test is ordinal, so a cache built under MARK never answers for mark (A5)
if ($state['binding'] -isnot [string] -or $state['binding'] -cne $binding) {
    $state['list'] = $null
    foreach ($k in @($state['prs'].Keys)) { if ($state['prs'][$k] -is [hashtable]) { foreach ($ep in 'issues', 'pulls') { $state['prs'][$k][$ep] = ConvertTo-HistoryEntry $state['prs'][$k][$ep] } } }
    $state['binding'] = $binding
}
# PR numbers and comment ids belong to ONE repository: a state written for another repo is no history here, whatever else its binding says (pass 6 A17)
if ($state['repo'] -is [string] -and $state['repo'] -cne $Repo) { $state['prs'] = @{}; $state['list'] = $null }
$state['repo'] = $Repo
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

# A cached entry is used only when every row is well formed; anything else is no cache (the endpoint is then read in full, never trusted to a 304) (A7).
function Test-CachedRow($R, [string]$Shape) {
    if ($R -isnot [hashtable]) { return $false }
    if ($Shape -eq 'list') {
        return ($R.ContainsKey('n') -and ($R['n'] -is [int] -or $R['n'] -is [long]) -and $R['n'] -gt 0 -and $R.ContainsKey('branch') -and $R['branch'] -is [string])
    }
    # every field, every element (A7): id digits; times canonical (exactly what Fmt writes) and updated >= created; kind known; ids digit strings; qh 16-hex strings; flags bools
    if ($R['id'] -isnot [string] -or $R['id'] -notmatch '^\d{1,20}$') { return $false }
    if (@('ask', 'answer', 'edited') -cnotcontains $R['kind']) { return $false }
    # a time must PARSE: Fmt writes 'UNKNOWN' for an unreadable one, so the formatted text alone would pass the sentinel (r6 B6)
    foreach ($k in 'created', 'updated') { if ($R[$k] -isnot [string] -or $null -eq (ToUtc $R[$k]) -or (Fmt (ToUtc $R[$k])) -cne $R[$k]) { return $false } }
    if ((ToUtc $R['updated']) -lt (ToUtc $R['created'])) { return $false }
    foreach ($k in 'ids', 'qh') { if ($R[$k] -isnot [array]) { return $false } }
    # a tombstone is a history row (kind=edited, nothing else), and no row holds more line hashes than the writer keeps (pass 6 A20)
    if ($R['tomb'] -eq $true -and $R['kind'] -cne 'edited') { return $false }
    if (@($R['qh']).Count -gt $script:LineCap) { return $false }
    foreach ($v in $R['ids']) { if ($v -isnot [string] -or $v -cnotmatch '^[irc]:\d{1,20}$') { return $false } }
    foreach ($v in $R['qh']) { if ($v -isnot [string] -or $v -cnotmatch '^[0-9a-f]{16}$') { return $false } }
    # qx and qr are written on every row of this binding: a row without them is not a row this watcher wrote (pass 5 A7)
    foreach ($k in 'qx', 'qr') { if (-not $R.ContainsKey($k) -or $R[$k] -isnot [bool]) { return $false } }
    if ($R.ContainsKey('tomb') -and $R['tomb'] -isnot [bool]) { return $false }
    # an ask carries its body digest (the wake key needs it); no other row has one
    if ($R['kind'] -ceq 'ask') { if ($R['bh'] -isnot [string] -or $R['bh'] -cnotmatch '^[0-9a-f]{16}$') { return $false } }
    elseif ($R.ContainsKey('bh')) { return $false }
    return $true
}
function Get-CachedEntry($Entry, [string]$Shape = 'owner') {
    if ($Entry -isnot [hashtable] -or -not $Entry.ContainsKey('rows') -or $Entry['rows'] -isnot [array]) { return $null }
    if ($Entry['etag'] -isnot [string] -or $Entry['multipage'] -isnot [bool]) { return $null }
    # a validator is '' (none) or one strong or weak entity tag; '*' or anything else would make a 304 prove nothing about THIS representation (pass 3 A10)
    if ($Entry['etag'] -ne '' -and -not (Test-EtagShape $Entry['etag'])) { return $null }
    # one row per PR number (list) or per comment id (owner rows): a repeated key would count one ask twice (pass 3 A8)
    $keys = @{}
    foreach ($r in $Entry['rows']) {
        if (-not (Test-CachedRow $r $Shape)) { return $null }
        $key = if ($Shape -eq 'list') { [string]$r['n'] } else { [string]$r['id'] }
        if ($keys.ContainsKey($key)) { return $null }
        $keys[$key] = $true
    }
    return $Entry
}
function Test-EtagShape([string]$Etag) { return [bool]($Etag -cmatch '^(?:W/)?"[\x21\x23-\x7e]*"$' -and $Etag -cne '"*"') }

# ---------------------------------------------------------------- one pass
function Invoke-Pass([int]$PassNo) {
    $out = [Collections.Generic.List[string]]::new()
    $new = 0; $unknown = 0; $unhandledTotal = 0
    $passNow = [datetimeoffset]::UtcNow
    $script:calls = 0; $script:notmod = 0; $script:fxSeen = @{}
    $script:marks = [Collections.Generic.List[object]]::new()   # wake keys recorded this pass: rolled back when the state that records them cannot be saved (A9)
    # in assert mode too (pass 6 A3): a state that could not be understood is lost history, and an assert on lost history is not clean
    if ($stateWarn -and $PassNo -eq 1) { $out.Add("UNKNOWN pr=- reason=$stateWarn path=$stateFull (started from an empty state; every open ask is re-evaluated)"); $unknown++ }

    # 1. open PR list (one conditional call)
    $listCache = Get-CachedEntry $state['list'] 'list'
    $listReq = New-Req 'open-prs' "repos/$Repo/pulls?state=open" 1 $(if ($listCache -and $listCache['etag'] -and -not $listCache['multipage']) { [string]$listCache['etag'] } else { '' })
    $first = (Invoke-Reqs @($listReq))['open-prs#1']
    $listParser = { param($b) ConvertTo-RowList $b }
    $lr = Resolve-Endpoint $listReq $first $listParser
    $prs = $null
    if ($lr.kind -eq 'ok') {
        # every row needs a positive integer number and a head object with a string ref (A6); a PR listed twice (offset pages shift while they are read) is kept once (A17)
        $prs = [Collections.Generic.List[object]]::new()
        $seen = @{}
        foreach ($r in $lr.rows) {
            # the number must also fit an int: every later step selects and compares the PR as [int], and a number that does not would be read as another PR (pass 6 A13)
            $okRow = $r.PSObject.Properties['number'] -and ($r.number -is [int] -or $r.number -is [long]) -and $r.number -gt 0 -and $r.number -le [int]::MaxValue -and
                $r.PSObject.Properties['head'] -and $r.head -is [pscustomobject] -and $r.head.PSObject.Properties['ref'] -and $r.head.ref -is [string]
            if (-not $okRow) { $prs = $null; break }
            # the same PR twice under one head ref is one PR; under two refs the branch filter cannot be applied to either copy, so the list is unreadable (pass 5 A17)
            if ($seen.ContainsKey([string]$r.number)) {
                if ($seen[[string]$r.number] -cne [string]$r.head.ref) { $prs = $null; break }
                continue
            }
            $seen[[string]$r.number] = [string]$r.head.ref
            $prs.Add(@{ n = [long]$r.number; branch = [string]$r.head.ref })
        }
        if ($null -ne $prs) { $state['list'] = @{ etag = $lr.etag; multipage = [bool]$lr.multipage; rows = @($prs) } }
        else { $out.Add('UNKNOWN pr=- reason=open-pr-list-unparsable (a row without a number or a head ref)'); $unknown++ }
    } elseif ($lr.kind -eq 'notmod' -and $lr.trusted -and $listCache) {
        $prs = @($listCache['rows'])
    } elseif ($lr.kind -eq 'notmod') {
        $out.Add('UNKNOWN pr=- reason=open-pr-list-not-modified-without-cache'); $unknown++
    } else {
        $out.Add("UNKNOWN pr=- reason=open-pr-list-$($lr.err)"); $unknown++
    }
    if ($null -eq $prs) {
        if ($assertMode) { $out.Add("ASSERT pr=$AssertNoUnhandled unhandled=0 unknown=$unknown") }
        else { $out.Add("WATCH_DONE new=0 unknown=$unknown unhandled=0 calls=$($script:calls) not_modified=$($script:notmod)") }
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
    # every issues endpoint is read COMPLETELY (all its pages, and the shift check of a multi-page read) BEFORE any review endpoint (pass 3 A14, r6 B4): a reply seen on the issues
    # side was posted before the review read began, so an ask or a quote carrier posted before that reply is in the review read. (Within one endpoint a single page is one
    # snapshot; several pages are not, see -NoBare and the recheck in Resolve-Endpoint.)
    $resolved = @{}
    foreach ($ep in @('issues', 'pulls')) {
        $batch = @($reqs | Where-Object { $_.key -like "$ep-*" })
        if ($batch.Count -eq 0) { continue }
        $part = Invoke-Reqs $batch
        foreach ($rq in $batch) { $resolved[$rq.key] = Resolve-Endpoint $rq $part["$($rq.key)#1"] $ownerRowsParser }
    }

    # 4. evaluate each PR
    foreach ($t in $targets) {
        $n = [int]$t.n
        if (-not $state['prs'].ContainsKey([string]$n) -or $state['prs'][[string]$n] -isnot [hashtable]) { $state['prs'][[string]$n] = @{ issues = $null; pulls = $null; emitted = @{} } }
        $pe = $state['prs'][[string]$n]
        if ($pe['emitted'] -isnot [hashtable]) { $pe['emitted'] = @{} }
        if ($pe.ContainsKey('closed_at')) { $pe.Remove('closed_at') }   # reopened: its wake history (kept while it was closed) applies again
        $okAll = $true
        $owner = @{}
        $multi = $false
        foreach ($ep in @('issues', 'pulls')) {
            $res = $resolved["$ep-$n"]
            $cache = Get-CachedEntry $pe[$ep]
            if ($res.kind -eq 'ok') {
                $rowsOwner = ConvertTo-OwnerRows $res.rows $n
                if ($null -eq $rowsOwner) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable endpoint=$ep"); $unknown++; $okAll = $false; continue }
                if ($res.multipage) { $multi = $true }
                # a cached owner row missing from a fresh full read was DELETED: its tombstone (times only, kind=edited) keeps it among the comments an earlier reply may have
                # seen (A1). Its time is taken AFTER the read that missed it, plus a 300 s margin for clock skew against GitHub's stamps, so a reply posted between the pass start
                # and the deletion still finds it (pass 3 A1). LIMIT: a cold start, or a comment deleted before the watcher first saw it, has no tombstone.
                $kept = [Collections.Generic.List[object]]::new(); foreach ($x in $rowsOwner) { $kept.Add($x) }
                # a cache that fails validation still holds the ids and times it saw: they are kept as history (kind=edited) so a deletion is never forgotten because one OTHER row was bad (pass 5 A2)
                $hist = if ($cache) { $cache } else { ConvertTo-HistoryEntry $pe[$ep] }
                if ($hist) {
                    $freshIds = @{}; foreach ($x in $rowsOwner) { $freshIds[[string]$x.id] = $true }
                    $goneAt = [datetimeoffset]::UtcNow.AddSeconds(300)
                    # ... and never earlier than any time this very read holds: a host clock that stepped back must not date the deletion before a reply the read shows (pass 6 A21)
                    foreach ($x in $rowsOwner) { foreach ($tv in @((ToUtc $x.created), (ToUtc $x.updated))) { if ($null -ne $tv -and $tv -gt $goneAt) { $goneAt = $tv } } }
                    foreach ($old in @($hist['rows'])) {
                        if ($freshIds.ContainsKey([string]$old['id'])) { continue }
                        if ($old['tomb'] -eq $true) { $kept.Add($old); continue }
                        # never earlier than the row's own last revision or its creation: the host clock may have stepped back (pass 5 A12)
                        $seenGone = $goneAt
                        foreach ($tv in @((ToUtc $old['created']), (ToUtc $old['updated']))) { if ($null -ne $tv -and $tv -gt $seenGone) { $seenGone = $tv } }
                        $kept.Add(@{ id = [string]$old['id']; created = [string]$old['created']; updated = (Fmt $seenGone); kind = 'edited'; ids = @(); qh = @(); qx = $false; qr = $false; tomb = $true })
                    }
                }
                $pe[$ep] = @{ etag = $res.etag; multipage = [bool]$res.multipage; rows = @($kept) }
                $owner[$ep] = @($kept)
            } elseif ($res.kind -eq 'notmod') {
                if ($null -eq $cache -or -not $res.trusted) { $out.Add("UNKNOWN pr=$n reason=not-modified-without-cache endpoint=$ep"); $unknown++; $okAll = $false; continue }
                $owner[$ep] = @($cache['rows'])
                if ($cache['multipage']) { $multi = $true }
            } elseif ($res.unparsable) {
                $out.Add("UNKNOWN pr=$n reason=comments-unparsable endpoint=$ep"); $unknown++; $okAll = $false
            } else {
                $out.Add("UNKNOWN pr=$n reason=gh-failed endpoint=$ep $($res.err)"); $unknown++; $okAll = $false
            }
        }
        if (-not $okAll) { continue }
        # handled = a later owner ANSWER issue comment that names the ask, or the one untargeted ACK that can only mean it (Get-UnhandledAsks); asks from either endpoint
        foreach ($a in (Get-UnhandledAsks $owner['issues'] $owner['pulls'] $multi)) {
            $askUtc = ToUtc $a.row.updated
            $unhandledTotal++
            if ($assertMode) { $out.Add("UNHANDLED pr=$n src=$($a.src) comment=$($a.row.id) ask_utc=$(Fmt $askUtc)"); continue }
            # wake dedupe = comment id + revision: updated_at AND a digest of the ask's line hashes, since two edits inside one second share an updated_at (A20)
            $ekey = "$($a.src):$($a.row.id)@$([string]$a.row.updated)#$([string]$a.row['bh'])"
            # a mark saved as 'pending' was staged but its print was never confirmed (the process stopped between the save and the print): it is delivered again (A12, at least once)
            # only a well-formed DELIVERED mark (the canonical updated time it was printed for) suppresses a wake; null, a bool or any other string re-delivers it (pass 3 A7)
            $mark = $pe['emitted'][$ekey]
            if ($mark -is [string] -and $mark -ceq [string]$a.row.updated) { continue }
            $pe['emitted'][$ekey] = 'pending'
            $script:marks.Add(@{ pe = $pe; key = $ekey; value = [string]$a.row.updated })
            $new++
            $out.Add("NEWASK pr=$n branch=$($t.branch) src=$($a.src) comment=$($a.row.id) created=$($a.row.created) updated=$($a.row.updated)")
        }
    }

    # 5. a PR that is no longer open drops its etags and rows but KEEPS its wake history for 30 days, so a close and reopen never wakes twice for one revision (A10)
    if (-not $assertMode) {
        $openSet = @{}; foreach ($p in $prs) { $openSet[[string]$p.n] = $true }
        $nowUtc = [datetimeoffset]::UtcNow
        foreach ($k in @($state['prs'].Keys)) {
            if ($openSet.ContainsKey($k)) { continue }
            $pe = $state['prs'][$k]
            if ($pe -isnot [hashtable]) { $state['prs'].Remove($k); continue }
            if ($pe['emitted'] -isnot [hashtable]) { $pe['emitted'] = @{} }
            # its rows are kept as HISTORY (no etag): on reopen the first full read still sees a comment deleted while it was closed (pass 3 A3)
            foreach ($ep in 'issues', 'pulls') { $pe[$ep] = ConvertTo-HistoryEntry $pe[$ep] }
            if (-not $pe.ContainsKey('closed_at') -or $null -eq (ToUtc $pe['closed_at'])) { $pe['closed_at'] = Fmt $nowUtc }
            elseif ((ToUtc $pe['closed_at']) -lt $nowUtc.AddDays(-30)) { $state['prs'].Remove($k) }
        }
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
    # a state that cannot be saved loses the dedupe and the etags: say so (UNKNOWN, exit 20), never carry on silently. Delivery is AT LEAST ONCE per revision (A12): each new
    # wake is first saved as 'pending', then printed, then saved as delivered. A save that fails before the print withholds the wake and rolls its mark back (the retry wakes);
    # a stop between the first save and the print leaves 'pending', which the next pass prints again WHILE THE ASK IS STILL UNHANDLED (a wake exists to get an unhandled ask
    # answered: one answered, deleted or edited away before the retry needs no wake, and its new revision gets its own); a stop after the print may print it once more.
    $saved = Save-State
    if (-not $saved) {
        foreach ($m in $script:marks) { $m.pe['emitted'].Remove($m.key) }
        $r.lines = @($r.lines | Where-Object { $_ -notlike 'NEWASK *' } | ForEach-Object { if ($_ -like 'WATCH_DONE *') { $_ -replace 'new=\d+', 'new=0' } else { $_ } })
        $r.new = 0
        # the failure is counted in the pass's own summary line, which stays the last line (A19)
        $r.unknown++
        $r.lines = @($r.lines | ForEach-Object {
                if ($_ -like 'WATCH_DONE *') { "UNKNOWN pr=- reason=state-write-failed path=$stateFull"; ($_ -replace 'unknown=\d+', "unknown=$($r.unknown)") } else { $_ } })
    }
    foreach ($l in $r.lines) { Write-Output $l }
    if ($saved -and @($script:marks).Count -gt 0) {
        foreach ($m in $script:marks) { $m.pe['emitted'][$m.key] = $m.value }
        if (-not (Save-State)) { Write-Output "WARN pr=- reason=state-delivered-mark-not-saved path=$stateFull (the wake(s) above stay pending and are printed once more next pass)" }
    }
    $code = if ($r.unknown -gt 0) { 20 } elseif ($r.new -gt 0 -or ($assertMode -and $r.unhandled -gt 0)) { 10 } else { 0 }
    if ($code -gt $worst) { $worst = $code }
    if ($assertMode -or -not $Loop) { break }
    if ($MaxPasses -gt 0 -and $pass -ge $MaxPasses) { break }
    if ($IntervalSec -gt 0) { Start-Sleep -Seconds $IntervalSec }
}
exit $worst
