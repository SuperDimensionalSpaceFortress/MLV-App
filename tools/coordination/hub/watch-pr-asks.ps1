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
#   that is no ask here resolves nothing, and neither does one that quotes text which is not the line of exactly one ask and of no other owner comment (r16: a quote always points at
#   something; a quoted line under 20 characters names nothing, so name the comment id instead). An ACK inside a review thread answers nothing (scan rule). See Get-UnhandledAsks.
#   r7 (pass 7, one rule for the class "replay certainty drawn from history that may be incomplete, reordered or aliased"): a decision is drawn only from evidence that existed,
#   complete, when the reply was POSTED. So an edited untargeted reply resolves nothing (its text at posting is unknown); a deletion is dated by GitHub's own Date header, never the
#   host clock, and with no Date it is a comment that may have stood at any later reply; history that cannot be read back is UNKNOWN, never silence; history is bound to the owner
#   and to the repository as GitHub compares it (case-insensitively).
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
# Exit: 0 clean | 10 new ask(s) (watch) or unhandled ask(s) (assert) | 20 anything UNKNOWN (wins over 10) | 2 refused start (state file inside the worktree, the fixture log, or a name that ends in .tmp or .lock).
# Every gh call is bounded (-GhTimeoutSec 1..3600, process tree killed on overrun); -MaxPages 1..100, -Concurrency 1..64. ASCII only, PowerShell 7.5+ (refused by name below it).
# -FixtureDir test seam: <key>.resp.txt holds the raw `gh api -i` text for key open-prs | issues-<n> | pulls-<n> (page N>1: <key>.p<N>); absent or FAIL = a failed call; requests are logged to requests.log.
#   The k-th request (k >= 2, counted per pass) of one name reads <name>.r<k>.resp.txt when that file exists, so a fixture can change between two reads of the same page.
# A multi-page endpoint is read twice and trusted only when the second read starts with the rows (id + updated_at) of the first (a deletion between page reads shifts a comment off both pages);
# every issues endpoint is read completely, all its pages, before the first review endpoint. A line the owner QUOTES ("> ...") is never read for ids, URLs or the marker: it hashes to a
# line, and any quoted text marks the reply as targeted without naming an ask. A 304 is trusted only when its ETag (if it has one) is the one that was sent.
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
$script:LinkUnresolved = $null
function Resolve-RealPath([string]$Path) {
    $full = Get-PlainFullPath $Path
    $root = [IO.Path]::GetPathRoot($full)
    $cur = $root
    foreach ($part in ($full.Substring($root.Length) -split '[\\/]' | Where-Object { $_ })) {
        $next = Join-Path $cur $part
        if (Test-Path -LiteralPath $next) {
            $info = Get-Item -LiteralPath $next -Force
            if ($info.LinkTarget) {
                # a link whose target cannot be resolved has no known physical place: the inside-the-worktree and same-file tests could not be proven, so the start is refused (r11)
                try { $t = $info.ResolveLinkTarget($true); if ($t) { $next = $t.FullName } } catch { $script:LinkUnresolved = $next }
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
# The lock and the temporary file sit beside the state file under fixed names (<state>.lock, <state>.tmp): a state file with such a name could be another watcher's (r16, pass 14 A1).
if ($stateFull -match '(?i)\.(?:tmp|lock)(?::[^\\/]*)?$') {
    Write-Output "ERROR state-file-name-reserved state=$stateFull (a name that ends in .tmp or .lock belongs to the state file beside it)"
    exit 2
}
if ($script:LinkUnresolved) {
    Write-Output "ERROR state-path-link-unresolved link=$($script:LinkUnresolved) (a link on the state, worktree or fixture path has no resolvable target; its physical place is unknown)"
    exit 2
}

# One watcher per state file (A9): an exclusive lock held for the life of the process. Assert mode is read-only on the state and takes none.
# PowerShell reports LinkType HardLink for a file whose link count is above one.
function Test-StateHardLinked {
    try { return [bool]((Test-Path -LiteralPath $stateFull -PathType Leaf) -and (Get-Item -LiteralPath $stateFull -Force).LinkType -eq 'HardLink') } catch { return $true }
}
$lockStream = $null
if (-not $assertMode) {
    try {
        $lockDir = Split-Path -Parent $stateFull
        if ($lockDir -and -not (Test-Path -LiteralPath $lockDir)) { New-Item -ItemType Directory -Path $lockDir -Force | Out-Null }
        $lockStream = [IO.File]::Open("$stateFull.lock", [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
    } catch {
        Stop-Early "UNKNOWN pr=- reason=state-locked path=$stateFull.lock (another watcher holds this state file, or it cannot be locked)"
    }
    # A hard link is a second NAME for the same file, and each name would take its own lock (pass 7 A13): a state file with more than one name is refused, never shared.
    if (Test-StateHardLinked) { Stop-Early "UNKNOWN pr=- reason=state-file-hard-linked path=$stateFull (one state file, one name: remove the other links)" }
}
# Assert reads the same state, and under -FixtureDir it appends to requests.log, which may be a second name of the state file (r11, sol r8 B7): it refuses a state with two names as well.
elseif (Test-StateHardLinked) { Stop-Early "UNKNOWN pr=- reason=state-file-hard-linked path=$stateFull (one state file, one name: remove the other links)" }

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
# Before it is compiled, the function must parse with no error and pass a CLOSED AST allowlist (A14): the node kinds, operators, type names and member calls the scan's
# Markdig heading rule uses, and only variables the function itself binds. A command, a dot-source, a redirection, an attribute, an expandable string, any other type
# or method, an assignment to anything but a plain local (a property, an index, env:) is refused, so the compiled text parses text and runs nothing else.
# A new construct in the scan's function is refused too (UNKNOWN ask-detector-missing, and the watcher's own test goes red on that change): widen these lists on purpose.
$script:AskAstKinds = @('FunctionDefinitionAst', 'ScriptBlockAst', 'ParamBlockAst', 'ParameterAst', 'TypeConstraintAst', 'NamedBlockAst', 'StatementBlockAst', 'ForEachStatementAst',
    'ForStatementAst', 'WhileStatementAst', 'IfStatementAst', 'TryStatementAst', 'CatchClauseAst', 'ContinueStatementAst', 'ReturnStatementAst', 'PipelineAst', 'CommandExpressionAst',
    'ParenExpressionAst', 'AssignmentStatementAst', 'VariableExpressionAst', 'StringConstantExpressionAst', 'ConstantExpressionAst', 'ArrayLiteralAst', 'HashtableAst',
    'ConvertExpressionAst', 'TypeExpressionAst', 'MemberExpressionAst', 'InvokeMemberExpressionAst', 'ScriptBlockExpressionAst', 'BinaryExpressionAst', 'UnaryExpressionAst')
$script:AskAstOps = @('Isplit', 'Split', 'Imatch', 'Cmatch', 'Match', 'And', 'Or', 'Ieq', 'Ine', 'Igt', 'Ile', 'Iin', 'Inotin', 'Ireplace', 'Is', 'IsNot')
$script:AskAstTypes = @('string', 'switch', 'void', 'int', 'pscustomobject', 'char', 'regex', 'Collections.Generic.List[object]', 'Collections.Generic.Stack[object]',
    'Text.StringBuilder', 'Globalization.CharUnicodeInfo', 'Markdig.Markdown', 'Markdig.Syntax.HeadingBlock', 'Markdig.Syntax.Inlines.AutolinkInline',
    'Markdig.Syntax.Inlines.CodeInline', 'Markdig.Syntax.Inlines.ContainerInline', 'Markdig.Syntax.Inlines.DelimiterInline', 'Markdig.Syntax.Inlines.HtmlEntityInline',
    'Markdig.Syntax.Inlines.HtmlInline', 'Markdig.Syntax.Inlines.LineBreakInline', 'Markdig.Syntax.Inlines.LinkInline', 'Markdig.Syntax.Inlines.LiteralInline')
$script:AskAstStatic = @('char.ConvertToUtf32', 'Collections.Generic.List[object].new', 'Collections.Generic.Stack[object].new', 'Globalization.CharUnicodeInfo.GetUnicodeCategory',
    'Markdig.Markdown.Parse', 'regex.Replace', 'Text.StringBuilder.new')
$script:AskAstCalls = @('Add', 'Append', 'Pop', 'Push', 'ToLiteral', 'ToString', 'Trim')
function Test-AskFunctionAst($Fn) {
    $nodes = @($Fn.FindAll({ $true }, $true))
    # the names the function binds itself: parameters, foreach variables and plain assignment targets
    $bound = @('true', 'false', 'null')
    foreach ($n in $nodes) {
        if ($n -is [Management.Automation.Language.ParameterAst]) { $bound += [string]$n.Name.VariablePath.UserPath }
        elseif ($n -is [Management.Automation.Language.ForEachStatementAst]) { $bound += [string]$n.Variable.VariablePath.UserPath }
        elseif ($n -is [Management.Automation.Language.AssignmentStatementAst]) {
            if ($n.Left -isnot [Management.Automation.Language.VariableExpressionAst] -or [string]$n.Operator -ne 'Equals') { return $false }
            $bound += [string]$n.Left.VariablePath.UserPath
        }
    }
    foreach ($n in $nodes) {
        $t = $n.GetType().Name
        if ($script:AskAstKinds -notcontains $t) { return $false }
        if ($t -eq 'FunctionDefinitionAst' -and -not [object]::ReferenceEquals($n, $Fn)) { return $false }   # no function inside the function
        if ($t -eq 'BinaryExpressionAst') { if ($script:AskAstOps -notcontains [string]$n.Operator) { return $false } }
        elseif ($t -eq 'UnaryExpressionAst') { if ([string]$n.TokenKind -ne 'Not') { return $false } }
        elseif ($t -eq 'VariableExpressionAst') {
            $v = [string]$n.VariablePath.UserPath
            if ($n.Splatted -or $v.Contains(':') -or $bound -notcontains $v -or @('ExecutionContext', 'Host', 'PSCmdlet') -contains $v) { return $false }
        }
        elseif ($t -eq 'TypeExpressionAst' -or $t -eq 'TypeConstraintAst') { if ($script:AskAstTypes -notcontains [string]$n.TypeName.FullName) { return $false } }
        elseif ($t -eq 'ConvertExpressionAst') { if ($script:AskAstTypes -notcontains [string]$n.Type.TypeName.FullName) { return $false } }
        elseif ($t -eq 'MemberExpressionAst' -or $t -eq 'InvokeMemberExpressionAst') {
            if ($n.Member -isnot [Management.Automation.Language.StringConstantExpressionAst]) { return $false }
            if ($n.Static) {
                if ($t -ne 'InvokeMemberExpressionAst' -or $n.Expression -isnot [Management.Automation.Language.TypeExpressionAst]) { return $false }
                if ($script:AskAstStatic -notcontains "$($n.Expression.TypeName.FullName).$($n.Member.Value)") { return $false }
            } elseif ($t -eq 'InvokeMemberExpressionAst' -and $script:AskAstCalls -notcontains [string]$n.Member.Value) { return $false }
        }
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
# Sub-second digits are kept when a stamp has them (pass 7 A12): two revisions 0.1 s and 0.9 s into one second are two revisions. A whole-second stamp prints as before.
function Fmt($d) { if ($null -eq $d) { 'UNKNOWN' } else { $d.UtcDateTime.ToString("yyyy-MM-dd'T'HH:mm:ss.FFFFFFF'Z'", $inv) } }
# The time of a deletion whose moment is not known (no server Date header on the read that missed it): later than every reply, so the comment may have stood at each of them.
$script:NoDate = [datetimeoffset]::new(9999, 12, 31, 23, 59, 59, [timespan]::Zero)

# ---------------------------------------------------------------- bounded gh calls
# Every BLOCKING step of a call (Process.Start, and the tree kill) runs OFF this thread, in a runspace pool (pass 7 A11): a start or a kill that stalls inside the OS delays
# only its own call, never the bound check of another call. This thread only dispatches, polls and decides, on each call's own stopwatch.
$script:pool = $null
$script:orphans = [Collections.Generic.List[object]]::new()   # calls cut off while their start was still running: their process is killed once it exists
function Start-OffThread([string]$Function, [object[]]$ArgList) {
    if ($null -eq $script:pool) { $script:pool = [runspacefactory]::CreateRunspacePool(1, 160); $script:pool.Open() }
    $ps = [powershell]::Create(); $ps.RunspacePool = $script:pool
    [void]$ps.AddScript((Get-Item -LiteralPath "function:$Function").ScriptBlock.ToString())
    foreach ($a in $ArgList) { [void]$ps.AddArgument($a) }
    return [pscustomobject]@{ ps = $ps; ar = $ps.BeginInvoke(); result = $null; done = $false }
}
function Test-OffThread($Op) {
    if ($null -eq $Op) { return $false }
    if ($Op.done) { return $true }
    if (-not $Op.ar.IsCompleted) { return $false }
    try { $r = @($Op.ps.EndInvoke($Op.ar)); $Op.result = if ($r.Count -gt 0) { $r[-1] } else { $null } } catch { $Op.result = $null }
    try { $Op.ps.Dispose() } catch {}
    $Op.done = $true
    return $true
}
# The work items run in a pool runspace: self-contained, no script state.
function Invoke-GhStartWork([string]$Exe, [string[]]$GhArgs) {
    $p = $null
    try {
        $psi = [Diagnostics.ProcessStartInfo]::new($Exe)
        foreach ($a in $GhArgs) { $psi.ArgumentList.Add($a) }
        $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false
        $psi.StandardOutputEncoding = [Text.Encoding]::UTF8; $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
        $p = [Diagnostics.Process]::Start($psi)
        return [pscustomobject]@{ p = $p; out = $p.StandardOutput.ReadToEndAsync(); err = $p.StandardError.ReadToEndAsync(); fail = '' }
    } catch {
        # the process started but its pipes did not: the caller gets no process to reap, so it is killed HERE (this runs off the polling thread, a blocking kill is fine)
        if ($null -ne $p) { try { $p.Kill($true) } catch { try { $p.Kill() } catch {} } }
        return [pscustomobject]@{ p = $null; out = $null; err = $null; fail = "EXEC_ERROR $($_.Exception.Message)" }
    }
}
function Invoke-GhKillWork($Proc) {
    $tree = $false
    try { $Proc.Kill($true); $tree = $true } catch {}
    try { if (-not $Proc.HasExited) { $Proc.Kill() } } catch {}
    return $tree
}
function New-CallClock { return [Diagnostics.Stopwatch]::StartNew() }
# One gh call: its stopwatch starts HERE, on dispatch, and the start itself runs off-thread.
function Start-GhProcess([string[]]$GhArgs) {
    $h = [pscustomobject]@{ p = $null; out = $null; err = $null; sw = (New-CallClock); res = $null; killAt = $null; rootGone = $false; treeKilled = $false; startOp = $null; killOp = $null }
    try { $h.startOp = Start-OffThread 'Invoke-GhStartWork' @($GhExe, [string[]]$GhArgs) }
    catch { $h.res = [pscustomobject]@{ text = ''; err = "EXEC_ERROR $($_.Exception.Message)" } }
    return $h
}
# A call cut off during its start: once the start returns, its process (if any) is killed off-thread. Never waits.
# r10 (sol r8 B6): a kill whose dispatch is refused is never run on this thread (a blocking root kill would hold every other call past its bound) and never dropped: the process
# is kept in $script:killRetries and its dispatch is retried on every turn, the same way an orphaned start's process is.
$script:killRetries = [Collections.Generic.List[object]]::new()
function Stop-GhOrphans {
    foreach ($o in @($script:orphans)) {
        if (-not (Test-OffThread $o.startOp)) { continue }
        $s = $o.startOp.result
        if ($null -ne $s -and $null -ne $s.p) { try { [void](Start-OffThread 'Invoke-GhKillWork' @(, $s.p)) } catch { [void]$script:killRetries.Add($s.p) } }
        [void]$script:orphans.Remove($o)
    }
    foreach ($proc in @($script:killRetries)) {
        try { [void](Start-OffThread 'Invoke-GhKillWork' @(, $proc)); [void]$script:killRetries.Remove($proc) } catch {}
    }
}
# After the last call of a read: wait, bounded by -GhTimeoutSec on its own clock, for a start that was cut off to return so that its process is killed, and for a refused kill to be
# dispatched. A start that stalls past that stays in the list; a Loop run reaps it on a later turn, a one-shot run reports it at exit.
function Wait-GhOrphans {
    $drain = New-CallClock
    while ($script:orphans.Count -gt 0 -or $script:killRetries.Count -gt 0) {
        Stop-GhOrphans
        if ($script:orphans.Count -eq 0 -and $script:killRetries.Count -eq 0) { break }
        # the sleep is cut to the WHOLE milliseconds left of the budget, so the last scan runs at the bound, never a sleep later; less than one is no time left (r16, pass 13 A7)
        $leftMs = 1000.0 * $GhTimeoutSec - $drain.Elapsed.TotalMilliseconds
        if ($leftMs -lt 1) { break }
        Start-Sleep -Milliseconds ([int][Math]::Floor([Math]::Min(15.0, $leftMs)))
    }
}
# Kill the process tree WITHOUT waiting (r6 B7), and off this thread (pass 7 A11): every overdue call is cut off on the loop turn that sees it overdue, so no call waits behind
# another call's cleanup. The kill is then CONFIRMED on later turns by Step-GhProcess (root gone, or a fixed 100 ms grace from the kill, which adds ' kill-unconfirmed').
# LIMIT (A10): when the root has already exited, Kill($true) can no longer find its descendants (Windows keeps no parent link to walk), so a descendant still holding a pipe may survive.
# A tree kill that threw and fell back to the root alone (A13), or that had not returned by the confirmation, may leave descendants alive just the same: the error says descendant-may-survive.
function Request-GhKill($H) {
    $H.rootGone = $false
    try { $H.rootGone = [bool]$H.p.HasExited } catch {}
    $H.treeKilled = $false
    # a refused dispatch is retried by Stop-GhOrphans; it is never answered with a kill on this thread, which could hold every other call past its bound (r10, sol r8 B6)
    try { $H.killOp = Start-OffThread 'Invoke-GhKillWork' @(, $H.p) } catch { $H.killOp = $null; [void]$script:killRetries.Add($H.p) }
    $H.killAt = $H.sw.Elapsed.TotalSeconds
}
# Never blocks: one call is bounded by -GhTimeoutSec on its own stopwatch, from its dispatch to the moment its answer (exit AND both pipes) is seen complete. The stopwatch is read
# in the completed branch too, before the answer is accepted, so an answer seen after the bound is refused; the process's own start/exit clock is never used (A9).
# An overdue call is killed on the turn that sees it (Request-GhKill) and finishes on a later turn: once its root is gone, or 100 ms after the kill, whichever comes first.
# A start that has not returned by the bound ends the call on time as TIMEOUT start-stalled; its process is left to Stop-GhOrphans.
function Step-GhProcess($H) {
    if ($null -ne $H.res) { return $true }
    if ($null -eq $H.p) {
        if (Test-OffThread $H.startOp) {
            $s = $H.startOp.result
            if ($null -eq $s -or $null -eq $s.p) {
                $H.res = [pscustomobject]@{ text = ''; err = $(if ($null -ne $s -and $s.fail) { [string]$s.fail } else { 'EXEC_ERROR start-failed' }) }
                return $true
            }
            $H.p = $s.p; $H.out = $s.out; $H.err = $s.err
        } elseif ($H.sw.Elapsed.TotalSeconds -gt $GhTimeoutSec) {
            $script:orphans.Add($H)
            $H.res = [pscustomobject]@{ text = ''; err = "TIMEOUT ${GhTimeoutSec}s start-stalled descendant-may-survive" }
            return $true
        } else { return $false }
    }
    if ($null -ne $H.killAt) {
        if (Test-OffThread $H.killOp) { $H.treeKilled = [bool]$H.killOp.result }
        $rootExited = $false
        # a root whose exit cannot be read is not confirmed gone (r10, sol r8 B6): it is reported kill-unconfirmed after the grace
        try { $rootExited = [bool]$H.p.HasExited } catch { $rootExited = $false }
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
    # the server's own clock (RFC 9110 IMF-fixdate): a row missing from this answer was deleted no later than this moment, whatever the host clock says (pass 7 A2)
    $date = $null
    if ($hdr.ContainsKey('date')) { $dv = [datetimeoffset]::MinValue; if ([datetimeoffset]::TryParseExact([string]$hdr['date'], 'r', $inv, [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$dv)) { $date = $dv } }
    # hasEtag: an ETag line that is present but empty is a contradiction, not an omission (pass 5 A11)
    if ($status -eq 304) { return @{ kind = 'notmod'; etag = $etag; hasEtag = $hdr.ContainsKey('etag'); link = $link; body = ''; err = ''; date = $date } }
    if ($status -eq 200) { return @{ kind = 'ok'; etag = $etag; link = $link; body = $body; err = ''; date = $date } }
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
        # one dispatch per turn of the loop, and every active call is stepped between dispatches (pass 3 A11). The dispatch never blocks: Process.Start and the tree kill run
        # off this thread (pass 7 A11), so a start or kill that stalls inside the OS never delays the bound check of another call.
        while ($queue.Count -gt 0 -or $active.Count -gt 0) {
            Stop-GhOrphans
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
        # every call is answered: now wait (bounded) for a cut-off start to return and be killed, so a one-shot run does not exit with a gh child still to come (r10, sol r8 B6)
        Wait-GhOrphans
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
# Serialized to the JSON depth limit, and a row nested deeper than that is no row ($null, the read is refused): a truncated serialization would hide a difference (pass 7 A10).
function Get-RowSig($Row) {
    try { return [string](ConvertTo-Json -InputObject $Row -Compress -Depth 100 -WarningAction Stop) } catch { return $null }
}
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
    # the LATEST server Date over every answer of this read bounds when a row it misses was deleted; one answer without a Date makes it unknown (pass 7 A2)
    $readDate = $First.date
    $link = $First.link; $page = 1; $multi = $false
    while (Test-NextLink $link) {
        $multi = $true
        $page++
        if ($page -gt $MaxPages) { return @{ kind = 'fail'; err = "more-than-$MaxPages-pages" } }
        $rq = New-Req $Req.key $Req.endpoint $page ''
        $ans = (Invoke-Reqs @($rq))["$($Req.key)#$page"]
        if ($ans.kind -ne 'ok') { return @{ kind = 'fail'; err = "page-$page-$($ans.kind)-$($ans.err)" } }
        $readDate = Get-LaterDate $readDate $ans.date
        $more = & $ParseRows $ans.body
        if ($null -eq $more) { return @{ kind = 'fail'; err = "page-$page-unparsable"; unparsable = $true } }
        foreach ($r in $more) { $all.Add($r) }
        $link = $ans.link
    }
    if ($multi) {
        # object lists: a string list would turn a $null signature into '' (PowerShell's null-to-string conversion), and two '' would compare equal
        $sigs = [Collections.Generic.List[object]]::new(); foreach ($r in $all) { $sigs.Add((Get-RowSig $r)) }
        $again = [Collections.Generic.List[object]]::new()
        $allAgain = [Collections.Generic.List[object]]::new()
        $lastLink = ''
        for ($pg = 1; $pg -le $page; $pg++) {
            $rq2 = New-Req $Req.key $Req.endpoint $pg ''
            $ans2 = (Invoke-Reqs @($rq2))["$($Req.key)#$pg"]
            if ($ans2.kind -ne 'ok') { return @{ kind = 'fail'; err = "recheck-page-$pg-$($ans2.kind)-$($ans2.err)" } }
            $more2 = & $ParseRows $ans2.body
            if ($null -eq $more2) { return @{ kind = 'fail'; err = "recheck-page-$pg-unparsable"; unparsable = $true } }
            $readDate = Get-LaterDate $readDate $ans2.date
            foreach ($r in $more2) { $again.Add((Get-RowSig $r)); $allAgain.Add($r) }
            $lastLink = $ans2.link
        }
        # a row too deep to serialize whole cannot be compared: the read is refused, never compared on a truncated form (pass 7 A10)
        if ($sigs.Contains($null) -or $again.Contains($null)) { return @{ kind = 'fail'; err = 'row-too-deep-to-compare'; unparsable = $true } }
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
    return @{ kind = 'ok'; rows = $all; etag = $(if ($multi -or $full -or -not (Test-EtagShape ([string]$First.etag))) { '' } else { $First.etag }); multipage = $multi; date = $readDate }
}
# The later of two server dates; $null (unknown) wins, so one answer without a Date makes the whole read's date unknown.
function Get-LaterDate($A, $B) { if ($null -eq $A -or $null -eq $B) { return $null }; if ($B -gt $A) { return $B }; return $A }

# ---------------------------------------------------------------- reply targeting (Dot pr-1072 blocker)
# A reply names the ask it answers by comment id or URL (#issuecomment-<id>, #discussion_r<id>, /comments/<id>, "comment <id>" with 6+ digits) or by quoting one of its lines.
# A github.com / api.github.com URL that names another repository, or another PR or issue number of this one, names nothing on PR <Pr>: it is blanked before the id scan (A3).
#   A blanked URL that pointed at a COMMENT is still a target (the reply addressed a comment, just not one here): $script:ForeignHit is set, and the reply is then targeted
#   and resolves nothing by it, never read as a bare ACK (pass 3 A4).
# r7 (pass 7 A7): judged per WHOLE TOKEN (a run of characters up to whitespace or <>()[]"'`), never by a host regex that a port, a missing scheme or a relative API path slips
# past. A token is foreign when it names another host (any scheme://authority or bare host/path that is not github.com / www.github.com / api.github.com with an optional
# numeric port), another repository (repos/<o>/<r>/... or <o>/<r>/pull|pulls|issues/<n>, with or without a host), or another PR or issue number (pull|pulls|issues/<n>).
function Test-ForeignToken([string]$Tok, [long]$Pr) {
    $path = $null; $hosted = $false
    $um = [regex]::Match($Tok, '(?i)^(?:[a-z][a-z0-9+.-]*:)?//([^/?#]*)(.*)$')
    if ($um.Success) {
        # r12 (pass 12 A4): local means the repository's own host (Set-RefHost), and an Enterprise host's REST paths sit under /api/v3
        if ($um.Groups[1].Value -notmatch ('(?i)^(?:' + $script:LocalHostRx + ')(?::\d*)?$')) { return $true }
        $path = $um.Groups[2].Value; $hosted = $true
    } else {
        $bm = [regex]::Match($Tok, '(?i)^(?:' + $script:LocalHostRx + ')(?::\d*)?([/?#].*)?$')
        if ($bm.Success) { $path = $bm.Groups[1].Value; $hosted = $true }
        elseif ($Tok -match '(?i)^[a-z0-9-]+(?:\.[a-z0-9-]+)+(?::\d*)?[/?#]') { return $true }
        else { $path = $Tok }
    }
    if ($hosted -and $script:ApiPrefixRx) { $path = $path -replace $script:ApiPrefixRx, '' }
    $rest = $path
    $rm = if ($hosted) { [regex]::Match($path, '^/(?:repos/)?([\w.-]+)/([\w.-]+)(.*)$') } else { [regex]::Match($path, '(?i)^/?repos/([\w.-]+)/([\w.-]+)(.*)$') }
    if (-not $rm.Success -and -not $hosted) { $rm = [regex]::Match($path, '(?i)^/?([\w.-]+)/([\w.-]+)(/(?:pull|pulls|issues)/\d.*)$') }
    if ($rm.Success) {
        if (-not [string]::Equals("$($rm.Groups[1].Value)/$($rm.Groups[2].Value)", $Repo, [StringComparison]::OrdinalIgnoreCase)) { return $true }
        $rest = $rm.Groups[3].Value
    } elseif ($hosted) { return $true }   # github.com with no owner/repo in the path names nothing in this repository
    foreach ($pm in [regex]::Matches($rest, '(?i)(?:^|/)(?:pull|pulls|issues)/(\d+)(?!\d)')) { if ($pm.Groups[1].Value -ne [string]$Pr) { return $true } }
    return $false
}
# r10 (sol r8 B4): only a CANONICAL address of a comment of this PR names one. The token is percent-decoded first (a /pull/%39%39%39 path is /pull/999), a query string never names a comment
# (it is cut, and an id inside it makes the reply targeted at something that is no comment here), a token with parentheses is judged whole (https://example.com/(notes)#issuecomment-1 is one
# foreign URL), and a comment id that is glued to other text, or sits on a path that is not a PR/issue page or a comments API path of this repository, names nothing here.
$script:CommentIdRx = '(?i)(?:issuecomment-|discussion_r|/comments/)\d'
# the prose form ("comment 5000001", "comment: 5000001"); inside an address it names nothing, whatever follows the digits (r16, pass 14 A6)
$script:ProseRefRx = '(?i)(?<![\w-])comment(?:\s+id)?(?:\s*[:#=]\s*|\s+)\d{6}'
$script:ProseIdRx = '(?i)(?<![\w-])comment(?:\s+id)?(?:\s*[:#=]\s*|\s+)(\d{6,})(?![\w\-])'
# r12 (pass 12 A4): the LOCAL host is the repository's own, the one gh reads (GH_HOST; unset = github.com), never github.com by default: on a GitHub Enterprise host a
# github.com URL names another repository, and that host's own URLs (web pages, and its REST API under /api/v3) name comments here. Set from GH_HOST below.
function Set-RefHost([string]$HostName) {
    $h = if ([string]::IsNullOrWhiteSpace($HostName)) { 'github.com' } else { $HostName.Trim().ToLowerInvariant() }
    $api = '/?(?:repos/[\w.-]+/[\w.-]+/)?(?:(?:issues|pulls)/\d+/comments(?:/\d+)?|(?:issues/|pulls/)?comments/\d+)/?$'
    if ($h -ceq 'github.com') {
        $script:LocalHostRx = '(?:www\.|api\.)?github\.com'; $script:ApiPrefixRx = ''
        $script:CanonWebPath = '(?i)^(?:(?:(?:https?:)?//)?(?:www\.)?github\.com(?::\d*)?)?/[\w.-]+/[\w.-]+/(?:pull|issues)/\d+(?:/(?:files|commits))?/?$'
        $script:CanonApiPath = '(?i)^(?:(?:(?:https?:)?//)?api\.github\.com(?::\d*)?)?' + $api
    } else {
        $e = [regex]::Escape($h)
        $script:LocalHostRx = $e; $script:ApiPrefixRx = '(?i)^/api/v3(?=/)'
        $script:CanonWebPath = '(?i)^(?:(?:(?:https?:)?//)?' + $e + '(?::\d*)?)?/[\w.-]+/[\w.-]+/(?:pull|issues)/\d+(?:/(?:files|commits))?/?$'
        $script:CanonApiPath = '(?i)^(?:(?:(?:https?:)?//)?' + $e + '(?::\d*)?/api/v3)?' + $api
    }
}
Set-RefHost $env:GH_HOST
function Get-DecodedToken([string]$Tok) {
    $v = $Tok
    for ($i = 0; $i -lt 3; $i++) { $d = $null; try { $d = [Uri]::UnescapeDataString($v) } catch { break }; if ($d -ceq $v) { break }; $v = $d }
    return $v
}
function Remove-ForeignRefs([string]$Body, [long]$Pr) {
    $script:ForeignHit = $false
    $sb = [Text.StringBuilder]::new(); $last = 0
    # "](" opens a markdown link destination: the destination is its own token
    $norm = [regex]::Replace($Body, '\]\(', '] (')
    foreach ($m in [regex]::Matches($norm, '[^\s<>"''`]+')) {
        [void]$sb.Append($norm, $last, $m.Index - $last)
        $core = $m.Value.TrimStart('(', '[')
        $lead = $m.Value.Substring(0, $m.Value.Length - $core.Length)
        # r12 (pass 12 A3): the closing bracket of a wrapper ("[alpha](<url>)", "(see <url>)") and trailing sentence punctuation are not part of the address
        $bare = $core.TrimEnd(')', ']', '.', ',', ';', ':', '!', '?')
        $trail = $core.Substring($bare.Length)
        $dec = Get-DecodedToken $bare
        $blank = $false
        if (Test-ForeignToken $dec $Pr) { $blank = $true }
        elseif ($dec -match $script:ProseRefRx -and $dec -match '/|[?#].*comment') { $blank = $true }   # in a path, a query or a fragment, with or without a host ("?comment=1")
        elseif ($dec -match $script:CommentIdRx) {
            $qm = [regex]::Match($dec, '\?[^#]*')
            $hi = $dec.IndexOf('#')
            # a "?" inside the fragment is fragment text, never a query (r12)
            if ($dec.Contains('/') -and $qm.Success -and ($hi -lt 0 -or $qm.Index -lt $hi)) {
                # a query string never names a comment
                if ($qm.Value -match $script:CommentIdRx) { $blank = $true } else { $dec = $dec.Remove($qm.Index, $qm.Length) }
            }
            if (-not $blank) {
                $hi = $dec.IndexOf('#')
                $pathPart = ($dec -split '[?#]', 2)[0]
                if ($dec.Contains('/') -and $pathPart -cnotmatch $script:CanonWebPath -and $pathPart -cnotmatch $script:CanonApiPath) { $blank = $true }
                # a fragment glued to other text ("(notes)#issuecomment-1") is no address
                elseif (-not $dec.Contains('/') -and $dec -match '(?i)[^#\s]#(?:issuecomment-|discussion_r)\d') { $blank = $true }
                # r12 (pass 12 A3): a fragment that holds a comment id, in any form (r16: "#notes/comments/1"), IS the address, so nothing may follow the id ("#issuecomment-1/notes", "#issuecomment-1_2", "#issuecomment-1?x")
                elseif ($hi -ge 0 -and $dec.Substring($hi + 1) -match $script:CommentIdRx -and $dec.Substring($hi + 1) -notmatch '(?i)^(?:issuecomment-|discussion_r)\d+$') { $blank = $true }
            }
        }
        if ($blank) {
            if ($dec -match $script:CommentIdRx -or $dec -match $script:ProseRefRx) { $script:ForeignHit = $true }
            [void]$sb.Append($lead).Append(' ')
        } else { [void]$sb.Append($lead).Append($dec).Append($trail) }
        $last = $m.Index + $m.Length
    }
    [void]$sb.Append($norm, $last, $norm.Length - $last)
    return $sb.ToString()
}
# What the owner AUTHORED vs what the owner QUOTED (r6 B2): a line that starts with ">" (after whitespace) is quoted context, the same line test Get-LineHashes uses.
# Ids, URLs and the marker are read from the authored lines only; any text inside a quote only marks the reply as targeted (qr), and a comment link there never names an ask.
# Which lines are quoted: a line that starts with ">" is, and so is a line without one that CommonMark reads INTO that quote (lazy continuation: the renderer puts "> a" + "b"
# into one blockquote), pass 5 A3. The same flags feed Get-LineHashes, so ids, marker and line hashes always agree on what was quoted.
# r13: whether a line is lazy is asked of the CommonMark parser itself (Markdig, the one the scan uses), never of line patterns: only paragraph text left open takes a lazy
# line, so a heading, a fence and its content, an HTML block or comment, indented code, a setext underline or a line that starts a block of its own all end the quote
# (pass 7 A8, r10 sol r8 B5, r12 A6). A document the parser refuses (nested deeper than 128) reads the line as quoted: a doubt keeps the ask open.
# The quote marks of a quoted line, with any list markers in front of them or between them ("- > a", "1. - > a", "> - > a"), taken off before the line is compared or searched.
$script:QuoteMarkRx = '^(?:(?:(?:[-*+]|\d{1,9}[.)])\s+)*(?:>\s*)+)+'
# The character spans of the outermost quotes, in text order: read once per body, so a long body costs one walk, never one per line.
function Get-QuoteSpans($Document) {
    $spans = [Collections.Generic.List[object]]::new()
    $todo = [Collections.Generic.Stack[object]]::new(); $todo.Push($Document)
    while ($todo.Count -gt 0) {
        $block = $todo.Pop()
        if ($block -is [Markdig.Syntax.QuoteBlock]) { $spans.Add($block.Span); continue }
        if ($block -is [Markdig.Syntax.ContainerBlock]) { foreach ($kid in $block) { $todo.Push($kid) } }
    }
    return , @($spans | Sort-Object Start)
}
function Get-QuoteFlags([string[]]$Lines) {
    $count = @($Lines).Count   # read once: @() copies the array
    $flags = [bool[]]::new($count); $run = $false; $spans = $null; $parsed = $false; $pos = 0; $next = 0
    for ($i = 0; $i -lt $count; $i++) {
        $line = [string]$Lines[$i]; $t = $line.TrimStart()
        if ($t.StartsWith('>')) { $flags[$i] = $true; $run = $true }
        elseif ($t -eq '') { $run = $false }
        elseif ($run -or $t.IndexOf('>') -gt 0) {
            # parsed once, and only when some line could be lazy or could open a quote past its start ("- > a", r15); a position is a character offset in the lines joined by one LF each
            if (-not $parsed) { $parsed = $true; try { $spans = Get-QuoteSpans ([Markdig.Markdown]::Parse(($Lines -join "`n"))) } catch { $spans = $null } }
            if ($null -eq $spans) { $flags[$i] = $true }
            else {
                $at = $pos + $line.Length - $t.Length
                while ($next -lt $spans.Count -and $spans[$next].End -lt $at) { $next++ }
                # a quote that holds the line's first character, or starts later on the same line
                $flags[$i] = $next -lt $spans.Count -and $spans[$next].Start -lt $pos + $line.Length
            }
            $run = $flags[$i]
        }
        $pos += $line.Length + 1
    }
    return , $flags
}
# Which lines CommonMark renders inside a blockquote (r16, pass 14 A4). Get-QuoteFlags is the careful reading: it also flags a ">" line of a code block or a comment, so nothing in it
# counts as authored. Such a line quotes nothing, though, so it must not name an ask either. A body the parser refuses quotes nothing for sure.
function Get-BlockquoteFlags([string[]]$Lines) {
    $count = @($Lines).Count; $flags = [bool[]]::new($count); $pos = 0; $next = 0
    try { $spans = Get-QuoteSpans ([Markdig.Markdown]::Parse(($Lines -join "`n"))) } catch { return , $flags }
    for ($i = 0; $i -lt $count; $i++) {
        $line = [string]$Lines[$i]
        $at = $pos + $line.Length - $line.TrimStart().Length
        while ($next -lt $spans.Count -and $spans[$next].End -lt $at) { $next++ }
        $flags[$i] = $next -lt $spans.Count -and $spans[$next].Start -lt $pos + $line.Length
        $pos += $line.Length + 1
    }
    return , $flags
}
function Split-AuthoredQuoted([string]$Body) {
    $a = [Collections.Generic.List[string]]::new(); $q = [Collections.Generic.List[string]]::new()
    $lines = @($Body -split '\r?\n'); $flags = Get-QuoteFlags $lines
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($flags[$i]) { $q.Add(($lines[$i].TrimStart() -replace $script:QuoteMarkRx, '')) } else { $a.Add($lines[$i]) }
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
            @('c', $script:ProseIdRx))) {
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
    $real = if ($Quoted -and $flags -contains $true) { Get-BlockquoteFlags $lines } else { $null }
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $t = $lines[$i].TrimStart()
        $isQuote = $flags[$i]
        if ($isQuote -ne $Quoted -or ($isQuote -and -not $real[$i])) { continue }
        if ($isQuote) { $t = $t -replace $script:QuoteMarkRx, '' }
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
#   - names and quotes nothing: then it resolves the one ask that stood when it was posted (created before it; asks answered earlier or posted after it do not stand; a later edit does not remove an ask from the set it saw), and only when exactly one stood and its revision is not newer than the reply; with two or more it resolves none, and an edit of B never lets the old reply transfer to A (Dot r2 B2).
# A quoted line that two asks share, or an ask and another owner comment, names neither (ambiguous). LIMIT: only owner comments are compared. Every doubt keeps the ask open: a wake is cheap, a silence is not. Review-thread replies answer nothing (the scan's rule).
# -NoBare: one endpoint was read over several pages, which are not one snapshot (a deletion between page reads shifts an older comment past the page boundary), so the set
# of asks that stood is not known and an untargeted reply resolves nothing (pass 3 A13/A14).
# -LostAt (r12, pass 12 A8): the PR's history was rebuilt after it was lost, and a comment deleted before this moment is gone without a tombstone: a reply posted at or before
# it may have seen such a rival, so it counts one unseen rival (no bare close, no quote target, no untyped id), exactly as an unsure comment does.
function Get-UnhandledAsks($IssueRows, $PullRows, [bool]$NoBare = $false, $LostAt = $null) {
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
            if ($c.kind -eq 'ask') { $asks.Add(@{ src = $pair[0]; id = [string]$c.id; row = $c; made = $made; at = $upd; done = $false; doneEff = $null; over = [bool]$c['qx'] }) }
            # every other owner row, answers included whatever their stamps: one stamped in the reply's own second may have been an ask edited inside that second (pass 3 A2)
            else { $edited.Add(@{ src = $pair[0]; id = [string]$c.id; made = $made; at = $upd; lh = @($c['lh']); lx = [bool]$c['lx'] }) }
        }
    }
    $answers = @(@($IssueRows) | Where-Object { $_.kind -eq 'answer' } | Sort-Object { ToUtc $_.updated }, { ToUtc $_.created }, { $_.id })
    foreach ($r in $answers) {
        $at = ToUtc $r.created      # an ask resolves only when its last edit is older than the reply was first posted
        $eff = ToUtc $r.updated     # the moment this reply's current text existed: the asks that stood and the lines they carried are judged at this time
        $self = [string]$r.id
        # may have existed by then (made at or before) and may have changed since (updated at or after); the reply itself is not one of them
        $others = @(@($asks) + @($edited) | Where-Object { -not ($_.src -eq 'issue' -and $_.id -eq $self) })
        # r10 (sol r8 B3): a comment is unsure when it may have changed at ANY time from the reply's first posting on, not only from its last edit: an edited reply was written, in its current text,
        # at $eff, but what it saw of the others is only known from $at. For a reply never edited the two are the same moment.
        $unsure = @($others | Where-Object { $_.made -le $eff -and $_.at -ge $at }).Count
        $hazy = [int]($null -ne $LostAt -and ($null -eq $at -or $at -le $LostAt))
        $unsure += $hazy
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
                $rival = @($edited | Where-Object { $_.id -eq $tid -and $_.src -ne $hit[0].src -and $_.made -le $eff -and $_.at -ge $at })
                if ($rival.Count -gt 0 -or $hazy) { continue }
            }
            if ($hit.Count -eq 1 -and -not $named.Contains($hit[0])) { $named.Add($hit[0]) }
        }
        # an answer that quotes ANY text (qr) was pointed at the comment it quotes, so it is targeted, and a quote that names no ask closes none: not a line past the cap (A4), not a
        # comment link (r6 B2), not a line of a comment that is no ask, of another account, or of nobody, however short (r16, pass 13 A2)
        if ($r['qx'] -or $r['qr']) { $targeted = $true }
        foreach ($h in @($r.qh)) {
            if (-not $h -or $r['qx']) { continue }
            # a reliable carrier carried this line, unchanged, strictly before the reply's text existed
            $reliable = @($asks | Where-Object { $_.at -lt $eff -and @($_.row.qh) -contains [string]$h })
            # an owner comment that is no ask and carries the line too (or more lines than are kept) may be the one that was quoted: the line then names neither (r16, pass 13 A2)
            $alsoIn = @($edited | Where-Object { -not ($_.src -eq 'issue' -and $_.id -eq $self) -and $_.made -le $eff -and ($_.lx -or $_.lh -contains [string]$h) })
            if ($reliable.Count -eq 1 -and $alsoIn.Count -eq 0 -and $unsureQ -eq 0 -and -not $named.Contains($reliable[0])) { $named.Add($reliable[0]) }
        }
        if ($targeted) {
            # doneEff: when the answer that closed it had its current text; a later bare reply counts the ask as gone only when that moment is STRICTLY before it was posted
            foreach ($a in $named) { if ($a.at -lt $at) { if (-not $a.done) { $a.doneEff = $eff }; $a.done = $true } }
        } elseif ($null -ne $at -and $null -ne $eff -and $eff -eq $at -and -not $r['ed']) {
            # (r10, sol r8 B3: a reply seen to have changed inside one stamp second is an edited reply whatever its stamps say)
            # Only a reply that was NEVER EDITED can rely on the asks that stood when it was posted (pass 7 A1): an edited one may have said something else then (named another ask,
            # or nothing), and its last edit time would supply a certainty it never had. An edited untargeted reply resolves nothing.
            # The asks that STOOD when this reply was posted are the ones that already existed then (created before it), whatever their later edits: an ask edited after the reply
            # still counted as one of the asks the reply saw, and so does a comment that was edited into something else after it (A1). Counting by the ask's current updated time let an edit
            # of B make A look like the sole ask (Dot r2 B2). An ask closed by an answer whose text existed only in the reply's own second (or later) still stood (pass 7 A1 sibling).
            $standing = @($asks | Where-Object { $_.made -le $eff -and -not ($_.done -and $null -ne $_.doneEff -and $_.doneEff -lt $at) })
            $phantom = @($edited | Where-Object { -not ($_.src -eq 'issue' -and $_.id -eq $self) -and $_.made -le $eff -and $_.at -ge $eff }).Count + $hazy
            # the reply answers the one standing ask only for the revision it saw: an edit after the reply keeps that ask open (the old reply never answers the new revision)
            if (-not $NoBare -and $standing.Count -eq 1 -and $phantom -eq 0 -and -not $standing[0].done -and $standing[0].at -lt $at) { $standing[0].done = $true; $standing[0].doneEff = $eff }
        }
    }
    return @($asks | Where-Object { -not $_.done })
}

# ---------------------------------------------------------------- comment rows -> compact owner rows (no text is kept)
# kind: answer (ACK: / DISTINGUISH: first, or the marker) beats ask (HasAskText, the scan's own test). A row of the wrong SHAPE is unparsable (the whole endpoint is UNKNOWN, never
# "no asks") (A6): the id must be a JSON number, the times readable, user an object whose login is a string; for an owner row the body must be a string.
# r10 (sol r8 B5): the thread census (cos-thread-ask-census.ps1, the board scan's Test-ThreadAskText) also calls an ask a heading that holds "CoS ask" and a Grok "G<n> ... ask" header;
# HasAskText alone misses both, so an owner ask on a PR with no bus file read as chatter. A lane's own publication comment (its first line is an Adversary verdict or "<card> r<n>: head")
# quotes the ask it answers in that heading and is never an ask. These two markers are the census's own, verbatim; the ask test proper stays the scan's HasAskText.
function Test-CensusAsk([string]$Body) {
    $lines = @($Body -split '\r?\n')
    $fi = 0; while ($fi -lt $lines.Count -and $lines[$fi].Trim() -eq '') { $fi++ }
    if ($fi -ge $lines.Count) { return $false }
    # r12 (pass 12 A7): a publication header excludes only ITSELF (the heading that quotes the ask it answers); a census heading of its own further down is still an ask
    if ($lines[$fi] -match '^\s*#{1,3}\s+Adversary\s+verdict,\s+pass\s+\d+\b' -or $lines[$fi] -match '^\s*#{1,3}\s+.*\br\d+\w*:\s+head\b') { $Body = @($lines | Select-Object -Skip ($fi + 1)) -join "`n" }
    return [bool]($Body -match '(?m)^#{1,3}\s.*CoS ask' -or $Body -match '(?m)^#{1,3}\s+(Grok\s+)?G\d+\b.*\bask\b')
}
function ConvertTo-OwnerRows($Rows, [long]$Pr, $Prior = $null) {
    $byId = @{}; $rawById = @{}
    # the rows of the previous read (r10, sol r8 B3): a reply whose classified content changed between two reads under one revision stamp was edited inside that stamp second
    $priorById = @{}; foreach ($pr0 in @($Prior)) { if ($pr0 -is [hashtable] -and $pr0['id'] -is [string]) { $priorById[$pr0['id']] = $pr0 } }
    foreach ($c in $Rows) {
        # the id is a JSON integer (not an array, a float or a string) and both stamps are JSON strings (pass 6 A9)
        if (-not $c.PSObject.Properties['id'] -or ($c.id -isnot [int] -and $c.id -isnot [long]) -or ([string]$c.id) -notmatch '^\d{1,20}$') { return $null }
        $id = [string]$c.id
        if (-not $c.PSObject.Properties['user'] -or $c.user -isnot [pscustomobject] -or -not $c.user.PSObject.Properties['login'] -or $c.user.login -isnot [string]) { return $null }
        if (($c.PSObject.Properties['created_at'] -and $c.created_at -isnot [string]) -or ($c.PSObject.Properties['updated_at'] -and $c.updated_at -isnot [string])) { return $null }
        # The same id twice (offset pages shifted while they were read): the copies are compared as WHOLE RAW ROWS (body, login, stamps with their sub-second digits, every field),
        # for every row, owner or not, before anything is classified (pass 7 A9; pass 6 A8; r6 B5; pass 5 A10). Two copies that differ in anything cannot be ordered with
        # certainty, so the read is unparsable and retried next pass, never resolved by keeping one; identical copies are one comment.
        $raw = Get-RowSig $c
        if ($null -eq $raw) { return $null }
        if ($rawById.ContainsKey($id)) { if ($rawById[$id] -cne $raw) { return $null }; continue }
        $rawById[$id] = $raw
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
        elseif ((HasAskText $body) -or (Test-CensusAsk $body)) { $kind = 'ask' }
        # an owner comment that is neither may have been an ask at an earlier moment (edited later, or inside its own second, which the whole-second stamps cannot show): it is
        # kept as kind=edited (times only) so that Get-UnhandledAsks counts it among the comments a reply may have seen (A1; pass 3 A2); it is never reported as an ask itself
        if (-not $kind) { $kind = 'edited' }
        $row = @{ id = $id; created = (Fmt $created); updated = (Fmt $updated); kind = $kind; ids = @(); qh = @(); qx = $false; qr = $false }
        # a digest of the whole body (never the text), for EVERY owner row (r12, pass 12 A1): two texts of one answer that name the same asks ("ACK: investigating",
        # "ACK: ready") are still two texts, and only the digest tells them apart
        $bodyDigest = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($body))).Substring(0, 16).ToLowerInvariant()
        # reply targeting keeps hashes and ids only, never text: an answer names the comment ids it addresses (in its AUTHORED lines) and hashes the lines it quotes; an ask hashes its own lines.
        # A quote does not have to name an ask, but the reply was pointed at something: qr marks any quoted text, and such a reply never falls back to the bare-ACK rule (r6 B2; r16).
        if ($kind -eq 'answer') {
            $row.ids = @(Get-NamedCommentIds $sp.authored $Pr)
            $row.qr = [bool]($sp.quoted -match '\S')
            $lh = Get-LineHashes $body $true; $row.qh = @($lh.h); $row.qx = [bool]$lh.over
        }
        # lh, lx: the lines a comment that is no ask carries itself, so a quote of one of them is never taken for a quote of an ask (r16, pass 13 A2)
        if ($kind -ne 'ask') { $lh = Get-LineHashes $body $false; $row.lh = @($lh.h); $row.lx = [bool]$lh.over }
        else {
            $lh = Get-LineHashes $body $false; $row.qh = @($lh.h); $row.qx = [bool]$lh.over
            # a digest of the whole body (never the text): the wake key tells two revisions apart even when they share an updated_at second (A20)
            $row.bh = $bodyDigest
        }
        # sig: what the decision reads of this comment, and the digest of its whole text (r12). ed: it is KNOWN to have been edited after it was first seen, even when the whole-second
        # stamps show no edit; sticky once set. A prior row without a sig (an older cache, history from another binding) proves nothing and is never compared.
        $row.sig = "$($row.kind)|$($row.ids -join ',')|$($row.qh -join ',')|$($row.qx)|$($row.qr)|$bodyDigest"
        $row.ed = $false
        $p0 = $priorById[$id]
        if ($null -ne $p0) {
            if ($p0['ed'] -is [bool] -and $p0['ed']) { $row.ed = $true }
            elseif ($p0['sig'] -is [string] -and $p0['sig'] -ne '' -and $p0['sig'] -cne $row.sig) { $row.ed = $true }
        }
        $byId[$id] = $row
    }
    return , @($byId.Values | Sort-Object { ToUtc $_.created }, { $_.id })
}
$ownerRowsParser = { param($b) ConvertTo-RowList $b }

# ---------------------------------------------------------------- state
function New-State { return @{ schema = 'pr-ask-etag-state.v1'; list = $null; prs = @{} } }
$stateWarn = ''
$state = New-State
# The state text on disk right now; $null = no file (a directory in its place is no state file: the pass runs from empty and its save then fails as state-write-failed).
function Read-StateText {
    if (-not (Test-Path -LiteralPath $stateFull -PathType Leaf)) { return $null }
    return [IO.File]::ReadAllText($stateFull, [Text.Encoding]::UTF8)
}
# r16 (pass 13 A4): assert holds no lock, so a watcher may save between its read of the state and its last read of GitHub. That save may hold a comment that was deleted since and
# is in neither thing assert read, so a state that is not the same text, last written at the same moment, is no history to decide from (pass 14 A2: the old text put back is a second
# replacement; a pass that changes nothing writes nothing, see Save-State). The watcher itself reads the state under its lock.
# LIMIT: a watcher pass that has read a comment but not saved it yet is not on disk; for this assert that comment was never seen.
function Test-StateReplaced {
    try { $now = Read-StateText; if ([IO.File]::GetLastWriteTimeUtc($stateFull) -ne $stateStamp) { return $true } } catch { return $true }
    return [bool]((($null -eq $now) -ne ($null -eq $stateText)) -or -not [string]::Equals([string]$now, [string]$stateText, [StringComparison]::Ordinal))
}
$stateText = $null
$stateStamp = [IO.File]::GetLastWriteTimeUtc($stateFull)   # taken before the text, so a save between the two reads as a change (no file has the fixed date of 1601)
if (Test-Path -LiteralPath $stateFull -PathType Leaf) {
    # A state file that EXISTS but cannot be read right now (locked, permission, I/O) is not an empty state: starting from empty would stage every open ask again and then overwrite
    # the real state once it is readable. The watch stops UNKNOWN and leaves the file alone (A12). Assert stops too (pass 5 A2): the state holds the rows it would need to see a deleted
    # rival, and an assert that went on from an empty state could report a clean push.
    try { $stateText = Read-StateText }
    catch { Stop-Early "UNKNOWN pr=- reason=state-read-failed path=$stateFull ($($_.Exception.GetType().Name); the state is left as it is)" }
    if ($null -ne $stateText) {
        try {
            # -NoEnumerate: a one-element array root stays an array and is refused, never unwrapped into a state (A7)
            $loaded = ConvertFrom-Json -InputObject $stateText -AsHashtable -NoEnumerate -DateKind String -ErrorAction Stop
            # the schema must BE the string: -ceq on an array returns its matching elements, which are truthy (pass 7 A3)
            if ($loaded -is [hashtable] -and $loaded['schema'] -is [string] -and $loaded['schema'] -ceq 'pr-ask-etag-state.v1' -and $loaded['prs'] -is [hashtable]) { $state = $loaded }
            else { $stateWarn = 'state-unreadable not-a-state-file' }
        } catch { $stateWarn = 'state-unreadable not-json' }
    }
}
# an assert never reads a directory (or any other non-file) as "no history": the history it would have held is unknown (pass 6 A3)
elseif ($assertMode -and (Test-Path -LiteralPath $stateFull)) { $stateWarn = 'state-unreadable not-a-file' }
# r13: a state that could not be understood is lost history for EVERY PR, not only for the one run that says so. The state keeps lostAt: 'pending' until a read of the open
# list gives the server time, then that time plus the deletion margin. Every PR entry made under it starts with that lostAt (New-PrEntry), so a reply posted before the loss
# never closes by the bare rule, and one posted after it is unaffected.
if ($stateWarn) { $state['lostAt'] = 'pending' }
# A cache (etag + classified rows) is reused only under the settings that built it (A6): owner login, ack marker, repo, the compiled ask function and the row shape. A 304 then
# means "unchanged since a read made under THESE settings"; any other binding drops every etag and row (the emitted wake keys survive: they are about revisions, not settings).
$ownerKey = $OwnerLogin.Trim().ToLowerInvariant()
$askFnHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes([string]$askFnText))).Substring(0, 16).ToLowerInvariant()
# each text is length-prefixed, so a marker that holds "|marker=" can never read as another field (r6 A9); v5: rows carry qr; v6: a full first page keeps no tag (a v5 cache may hold one)
# v7: the repository is bound as GitHub compares it, case-insensitively (pass 7 A4): another spelling of the same slug is the same history; sub-second stamps are kept.
$repoKey = $Repo.ToLowerInvariant()
# v8 (r11, sol r8 B7): gh reads GH_HOST, so one owner/repo slug on another GitHub host is another repository: the host is part of the binding (unset = github.com, gh's default).
$hostKey = if ([string]::IsNullOrWhiteSpace($env:GH_HOST)) { 'github.com' } else { $env:GH_HOST.Trim().ToLowerInvariant() }
# v9 (r12, pass 12 A1): every owner row's sig carries its body digest, so a v8 sig of an answer is not comparable (history from it keeps ed, never sig)
# v10 (r16, pass 13 A2): rows that are no ask carry lh and lx, and qr marks any quoted text (a v9 row marks a quoted comment link only)
$binding = "rows.v10|owner=$($ownerKey.Length):$ownerKey|marker=$($AckMarker.Length):$AckMarker|repo=$($repoKey.Length):$repoKey|host=$($hostKey.Length):$hostKey|ask=$askFnHash"
# Rows kept for HISTORY only (pass 3 A3): ids and times, no etag, kind=edited. They answer no 304 (etag '') and classify nothing; they only let the next full read see that
# a comment the watcher saw before is gone (its tombstone), after a binding change or while a PR is closed.
# A row (or an entry) that cannot be read back is LOST history, never skipped in silence (pass 7 A3): the entry carries lost=true, and the pass that would rely on it reports
# UNKNOWN once (the next full read rebuilds the entry, as on a cold start).
# r12 (pass 12 A2): a history row keeps what is KNOWN about the comment's edits: ed (sticky) always, and its sig when the history stays under the binding that wrote it
# (a close and reopen, a cache that failed validation), so a reply seen to change inside one stamp second never turns back into an unedited one. Under a new binding (-KeepSig
# $false) the sig was computed by other settings and proves nothing; ed still holds. lostAt (A8) is carried as it is.
function ConvertTo-HistoryEntry($Entry, [bool]$KeepSig = $true) {
    if ($null -eq $Entry) { return $null }
    $lost = Test-HistoryLost $Entry
    if ($Entry -isnot [hashtable] -or $Entry['rows'] -isnot [array]) { return @{ etag = ''; multipage = $false; rows = @(); lost = $true } }
    $rows = [Collections.Generic.List[object]]::new()
    foreach ($r in $Entry['rows']) {
        if ($r -isnot [hashtable] -or $r['id'] -isnot [string] -or $r['id'] -notmatch '^\d{1,20}$') { $lost = $true; continue }
        $c = ToUtc $r['created']; $u = ToUtc $r['updated']
        if ($null -eq $c -or $null -eq $u -or $u -lt $c) { $lost = $true; continue }
        $h = @{ id = $r['id']; created = (Fmt $c); updated = (Fmt $u); kind = 'edited'; ids = @(); qh = @(); qx = $false; qr = $false; lh = @(); lx = $false; tomb = ($r['tomb'] -is [bool] -and $r['tomb']) }
        # an edit flag or a sig that is missing or of the wrong type cannot say what it knew: that row's edit history is lost (r16, pass 14 A7: every row is written with both)
        $h.ed = $false; $h.sig = ''
        if ($r['ed'] -isnot [bool]) { $lost = $true } else { $h.ed = $r['ed'] }
        if ($r['sig'] -isnot [string]) { $lost = $true } elseif ($KeepSig) { $h.sig = $r['sig'] }
        $rows.Add($h)
    }
    $e = @{ etag = ''; multipage = $false; rows = @($rows) }
    if ($lost) { $e['lost'] = $true }
    $la = Get-LostAt $Entry
    if ($null -ne $la) { $e['lostAt'] = Fmt $la }
    return $e
}
function New-LostPrEntry { return @{ issues = @{ etag = ''; multipage = $false; rows = @(); lost = $true }; pulls = @{ etag = ''; multipage = $false; rows = @(); lost = $true }; emitted = @{} } }
# A PR with no entry yet. Under a state-level lostAt (the whole state was lost once) it is no clean cold start: a comment of it may have been seen and then deleted before that
# moment. A lostAt that is still 'pending', or does not read back, bounds every reply ($script:NoDate).
function New-PrEntry {
    if (-not $state.ContainsKey('lostAt')) { return @{ issues = $null; pulls = $null; emitted = @{} } }
    $at = Get-LostAt $state
    $la = Fmt $(if ($null -eq $at) { $script:NoDate } else { $at })
    return @{ issues = @{ etag = ''; multipage = $false; rows = @(); lostAt = $la }; pulls = @{ etag = ''; multipage = $false; rows = @(); lostAt = $la }; emitted = @{} }
}
# r12 (pass 12 A9): an entry is lost unless its lost flag is ABSENT or the JSON boolean false: a string "true", a number or an array cannot say the history is whole. A lostAt
# that does not read back as a time the watcher wrote is lost too.
function Test-HistoryLost($Entry) {
    if ($Entry -isnot [hashtable]) { return $false }
    if ($Entry.ContainsKey('lost') -and -not ($Entry['lost'] -is [bool] -and -not $Entry['lost'])) { return $true }
    if ($Entry.ContainsKey('lostAt') -and $null -eq (Get-LostAt $Entry)) { return $true }
    return $false
}
# r12 (pass 12 A8): lostAt = the moment up to which the endpoint's history is known to be INCOMPLETE (a rebuild after lost history: the server time of the read that rebuilt
# it plus the deletion margin, $script:NoDate when that read had no Date). A comment deleted before then may have stood at any reply posted up to it and is never seen again,
# so such a reply decides nothing that a rival would change (Get-UnhandledAsks -LostAt). It is sticky: a later rebuild keeps the later of the two.
function Get-LostAt($Entry) {
    if ($Entry -isnot [hashtable] -or $Entry['lostAt'] -isnot [string]) { return $null }
    $d = ToUtc $Entry['lostAt']
    if ($null -eq $d -or (Fmt $d) -cne $Entry['lostAt']) { return $null }
    return $d
}
# compared CASE-EXACTLY (-cne): the marker test is ordinal, so a cache built under MARK never answers for mark (A5)
if ($state['binding'] -isnot [string] -or $state['binding'] -cne $binding) {
    # History belongs to the OWNER whose rows it holds (pass 7 A5): rows of another owner are no history for this one (they would turn into tombstones of comments that still
    # exist). They are dropped, never converted. A state whose binding cannot be read does not say whose rows it holds: that history is lost (UNKNOWN once), not trusted.
    $ownerTag = "|owner=$($ownerKey.Length):$ownerKey|"
    $bindingReadable = ($state['binding'] -is [string] -and $state['binding'] -cmatch '^rows\.v\d+\|owner=')
    $sameOwner = ($bindingReadable -and ($state['binding'] -creplace '^rows\.v\d+', '').StartsWith($ownerTag, [StringComparison]::Ordinal))
    $state['list'] = $null
    foreach ($k in @($state['prs'].Keys)) {
        if ($state['prs'][$k] -isnot [hashtable]) { continue }
        foreach ($ep in 'issues', 'pulls') {
            $old = $state['prs'][$k][$ep]
            if ($null -eq $old) { continue }
            if ($sameOwner) { $state['prs'][$k][$ep] = ConvertTo-HistoryEntry $old $false }
            elseif ($bindingReadable) { $state['prs'][$k][$ep] = $null }
            else { $state['prs'][$k][$ep] = @{ etag = ''; multipage = $false; rows = @(); lost = $true } }
        }
    }
    $state['binding'] = $binding
}
# PR numbers and comment ids belong to ONE repository: a state written for another repo is no history here, whatever else its binding says (pass 6 A17). The slug is compared
# as GitHub compares it, case-insensitively (pass 7 A4): another spelling of this repository is this repository.
if ($state['repo'] -is [string] -and -not [string]::Equals($state['repo'], $Repo, [StringComparison]::OrdinalIgnoreCase)) { $state['prs'] = @{}; $state['list'] = $null }
$state['repo'] = $Repo
# ... and to one host (r11, sol r8 B7): a state written for the same slug on another host holds another repository's numbers and ids, never history here
if ($state.ContainsKey('host') -and ($state['host'] -isnot [string] -or $state['host'] -cne $hostKey)) { $state['prs'] = @{}; $state['list'] = $null }
$state['host'] = $hostKey
# The state with the keys of every table in ordinal order: a hashtable built anew (a closed PR's rows on every pass, an open one's after a full read) has another key order in
# every process, and the same state must be the same text (r16).
function ConvertTo-SortedState($Value) {
    if ($Value -is [Collections.IDictionary]) {
        $keys = [string[]]@($Value.Keys); [Array]::Sort($keys, [StringComparer]::Ordinal)
        $o = [Collections.Specialized.OrderedDictionary]::new()
        foreach ($k in $keys) { $v = $Value[$k]; $o.Add($k, $(if ($v -is [Collections.IDictionary] -or $v -is [Collections.IList]) { ConvertTo-SortedState $v } else { $v })) }
        return $o
    }
    $l = [object[]]::new($Value.Count)
    for ($i = 0; $i -lt $l.Length; $i++) { $v = $Value[$i]; $l[$i] = if ($v -is [Collections.IDictionary] -or $v -is [Collections.IList]) { ConvertTo-SortedState $v } else { $v } }
    return , $l
}
function Save-State {
    if ($assertMode) { return $true }   # assert is read-only on the state: it never consumes a wake and never races the watcher's write
    try {
        $dir = Split-Path -Parent $stateFull
        if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        # a replacement would split a hard-linked name off into a file of its own (pass 7 A13): such a state is not written
        if (Test-StateHardLinked) { return $false }
        $text = [string](ConvertTo-Json -InputObject (ConvertTo-SortedState $state) -Depth 10)
        # the file already holds exactly this: a pass that changed nothing writes nothing, so it is no change to an assert either (r16, pass 14 A2)
        if ([string]::Equals((Read-StateText), $text, [StringComparison]::Ordinal)) { return $true }
        # one name, owned by the holder of the lock: a save that fails half-way leaves one file, and the next save writes over it and moves it away (r16, pass 13 A8)
        $tmp = "$stateFull.tmp"
        [IO.File]::WriteAllText($tmp, $text, [Text.UTF8Encoding]::new($false))
        [IO.File]::Move($tmp, $stateFull, $true)
        return $true
    } catch { return $false }
}

# A cached entry is used only when every row is well formed; anything else is no cache (the endpoint is then read in full, never trusted to a 304) (A7).
function Test-CachedRow($R, [string]$Shape) {
    if ($R -isnot [hashtable]) { return $false }
    if ($Shape -eq 'list') {
        # the same int range as a fresh row (pass 7 A6): every later step selects and compares the PR as a number that must fit an int
        return ($R.ContainsKey('n') -and ($R['n'] -is [int] -or $R['n'] -is [long]) -and $R['n'] -gt 0 -and $R['n'] -le [int]::MaxValue -and $R.ContainsKey('branch') -and $R['branch'] -is [string])
    }
    # every field, every element (A7): id digits; times canonical (exactly what Fmt writes) and updated >= created; kind known; ids digit strings; qh 16-hex strings; flags bools
    if ($R['id'] -isnot [string] -or $R['id'] -notmatch '^\d{1,20}$') { return $false }
    # kind must BE a string: a one-element array would pass -cnotcontains (pass 7 A3)
    if ($R['kind'] -isnot [string] -or @('ask', 'answer', 'edited') -cnotcontains $R['kind']) { return $false }
    # a time must PARSE: Fmt writes 'UNKNOWN' for an unreadable one, so the formatted text alone would pass the sentinel (r6 B6)
    foreach ($k in 'created', 'updated') { if ($R[$k] -isnot [string] -or $null -eq (ToUtc $R[$k]) -or (Fmt (ToUtc $R[$k])) -cne $R[$k]) { return $false } }
    if ((ToUtc $R['updated']) -lt (ToUtc $R['created'])) { return $false }
    foreach ($k in 'ids', 'qh') { if ($R[$k] -isnot [array]) { return $false } }
    # a tombstone is a history row (kind=edited, nothing else), and no row holds more line hashes than the writer keeps (pass 6 A20)
    if ($R['tomb'] -is [bool] -and $R['tomb'] -and $R['kind'] -cne 'edited') { return $false }
    if (@($R['qh']).Count -gt $script:LineCap) { return $false }
    foreach ($v in $R['ids']) { if ($v -isnot [string] -or $v -cnotmatch '^[irc]:\d{1,20}$') { return $false } }
    foreach ($v in $R['qh']) { if ($v -isnot [string] -or $v -cnotmatch '^[0-9a-f]{16}$') { return $false } }
    # qx and qr are written on every row of this binding: a row without them is not a row this watcher wrote (pass 5 A7)
    foreach ($k in 'qx', 'qr') { if (-not $R.ContainsKey($k) -or $R[$k] -isnot [bool]) { return $false } }
    if ($R.ContainsKey('tomb') -and $R['tomb'] -isnot [bool]) { return $false }
    # every row says whether it is known to be edited and what it was read as; only a history row may hold an empty sig (r16, pass 14 A7)
    if ($R['ed'] -isnot [bool] -or $R['sig'] -isnot [string] -or ($R['sig'] -eq '' -and $R['kind'] -cne 'edited')) { return $false }
    # an ask carries its body digest (the wake key needs it); no other row has one
    if ($R['kind'] -ceq 'ask') { if ($R['bh'] -isnot [string] -or $R['bh'] -cnotmatch '^[0-9a-f]{16}$') { return $false } }
    elseif ($R.ContainsKey('bh')) { return $false }
    # every other row carries its own lines (r16): without them a quote of this comment would read as a quote of an ask
    elseif ($R['lx'] -isnot [bool] -or $R['lh'] -isnot [array] -or @($R['lh']).Count -gt $script:LineCap) { return $false }
    else { foreach ($v in $R['lh']) { if ($v -isnot [string] -or $v -cnotmatch '^[0-9a-f]{16}$') { return $false } } }
    return $true
}
function Get-CachedEntry($Entry, [string]$Shape = 'owner') {
    if ($Entry -isnot [hashtable] -or -not $Entry.ContainsKey('rows') -or $Entry['rows'] -isnot [array]) { return $null }
    # an entry whose history was lost is no cache, whatever tag it holds: it is read in full and reported once (r10, sol r8 B2)
    if (Test-HistoryLost $Entry) { return $null }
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

    # the loss is dated by the first open-list read that carries a server Date (r13)
    if ($state.ContainsKey('lostAt') -and $state['lostAt'] -ceq 'pending' -and $lr.kind -eq 'ok' -and $null -ne $lr.date) { $state['lostAt'] = Fmt $lr.date.AddSeconds(300) }

    # 2. targets
    if ($assertMode) {
        $hit = @($prs | Where-Object { [long]$_.n -eq [long]$AssertNoUnhandled })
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
        $n = [long]$t.n
        if (-not $state['prs'].ContainsKey([string]$n)) { $state['prs'][[string]$n] = New-PrEntry }
        # an entry that is no table cannot say what it held: the history of BOTH endpoints is lost (UNKNOWN once), never reset to a cold start that reads as silence (r10, sol r8 B2)
        elseif ($state['prs'][[string]$n] -isnot [hashtable]) { $state['prs'][[string]$n] = New-LostPrEntry }
        $pe = $state['prs'][[string]$n]
        if ($pe['emitted'] -isnot [hashtable]) { $pe['emitted'] = @{} }
        if ($pe.ContainsKey('closed_at')) { $pe.Remove('closed_at') }   # reopened: its wake history (kept while it was closed) applies again
        # r12 (pass 12 A9): a PR entry is written with BOTH endpoint keys (null = never read): one without a key cannot say what that endpoint held, so it is lost, never a cold start
        foreach ($ep in @('issues', 'pulls')) { if (-not $pe.ContainsKey($ep)) { $pe[$ep] = @{ etag = ''; multipage = $false; rows = @(); lost = $true } } }
        $okAll = $true
        $owner = @{}
        $multi = $false
        $prLostAt = $null
        foreach ($ep in @('issues', 'pulls')) {
            $res = $resolved["$ep-$n"]
            $cache = Get-CachedEntry $pe[$ep]
            if ($res.kind -eq 'ok') {
                $hist = if ($cache) { $cache } else { ConvertTo-HistoryEntry $pe[$ep] }
                # a cold start has no history (null): no prior row to compare
                $priorRows = if ($hist -is [hashtable]) { @($hist['rows']) } else { @() }
                $rowsOwner = ConvertTo-OwnerRows $res.rows $n $priorRows
                if ($null -eq $rowsOwner) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable endpoint=$ep"); $unknown++; $okAll = $false; continue }
                if ($res.multipage) { $multi = $true }
                # a cached owner row missing from a fresh full read was DELETED: its tombstone (times only, kind=edited) keeps it among the comments an earlier reply may have
                # seen (A1). Its time is taken AFTER the read that missed it, plus a 300 s margin for clock skew against GitHub's stamps, so a reply posted between the pass start
                # and the deletion still finds it (pass 3 A1). LIMIT: a cold start, or a comment deleted before the watcher first saw it, has no tombstone.
                $kept = [Collections.Generic.List[object]]::new(); foreach ($x in $rowsOwner) { $kept.Add($x) }
                # a cache that fails validation still holds the ids and times it saw: they are kept as history (kind=edited) so a deletion is never forgotten because one OTHER row was bad (pass 5 A2)
                # history that could not be read back may have held the rival a reply saw: this pass decides nothing for the PR (UNKNOWN once); the fresh entry below replaces it (pass 7 A3)
                # r12 (pass 12 A8): the rebuilt entry stays marked: lostAt bounds the replies whose rivals may be gone for good (see Get-LostAt); a lostAt already held is kept
                $lostAt = Get-LostAt $pe[$ep]
                $la2 = Get-LostAt $hist; if ($null -ne $la2 -and ($null -eq $lostAt -or $la2 -gt $lostAt)) { $lostAt = $la2 }
                if ((Test-HistoryLost $pe[$ep]) -or (Test-HistoryLost $hist)) {
                    $out.Add("UNKNOWN pr=$n reason=history-unreadable endpoint=$ep (a cached row could not be read back; rebuilt from this read)"); $unknown++; $okAll = $false
                    $la2 = if ($null -ne $res.date) { $res.date.AddSeconds(300) } else { $script:NoDate }
                    foreach ($x in $rowsOwner) { foreach ($tv in @((ToUtc $x.created), (ToUtc $x.updated))) { if ($null -ne $tv -and $tv -gt $la2) { $la2 = $tv } } }
                    if ($null -eq $lostAt -or $la2 -gt $lostAt) { $lostAt = $la2 }
                }
                if ($hist) {
                    $freshIds = @{}; foreach ($x in $rowsOwner) { $freshIds[[string]$x.id] = $true }
                    # A deletion is dated by the SERVER (pass 7 A2): the read that missed the row was answered at its Date, so the deletion was no later than that; a 300 s margin is
                    # kept. The host clock is never used (it may be behind GitHub's). A read without a Date gives no bound: the deletion may be later than any reply ($script:NoDate).
                    $goneAt = if ($null -ne $res.date) { $res.date.AddSeconds(300) } else { $script:NoDate }
                    # ... and never earlier than any time this very read holds (pass 6 A21)
                    foreach ($x in $rowsOwner) { foreach ($tv in @((ToUtc $x.created), (ToUtc $x.updated))) { if ($null -ne $tv -and $tv -gt $goneAt) { $goneAt = $tv } } }
                    foreach ($old in @($hist['rows'])) {
                        if ($freshIds.ContainsKey([string]$old['id'])) { continue }
                        if ($old['tomb'] -is [bool] -and $old['tomb']) { $kept.Add($old); continue }
                        # never earlier than the row's own last revision or its creation: the host clock may have stepped back (pass 5 A12)
                        $seenGone = $goneAt
                        foreach ($tv in @((ToUtc $old['created']), (ToUtc $old['updated']))) { if ($null -ne $tv -and $tv -gt $seenGone) { $seenGone = $tv } }
                        $kept.Add(@{ id = [string]$old['id']; created = [string]$old['created']; updated = (Fmt $seenGone); kind = 'edited'; ids = @(); qh = @(); qx = $false; qr = $false; lh = @(); lx = $false; ed = $false; sig = ''; tomb = $true })
                    }
                }
                $pe[$ep] = @{ etag = $res.etag; multipage = [bool]$res.multipage; rows = @($kept) }
                if ($null -ne $lostAt) { $pe[$ep]['lostAt'] = Fmt $lostAt; if ($null -eq $prLostAt -or $lostAt -gt $prLostAt) { $prLostAt = $lostAt } }
                $owner[$ep] = @($kept)
            } elseif ($res.kind -eq 'notmod') {
                if ($null -eq $cache -or -not $res.trusted) { $out.Add("UNKNOWN pr=$n reason=not-modified-without-cache endpoint=$ep"); $unknown++; $okAll = $false; continue }
                $owner[$ep] = @($cache['rows'])
                if ($cache['multipage']) { $multi = $true }
                $la2 = Get-LostAt $cache; if ($null -ne $la2 -and ($null -eq $prLostAt -or $la2 -gt $prLostAt)) { $prLostAt = $la2 }
            } elseif ($res.unparsable) {
                $out.Add("UNKNOWN pr=$n reason=comments-unparsable endpoint=$ep"); $unknown++; $okAll = $false
            } else {
                $out.Add("UNKNOWN pr=$n reason=gh-failed endpoint=$ep $($res.err)"); $unknown++; $okAll = $false
            }
        }
        if (-not $okAll) { continue }
        # A wake mark holds the last revision printed for an ASK (r11, sol r8 B7): once a complete read shows that comment is no ask (edited to chatter or an answer, or deleted), the
        # mark is forgotten, so the ask coming back under the same updated_at and body (alpha, Thanks, alpha inside one second) is a new ask that wakes. Marks of comments this read
        # does not hold are kept (a closed and reopened PR keeps its wake history, A10). Assert never touches marks.
        if (-not $assertMode) {
            $kindNow = @{}
            foreach ($pair in @(@('issue', 'issues'), @('review', 'pulls'))) { foreach ($c in @($owner[$pair[1]])) { if ($null -ne $c) { $kindNow["$($pair[0]):$($c['id'])"] = [string]$c['kind'] } } }
            foreach ($ek in @($pe['emitted'].Keys)) { if ($kindNow.ContainsKey($ek) -and $kindNow[$ek] -cne 'ask') { $pe['emitted'].Remove($ek) } }
        }
        # handled = a later owner ANSWER issue comment that names the ask, or the one untargeted ACK that can only mean it (Get-UnhandledAsks); asks from either endpoint
        foreach ($a in (Get-UnhandledAsks $owner['issues'] $owner['pulls'] $multi $prLostAt)) {
            $askUtc = ToUtc $a.row.updated
            $unhandledTotal++
            if ($assertMode) { $out.Add("UNHANDLED pr=$n src=$($a.src) comment=$($a.row.id) ask_utc=$(Fmt $askUtc)"); continue }
            # wake dedupe = ONE mark per comment holding the LAST revision printed for it: updated_at (sub-second digits kept) AND a digest of the body, since two edits inside one
            # second share an updated_at (A20). A revision differs from the last one printed, or it wakes: alpha, beta, alpha inside one second wakes three times (pass 7 A12).
            $ekey = "$($a.src):$($a.row.id)"
            $rev = "$([string]$a.row.updated)#$([string]$a.row['bh'])"
            # a mark saved as 'pending' was staged but its print was never confirmed (the process stopped between the save and the print): it is delivered again (A12, at least once)
            # only a well-formed DELIVERED mark (the revision it was printed for) suppresses a wake; null, a bool or any other string re-delivers it (pass 3 A7)
            $had = $pe['emitted'].ContainsKey($ekey)
            $mark = $pe['emitted'][$ekey]
            if ($mark -is [string] -and $mark -ceq $rev) { continue }
            $pe['emitted'][$ekey] = 'pending'
            $script:marks.Add(@{ pe = $pe; key = $ekey; value = $rev; had = $had; prior = $mark })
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
            if ($pe -isnot [hashtable]) { $pe = New-LostPrEntry; $state['prs'][$k] = $pe }
            if ($pe['emitted'] -isnot [hashtable]) { $pe['emitted'] = @{} }
            # its rows are kept as HISTORY (no etag): on reopen the first full read still sees a comment deleted while it was closed (pass 3 A3)
            # (r12, pass 12 A9: an entry without an endpoint key holds lost history, never a cold start; A2: the history keeps each row's sig and edit flag)
            foreach ($ep in 'issues', 'pulls') { $pe[$ep] = if ($pe.ContainsKey($ep)) { ConvertTo-HistoryEntry $pe[$ep] } else { @{ etag = ''; multipage = $false; rows = @(); lost = $true } } }
            if (-not $pe.ContainsKey('closed_at') -or $null -eq (ToUtc $pe['closed_at'])) { $pe['closed_at'] = Fmt $nowUtc }
            elseif ((ToUtc $pe['closed_at']) -lt $nowUtc.AddDays(-30)) { $state['prs'].Remove($k) }
        }
    }
    if ($assertMode) {
        # after the last read of GitHub and before the verdict (r16, pass 13 A4)
        if (Test-StateReplaced) { $out.Add("UNKNOWN pr=$AssertNoUnhandled reason=state-changed-during-assert path=$stateFull (a watcher saved while this assert read: run it again)"); $unknown++ }
        $out.Add("ASSERT pr=$AssertNoUnhandled unhandled=$unhandledTotal unknown=$unknown")
    }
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
        # each mark goes back to what it held before this pass (the last revision printed, or nothing), so the retry wakes
        foreach ($m in $script:marks) { if ($m.had) { $m.pe['emitted'][$m.key] = $m.prior } else { $m.pe['emitted'].Remove($m.key) } }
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
        if (-not (Save-State)) {
            # the file still holds 'pending': the in-memory marks go back to it too, so a Loop run prints them once more next pass as the line says (r11), not only after a restart
            foreach ($m in $script:marks) { $m.pe['emitted'][$m.key] = 'pending' }
            Write-Output "WARN pr=- reason=state-delivered-mark-not-saved path=$stateFull (the wake(s) above stay pending and are printed once more next pass)"
        }
    }
    $code = if ($r.unknown -gt 0) { 20 } elseif ($r.new -gt 0 -or ($assertMode -and $r.unhandled -gt 0)) { 10 } else { 0 }
    if ($code -gt $worst) { $worst = $code }
    if ($assertMode -or -not $Loop) { break }
    if ($MaxPasses -gt 0 -and $pass -ge $MaxPasses) { break }
    if ($IntervalSec -gt 0) { Start-Sleep -Seconds $IntervalSec }
}
# a gh start that was cut off and has not returned, or a kill that was refused, is waited for once more (bounded) before exit; if it is still pending, say so (r10, sol r8 B6)
if ($script:orphans.Count -gt 0 -or $script:killRetries.Count -gt 0) {
    Wait-GhOrphans
    if ($script:orphans.Count -gt 0 -or $script:killRetries.Count -gt 0) { Write-Output "WARN pr=- reason=gh-process-not-reaped pending=$($script:orphans.Count + $script:killRetries.Count) (a gh child may still be running)" }
}
exit $worst
