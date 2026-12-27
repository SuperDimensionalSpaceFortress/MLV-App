# venue-staged-build-remote.ps1 - VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1. Runs ON the venue, sent whole over one ssh call by VenueChain.psm1 Invoke-VenueBuildCheckSsh
# (`pwsh -NoProfile -Command -`, one stdin line). It hashes the staged build where it lies, so the hub no longer pulls every byte of it over a slow share.
#
# READ-ONLY: it writes, renames and deletes nothing, starts no process and uses no WMI or CIM. It lowers its own priority and ends itself at maxSec (killing the local ssh does not
# prove that this process ended).
#
# Request: -Request <base64 of UTF-8 JSON> { nonce (32 hex), expectedHost, agentRoot (local drive path), manifestName, artifacts: { packageZip, exe, dll } (file names),
#          allowLeaseId ('' = none), busyProcessNames (array, -like patterns on the process name), maxSec }
# Answer:  ONE line, `VENUE_STAGED_BUILD_REMOTE <compact json>`:
#   state OK          every busy test read idle; manifest { state OK | MISSING, name, length, mtimeUtc, sha256, bytesBase64 }, manifestLast { state OK | MISSING, sha256 } and one entry per
#                     artifact in files[] { label, name, state OK | MISSING, length, mtimeUtc, sha256 }. With the manifest MISSING no artifact is opened (files is empty).
#   state BUSY        reason says what runs. At the first test no build file has been opened; at a later one the hash stopped there.
#   state UNKNOWN     a busy test could not be made (never idle)
#   state TIME_LIMIT  maxSec was reached
#   state FILE_ERROR  errorFile / error: a file that is there but could not be read (never MISSING)
#   state ERROR       error: a refused request, a wrong host, or anything else
# The verdict is the hub's. This script compares nothing with the manifest.
# ASCII only.
param([string]$Request = '')
$ErrorActionPreference = 'Stop'
$clock = [Diagnostics.Stopwatch]::StartNew()
$timer = $null; $lastTimer = $null
$out = [ordered]@{ schema = 'mlv-app/venue-staged-build-remote/v1'; nonce = ''; host = [Environment]::MachineName; state = 'ERROR'; reason = ''; error = ''; errorFile = ''
    manifest = $null; manifestLast = $null; files = @(); busyChecks = @(); elapsedMs = 0 }
$files = [Collections.Generic.List[object]]::new()
$busyChecks = [Collections.Generic.List[object]]::new()
$stage = [Text.StringBuilder]::new('VENUE_REMOTE_HARD_LIMIT blocked before the first busy test')   # what the hard end says on stderr
$maxManifestBytes = 262144
$maxMs = 15000.0
# a typed end: the state is set, then this is thrown to the one place that prints the line
$stop = { param($State, $Reason, $ErrorFile) $out.state = $State; if ($State -ceq 'BUSY' -or $State -ceq 'UNKNOWN') { $out.reason = [string]$Reason } else { $out.error = [string]$Reason }; $out.errorFile = [string]$ErrorFile; throw 'VENUE_REMOTE_STOP' }
$checkTime = { if ($clock.Elapsed.TotalMilliseconds -ge $maxMs) { & $stop 'TIME_LIMIT' "the remote limit of $([int]($maxMs / 1000)) s was reached" '' } }
$oneLine = { param($Text) ([string]$Text) -replace '\s+', ' ' }

# One busy test. Busy outranks unknown, and unknown is never idle.
$testBusy = {
    param($At)
    $busy = ''; $unknown = ''
    [void]$stage.Clear().Append("VENUE_REMOTE_HARD_LIMIT blocked in the $At busy test")
    try {
        # a marker, or one still being written (<id>.started.json.<hex>.tmp, or an older agent's <id>.started.json.tmp), is live as the quiet gate counts it; one the agent set
        # aside (.stale-/.corrupt-<ticks>) is not. One listing: a marker renamed from its tmp between two listings would be in neither.
        $markers = @([IO.Directory]::GetFiles((Join-Path $agentRoot 'running'), '*.started.json*') | Where-Object { $_ -match '\.started\.json((\.[^\\]+)?\.tmp)?$' })
        if ($markers.Length -gt 0) { $busy = "active job marker $([IO.Path]::GetFileName($markers[0]))" }
    } catch { $unknown = "running\ could not be listed: $(& $oneLine $_.Exception.Message)" }
    if (-not $busy) {
        try {
            foreach ($f in [IO.Directory]::GetFiles((Join-Path $agentRoot 'slot-holders'), '*.lease.json')) {
                $leaf = [IO.Path]::GetFileName($f)
                $text = $null
                try {
                    $fs = [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
                    try { $sr = [IO.StreamReader]::new($fs, [Text.UTF8Encoding]::new($false)); $text = $sr.ReadToEnd() } finally { $fs.Dispose() }
                } catch [IO.FileNotFoundException] { continue   # the lease ended between the listing and this read
                } catch { $unknown = "lease record $leaf could not be read: $(& $oneLine $_.Exception.Message)"; continue }
                $rec = $null; $doc = $null
                # The parser keeps the last of a repeated member: the pid or the start time of the live lease could be the one it dropped. So every object of the record is looked through, as
                # the hub looks through the reply (Find-VenueJsonDuplicateMember -All; the module is not on the venue), as deep as the parser reads (1024; the default of 64 would refuse a sound record).
                try {
                    $rec = $text | ConvertFrom-Json -NoEnumerate -ErrorAction Stop
                    $doc = [Text.Json.JsonDocument]::Parse($text, [Text.Json.JsonDocumentOptions]@{ MaxDepth = 1024 })
                    $open = [Collections.Generic.Stack[Text.Json.JsonElement]]::new(); $open.Push($doc.RootElement)
                    while ($open.Count) {
                        $e = $open.Pop()
                        if ($e.ValueKind -eq [Text.Json.JsonValueKind]::Object) {
                            $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
                            foreach ($m in $e.EnumerateObject()) { if (-not $seen.Add($m.Name)) { throw 'twice' }; $open.Push($m.Value) }
                        } elseif ($e.ValueKind -eq [Text.Json.JsonValueKind]::Array) { foreach ($x in $e.EnumerateArray()) { $open.Push($x) } }
                    }
                } catch { $rec = $null } finally { if ($null -ne $doc) { $doc.Dispose() } }
                if ($rec -isnot [Management.Automation.PSCustomObject]) { $unknown = "lease record $leaf is not one JSON object that names each member once"; continue }
                # the caller's own lease: the agent names the file by the id it writes inside, so both must say so (a record of another name is never exempt for what it claims to be)
                if ($allowLeaseId -and $rec.id -is [string] -and [string]::Equals($rec.id, $allowLeaseId, [StringComparison]::Ordinal) -and [string]::Equals($leaf, "$allowLeaseId.lease.json", [StringComparison]::OrdinalIgnoreCase)) { continue }
                if (-not ($rec.pid -is [int] -or $rec.pid -is [long]) -or $rec.pid -le 0 -or $rec.pid -gt [int]::MaxValue) { $unknown = "lease record $leaf names no usable pid"; continue }
                $proc = $null
                try { $proc = [Diagnostics.Process]::GetProcessById([int]$rec.pid) }
                catch [ArgumentException] { continue   # proven not alive: no process has that pid
                } catch { $unknown = "lease record $leaf could not be judged: $(& $oneLine $_.Exception.Message)"; continue }
                if (-not ($rec.startEpochMs -is [int] -or $rec.startEpochMs -is [long])) { $unknown = "lease record $leaf names no start time for its live pid $($rec.pid)"; continue }
                try { $startMs = [DateTimeOffset]::new($proc.StartTime.ToUniversalTime()).ToUnixTimeMilliseconds() }
                catch { $unknown = "lease record $leaf could not be judged: $(& $oneLine $_.Exception.Message)"; continue }
                # the agent's own tolerance (Test-EpochMillisClose, 2 s): further apart, the pid was reused and the lease's process is gone
                if ([Math]::Abs([double]($startMs - [long]$rec.startEpochMs)) -le 2000.0) { $busy = "active lease $leaf pid=$($rec.pid)"; break }
            }
        } catch { $unknown = "slot-holders\ could not be listed: $(& $oneLine $_.Exception.Message)" }
    }
    if (-not $busy) {
        try {
            foreach ($p in [Diagnostics.Process]::GetProcesses()) {
                foreach ($pattern in $busyProcessNames) { if ($p.ProcessName -like $pattern) { $busy = "running process $($p.ProcessName) pid=$($p.Id)"; break } }
                if ($busy) { break }
            }
        } catch { $unknown = "the processes could not be listed: $(& $oneLine $_.Exception.Message)" }
    }
    $state = $(if ($busy) { 'busy' } elseif ($unknown) { 'unknown' } else { 'idle' })
    $busyChecks.Add([ordered]@{ at = $At; state = $state })
    if ($busy) { & $stop 'BUSY' "$busy (at the $At test)" '' }
    if ($unknown) { & $stop 'UNKNOWN' "$unknown (at the $At test)" '' }
}

# One file, whole, under FileShare.Read as the leg job opens it: @{ missing; length; mtimeUtc; sha256; bytes }. Read in chunks with the clock looked at between them, and a chunk that does not
# come before the limit ends the script too.
$readFile = {
    param($Name, $KeepMax)
    $path = Join-Path $cacheDir $Name
    & $checkTime
    $fs = $null; $sha = $null
    [void]$stage.Clear().Append("VENUE_REMOTE_HARD_LIMIT blocked in the read of $Name")
    try {
        try { $fs = [IO.FileStream]::new($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read, 1) }
        catch [IO.FileNotFoundException] { return @{ missing = $true } }
        catch [IO.DirectoryNotFoundException] { return @{ missing = $true } }
        $len = $fs.Length
        if ($KeepMax -gt 0 -and $len -gt $KeepMax) { & $stop 'FILE_ERROR' "it is $len bytes, over the $KeepMax this check reads" $Name }
        $keep = $(if ($KeepMax -gt 0) { [IO.MemoryStream]::new() } else { $null })
        $sha = [Security.Cryptography.SHA256]::Create()
        $buf = [byte[]]::new(4194304)
        $total = 0L
        while ($true) {
            $read = $fs.ReadAsync($buf, 0, $buf.Length)
            if (-not $read.Wait([int][Math]::Max(0.0, $maxMs - $clock.Elapsed.TotalMilliseconds))) { & $stop 'TIME_LIMIT' "the remote limit of $([int]($maxMs / 1000)) s was reached in $Name after $total of $len bytes" '' }
            $n = $read.Result
            if ($n -le 0) { break }
            [void]$sha.TransformBlock($buf, 0, $n, $null, 0)
            if ($null -ne $keep) { $keep.Write($buf, 0, $n) }
            $total += $n
            if ($clock.Elapsed.TotalMilliseconds -ge $maxMs) { & $stop 'TIME_LIMIT' "the remote limit of $([int]($maxMs / 1000)) s was reached in $Name after $total of $len bytes" '' }
        }
        [void]$sha.TransformFinalBlock([byte[]]::new(0), 0, 0)
        if ($total -ne $len) { & $stop 'FILE_ERROR' "read $total bytes of $len" $Name }
        return @{ missing = $false; length = $total; mtimeUtc = [IO.File]::GetLastWriteTimeUtc($path).ToString('o', [Globalization.CultureInfo]::InvariantCulture)
            sha256 = ([BitConverter]::ToString($sha.Hash) -replace '-', '').ToLowerInvariant(); bytes = $(if ($null -ne $keep) { $keep.ToArray() } else { $null }) }
    } catch {
        if ($_.Exception.Message -ceq 'VENUE_REMOTE_STOP') { throw }
        $e = $_.Exception; while ($null -ne $e.InnerException) { $e = $e.InnerException }
        & $stop 'FILE_ERROR' (& $oneLine $e.Message) $Name
    } finally { if ($null -ne $sha) { $sha.Dispose() }; if ($null -ne $fs -and $out.state -cne 'TIME_LIMIT') { $fs.Dispose() } }
}

try {
    $rq = $null
    try { $rq = [Text.UTF8Encoding]::new($false, $true).GetString([Convert]::FromBase64String($Request)) | ConvertFrom-Json -NoEnumerate -ErrorAction Stop } catch { & $stop 'ERROR' 'the request is not base64 JSON' '' }
    if ($rq -isnot [Management.Automation.PSCustomObject]) { & $stop 'ERROR' 'the request is not one object' '' }
    if ([string]$rq.nonce -cnotmatch '^[0-9a-f]{32}\z') { & $stop 'ERROR' 'the request carries no 32-hex nonce' '' }
    $out.nonce = [string]$rq.nonce
    if (-not ($rq.maxSec -is [int] -or $rq.maxSec -is [long]) -or $rq.maxSec -lt 1 -or $rq.maxSec -gt 75) { & $stop 'ERROR' 'maxSec is not a whole number of 1 to 75' '' }
    $maxMs = [double]$rq.maxSec * 1000.0
    # the hard end, 2 s after the limit: the limit is looked at around and inside the file reads, and a system call that blocks anywhere else (a folder listing, a process query) would hold this
    # process on the venue for ever. A compiled delegate on a timer thread, since a script block could not run while this thread is blocked. Exit 3 is no answer to the hub.
    $x = [Linq.Expressions.Expression]
    $say = $x::Call($x::Constant([Console]::Error, [IO.TextWriter]), [IO.TextWriter].GetMethod('WriteLine', [type[]]@([object])), [Linq.Expressions.Expression[]]@($x::Constant($stage, [object])))
    $exit = $x::Call([Environment].GetMethod('Exit'), [Linq.Expressions.Expression[]]@($x::Constant(3)))
    $hardEnd = $x::Lambda([Threading.TimerCallback], $x::Block([Linq.Expressions.Expression[]]@($say, $exit)), [Linq.Expressions.ParameterExpression[]]@($x::Parameter([object], 'state'))).Compile()
    # counted from this script's start, not from here; the second timer only exits, 1 s later, for a report that blocks on a full stderr
    # (each reads the clock as it is set, so a hold-up between the two moves neither end)
    $dueIn = { param($AtMs) [int][Math]::Max(0.0, $AtMs - $clock.Elapsed.TotalMilliseconds) }
    $timer = [Threading.Timer]::new($hardEnd, $null, (& $dueIn ($maxMs + 2000.0)), [Threading.Timeout]::Infinite)
    $exitOnly = $x::Lambda([Threading.TimerCallback], $exit, [Linq.Expressions.ParameterExpression[]]@($x::Parameter([object], 'state'))).Compile()
    $lastTimer = [Threading.Timer]::new($exitOnly, $null, (& $dueIn ($maxMs + 3000.0)), [Threading.Timeout]::Infinite)
    if ([string]::IsNullOrWhiteSpace([string]$rq.expectedHost) -or -not [string]::Equals([string]$rq.expectedHost, [Environment]::MachineName, [StringComparison]::OrdinalIgnoreCase)) { & $stop 'ERROR' "wrong host: this is $([Environment]::MachineName)" '' }
    $agentRoot = [string]$rq.agentRoot
    if ($agentRoot -cnotmatch '^[A-Za-z]:\\') { & $stop 'ERROR' 'agentRoot is not a local drive path' '' }
    $names = [ordered]@{ manifest = $rq.manifestName; packageZip = $rq.artifacts.packageZip; exe = $rq.artifacts.exe; dll = $rq.artifacts.dll }
    foreach ($k in $names.Keys) {
        if ($names[$k] -isnot [string] -or [string]::IsNullOrWhiteSpace($names[$k]) -or $names[$k].IndexOfAny([IO.Path]::GetInvalidFileNameChars()) -ge 0 -or $names[$k] -cmatch '^\.+\z') { & $stop 'ERROR' "the $k name is not a plain file name" '' }
    }
    $allowLeaseId = [string]$rq.allowLeaseId
    $busyProcessNames = @($rq.busyProcessNames | Where-Object { $_ -is [string] -and -not [string]::IsNullOrWhiteSpace($_) })
    if ($busyProcessNames.Count -eq 0) { & $stop 'ERROR' 'busyProcessNames names no process' '' }
    [Diagnostics.Process]::GetCurrentProcess().PriorityClass = [Diagnostics.ProcessPriorityClass]::BelowNormal
    if (-not [IO.Directory]::Exists($agentRoot)) { & $stop 'ERROR' "no agent root at $agentRoot" '' }
    $cacheDir = Join-Path $agentRoot 'cache'

    & $testBusy 'before'
    $m = & $readFile $names.manifest $maxManifestBytes
    if ($m.missing) {
        $out.manifest = [ordered]@{ state = 'MISSING'; name = $names.manifest }
    } else {
        $out.manifest = [ordered]@{ state = 'OK'; name = $names.manifest; length = $m.length; mtimeUtc = $m.mtimeUtc; sha256 = $m.sha256; bytesBase64 = [Convert]::ToBase64String([byte[]]$m.bytes) }
        & $testBusy 'manifest'
        foreach ($k in 'packageZip', 'exe', 'dll') {
            $f = & $readFile $names[$k] 0
            $files.Add($(if ($f.missing) { [ordered]@{ label = $k; name = $names[$k]; state = 'MISSING' } } else { [ordered]@{ label = $k; name = $names[$k]; state = 'OK'; length = $f.length; mtimeUtc = $f.mtimeUtc; sha256 = $f.sha256 } }))
            & $testBusy $k
        }
        # the manifest again, LAST: one a stager retired or replaced while its artifacts were hashed is seen here
        $again = & $readFile $names.manifest $maxManifestBytes
        $out.manifestLast = $(if ($again.missing) { [ordered]@{ state = 'MISSING' } } else { [ordered]@{ state = 'OK'; sha256 = $again.sha256 } })
    }
    & $testBusy 'end'
    & $checkTime
    $out.state = 'OK'
} catch {
    if ($_.Exception.Message -cne 'VENUE_REMOTE_STOP') { $out.state = 'ERROR'; $out.error = & $oneLine $_.Exception.Message }
}
# only a whole, idle answer carries file facts
if ($out.state -cne 'OK') { $out.manifest = $null; $out.manifestLast = $null } else { $out.files = $files.ToArray() }
$out.busyChecks = $busyChecks.ToArray()
$out.elapsedMs = [long]$clock.ElapsedMilliseconds
[Console]::Out.WriteLine('VENUE_STAGED_BUILD_REMOTE ' + ($out | ConvertTo-Json -Compress -Depth 5))
[Console]::Out.Flush()
# at once, with no wait for a read still in the kernel (the time limit). (the timers are named here so that they stay alive until now)
if ($null -ne $timer) { $timer.Dispose() }
if ($null -ne $lastTimer) { $lastTimer.Dispose() }
[Environment]::Exit(0)
