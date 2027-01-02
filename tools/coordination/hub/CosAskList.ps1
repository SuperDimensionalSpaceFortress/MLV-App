# CosAskList.ps1 - COS-READERS-ALL-ADVISORS-1 r2: the list of open asks that cos-open-ask-scan.ps1 keeps between runs (dot-sourced by it). ASCII only, PowerShell 7.
# WHY: the 14-day window limits only where the scan looks for NEW asks on merged PRs. An ask found once is kept here and read again on every run until an answer is proven on its thread.
# FILE (<state folder>\cos-open-ask-list.json), one JSON object:
#   schema cos-open-ask-list.v1 | repo | gen (32 hex; a new one each time the list is started again) | marker {merged_at, pr} (the recovery pass has read every merged PR up to here; '' / 0 = none)
#   n (number of asks) | sha256 (over the text Get-AskListDigest builds) | asks [{pr, kind: comment|review, id, utc, url, seen}] (seen = start of the newest run that saw the ask open)
#   Beside it: <file>.born (the list existed once) and <file>.prev (the version before the last write).
# STATES of a read: new (never existed) | loaded | missing (it existed once) | unreadable (cut, not strict JSON, wrong count or digest, another repo) | locked. Only new and loaded are trusted;
#   the scan prints UNKNOWN pr=- reason=ask-list-<state> for the others. After missing / unreadable the next save starts a new gen from .prev with an empty marker, so the recovery pass runs again
#   from the start and the scan stays "not complete" until it has reached the end: a loss is never read as clean.
# TWO RUNS AT ONCE: a save takes a named mutex, reads the file again and merges its own changes into it (adds are a union; a removal needs this run's proof that the ask is answered AND no run
#   that started later saw it open; the marker only moves forward, inside one gen), then writes a temp file and renames it.

function Get-AskListKey($A) { return "$([int]$A.pr) $([string]$A.kind) $([string]$A.id)" }

# The longest time one save waits for the other run, in ms: never more than $CapMs and never past the run's budget.
function Get-AskListWaitMs([double]$BudgetLeftSec, [int]$CapMs = 10000) { return [int][Math]::Floor([Math]::Max(0.0, [Math]::Min([double]$CapMs, $BudgetLeftSec * 1000.0))) }

function Get-AskListDigest([string]$Repo, [string]$Gen, [string]$MarkAt, [int]$MarkPr, $Asks) {
    $sb = [Text.StringBuilder]::new()
    [void]$sb.Append("cos-open-ask-list.v1`n$Repo`n$Gen`n$MarkAt $MarkPr`n")
    foreach ($a in @($Asks)) { [void]$sb.Append("$([int]$a.pr)|$($a.kind)|$($a.id)|$($a.utc)|$($a.url)|$($a.seen)`n") }
    return ([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($sb.ToString()))) -replace '-', '').ToLowerInvariant()
}

function New-AskList([string]$State) { return @{ state = $State; gen = ''; markAt = ''; markPr = 0; asks = @{} } }

function Test-AskListTime([string]$S) { return ($S -cmatch '\A[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z\z' -and [datetimeoffset]::TryParse($S, [ref]([datetimeoffset]::MinValue))) }

# Text -> list, or $null when anything in it is not exactly what Save-AskList writes.
function ConvertFrom-AskListText([string]$Text, [string]$Repo) {
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse($Text); $r = $doc.RootElement
        $names = @($r.EnumerateObject() | ForEach-Object { $_.Name })
        if (($names -join ',') -cne 'schema,repo,gen,marker,n,sha256,asks') { return $null }
        if ($r.GetProperty('schema').GetString() -cne 'cos-open-ask-list.v1' -or $r.GetProperty('repo').GetString() -cne $Repo) { return $null }
        $l = New-AskList 'loaded'
        $l.gen = $r.GetProperty('gen').GetString()
        $m = $r.GetProperty('marker'); $l.markAt = $m.GetProperty('merged_at').GetString(); $l.markPr = $m.GetProperty('pr').GetInt32()
        if ($l.gen -cnotmatch '\A[0-9a-f]{32}\z' -or ($l.markAt -cne '' -and -not (Test-AskListTime $l.markAt))) { return $null }
        $rows = @(foreach ($e in $r.GetProperty('asks').EnumerateArray()) {
                if ((@($e.EnumerateObject() | ForEach-Object { $_.Name }) -join ',') -cne 'pr,kind,id,utc,url,seen') { return $null }
                [pscustomobject]@{ pr = $e.GetProperty('pr').GetInt32(); kind = $e.GetProperty('kind').GetString(); id = $e.GetProperty('id').GetString(); utc = $e.GetProperty('utc').GetString(); url = $e.GetProperty('url').GetString(); seen = $e.GetProperty('seen').GetString() }
            })
        if ($rows.Count -ne $r.GetProperty('n').GetInt32()) { return $null }
        foreach ($a in $rows) {
            if ($a.pr -lt 1 -or @('comment', 'review') -cnotcontains $a.kind -or $a.id -cnotmatch '\A[0-9]{1,20}\z' -or -not (Test-AskListTime $a.utc) -or -not $a.seen) { return $null }
            $k = Get-AskListKey $a; if ($l.asks.ContainsKey($k)) { return $null }; $l.asks[$k] = $a
        }
        if ($r.GetProperty('sha256').GetString() -cne (Get-AskListDigest $Repo $l.gen $l.markAt $l.markPr $rows)) { return $null }
        return $l
    } catch { return $null }
}

# A file that another process holds for a moment (a virus scan, a rename) is tried again; the last failure stands.
function Read-AskListText([string]$Path, [int]$Tries = 4, [int]$PauseMs = 100) {
    for ($i = 1; ; $i++) {
        try {
            $fs = [IO.FileStream]::new($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
            try { $sr = [IO.StreamReader]::new($fs, [Text.UTF8Encoding]::new($false, $true)); return @{ state = 'ok'; text = $sr.ReadToEnd() } } finally { $fs.Dispose() }
        } catch [IO.FileNotFoundException] { return @{ state = 'absent'; text = '' } }
        catch [IO.DirectoryNotFoundException] { return @{ state = 'absent'; text = '' } }
        catch [Text.DecoderFallbackException] { return @{ state = 'bad'; text = '' } }
        catch { if ($i -ge $Tries) { return @{ state = 'locked'; text = '' } }; Start-Sleep -Milliseconds $PauseMs }
    }
}

function Read-AskList([string]$Path, [string]$Repo) {
    $t = Read-AskListText $Path
    if ($t.state -ceq 'locked') { return (New-AskList 'locked') }
    if ($t.state -ceq 'absent') { return (New-AskList $(if ((Test-Path -LiteralPath "$Path.born") -or (Test-Path -LiteralPath "$Path.prev")) { 'missing' } else { 'new' })) }
    $l = if ($t.state -ceq 'ok') { ConvertFrom-AskListText $t.text $Repo } else { $null }
    if ($null -eq $l) { return (New-AskList 'unreadable') }
    return $l
}

# The list to write: $Disk = the file as it is now, $Prev = the asks of .prev (used only when the file was lost), $Loaded = what this run read at its start.
# $Open / $Closed: this run's asks (pr, kind, id, utc, url), $RunStart = when this run began (sortable text), $MarkAt / $MarkPr = how far its recovery pass got.
function Merge-AskList($Disk, $Prev, $Loaded, $Open, $Closed, [string]$RunStart, [string]$MarkAt, [int]$MarkPr) {
    $n = New-AskList 'loaded'
    if ($Disk.state -ceq 'loaded') { $n.gen = $Disk.gen; $n.markAt = $Disk.markAt; $n.markPr = $Disk.markPr; foreach ($k in $Disk.asks.Keys) { $n.asks[$k] = $Disk.asks[$k] } }
    else { $n.gen = [guid]::NewGuid().ToString('N'); if ($null -ne $Prev) { foreach ($k in $Prev.asks.Keys) { $n.asks[$k] = $Prev.asks[$k] } } }
    foreach ($c in @($Closed)) { if ($null -eq $c) { continue }; $k = Get-AskListKey $c; if ($n.asks.ContainsKey($k) -and [string]::CompareOrdinal([string]$n.asks[$k].seen, $RunStart) -le 0) { $n.asks.Remove($k) } }
    foreach ($o in @($Open)) {
        if ($null -eq $o) { continue }
        $k = Get-AskListKey $o
        $seen = if ($n.asks.ContainsKey($k) -and [string]::CompareOrdinal([string]$n.asks[$k].seen, $RunStart) -gt 0) { [string]$n.asks[$k].seen } else { $RunStart }
        $n.asks[$k] = [pscustomobject]@{ pr = [int]$o.pr; kind = [string]$o.kind; id = [string]$o.id; utc = [string]$o.utc; url = [string]$o.url; seen = $seen }
    }
    # the marker stands for "every older merged PR was read" of ONE list: progress made on a list that is gone does not count for the new one. A first list (new on both sides) takes this run's.
    $same = ($Disk.state -ceq 'loaded' -and $Loaded.state -ceq 'loaded' -and $Disk.gen -ceq $Loaded.gen) -or ($Disk.state -ceq 'new' -and $Loaded.state -ceq 'new')
    if ($same -and $MarkAt) { $c = [string]::CompareOrdinal($MarkAt, [string]$n.markAt); if ($c -gt 0 -or ($c -eq 0 -and $MarkPr -gt $n.markPr)) { $n.markAt = $MarkAt; $n.markPr = $MarkPr } }
    return $n
}

function ConvertTo-AskListText($L, [string]$Repo) {
    $rows = @($L.asks.Values | Sort-Object -Property @{ Expression = { [int]$_.pr } }, @{ Expression = { [string]$_.kind } }, @{ Expression = { [decimal]$_.id } })
    $o = [ordered]@{ schema = 'cos-open-ask-list.v1'; repo = $Repo; gen = $L.gen; marker = [ordered]@{ merged_at = [string]$L.markAt; pr = [int]$L.markPr }; n = $rows.Count
        sha256 = (Get-AskListDigest $Repo $L.gen $L.markAt $L.markPr $rows); asks = @($rows | ForEach-Object { [ordered]@{ pr = [int]$_.pr; kind = $_.kind; id = $_.id; utc = $_.utc; url = $_.url; seen = $_.seen } }) }
    return ((ConvertTo-Json -InputObject $o -Depth 5) + "`n")
}

# Returns @{ ok; why; list }. Nothing is written when ok = $false.
function Save-AskList([string]$Path, [string]$Repo, $Loaded, $Open, $Closed, [string]$RunStart, [string]$MarkAt, [int]$MarkPr, [int]$WaitMs) {
    $full = [IO.Path]::GetFullPath($Path)
    $nm = 'cos-ask-list-' + ([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($full.ToLowerInvariant()))) -replace '-', '').Substring(0, 40)
    $mx = $null; $have = $false; $tmp = "$full.tmp-$PID"
    try {
        try { $mx = [Threading.Mutex]::new($false, "Global\$nm") } catch [UnauthorizedAccessException] { $mx = [Threading.Mutex]::new($false, "Local\$nm") }
        try { $have = $mx.WaitOne($WaitMs) } catch [Threading.AbandonedMutexException] { $have = $true }   # the other run died while it held the mutex: the file is whole (temp file, then a rename)
        if (-not $have) { return @{ ok = $false; why = "mutex-busy wait_ms=$WaitMs"; list = $null } }
        $dir = Split-Path -Parent $full
        if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        $disk = Read-AskList $full $Repo
        if ($disk.state -ceq 'locked') { return @{ ok = $false; why = 'file-locked'; list = $null } }
        $prev = $null
        if (@('missing', 'unreadable') -ccontains $disk.state) { $pt = Read-AskListText "$full.prev"; if ($pt.state -ceq 'ok') { $prev = ConvertFrom-AskListText $pt.text $Repo } }
        $new = Merge-AskList $disk $prev $Loaded $Open $Closed $RunStart $MarkAt $MarkPr
        $u8 = [Text.UTF8Encoding]::new($false)
        if (-not (Test-Path -LiteralPath "$full.born")) { [IO.File]::WriteAllText("$full.born", "the open-ask list $([IO.Path]::GetFileName($full)) exists since $RunStart; a list that is gone while this file is here was lost`n", $u8) }
        [IO.File]::WriteAllText($tmp, (ConvertTo-AskListText $new $Repo), $u8)
        if ($disk.state -ceq 'loaded') { [IO.File]::Copy($full, "$full.prev", $true) }
        elseif ($disk.state -ceq 'unreadable') { [IO.File]::Copy($full, "$full.bad-$([datetime]::UtcNow.ToString('yyyyMMddTHHmmssfff'))", $true) }
        [IO.File]::Move($tmp, $full, $true)
        return @{ ok = $true; why = ''; list = $new }
    } catch {
        try { if ([IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) } } catch { }
        return @{ ok = $false; why = ((([string]$_.Exception.Message) -replace '[^\x21-\x7E]+', '_') -replace '=', ':'); list = $null }
    } finally { if ($have) { try { $mx.ReleaseMutex() } catch { } }; if ($null -ne $mx) { $mx.Dispose() } }
}
