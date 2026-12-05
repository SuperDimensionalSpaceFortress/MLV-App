<#
.SYNOPSIS
VENUE-PLAN-CHECK-HASH-TIMEOUT-1 r8 (hub ruling 2026-12-05T03:50Z, fallback (a)): the lease batch plan check's artifact hash, run as a CHILD PROCESS that
Invoke-VenueArtifactHashChild (VenueChain.psm1) starts with explicit arguments, watches through this process's stdout and kills, with its whole tree, at its one deadline.
.DESCRIPTION
This process shares no memory with its waiter. Everything it says is one line on stdout, '<tick> <KIND> <payload>', where <tick> is
[Diagnostics.Stopwatch]::GetTimestamp() (the machine-wide QueryPerformanceCounter the waiter reads too) taken when the event happened, written and flushed before the next
operation starts:
  READY                the child is up (the waiter's progress interval starts here, on the first file)
  FILE <label> <name>  a file's hash starts
  STEP lookup|open     the file's existence check or its open returned
  READ <n>             a read of that file returned n bytes (0 = its end)
  LINE <typed>         a typed result: MISSING:<label>:<name>, MISMATCH:<label>:<name>:<sha256>, NOTIME:<label>:<name>
  HALT                 the child stopped itself: its last line is older than the deadline, or the end passed (no further lookup, open or read is issued)
  HALT late <s> <d>    (r9) the same, because a line was DELIVERED at tick d, past the interval that began at the accepted stamp s (d > s + stallTicks)
  FAIL <message>       the hash failed (an exception: a sharing violation, a share error)
  END <n>              the hash finished; n = the number of LINE lines before it
The waiter is the only judge, by the ticks; HALT is the child's own reading of the SAME integers (stallTicks, endTs), so it never contradicts the waiter.
-ArtifactMinSec (minTicks) is checked with one counter read, the last thing before each file, lookup and open (floor = the item has a deadline: the three artifacts; the
manifest re-read has none), as the in-process probe checks it.
The request is one compact JSON object in this process's ENVIRONMENT (r9, adversary-d0956e70.json A3/A4: r8's request file could resolve to a share and outlive the
call; r8 fix 1, adversary-3652b5a4.json A6: never on the command line, so no path length reaches it): its parts, in order, are MLV_VENUE_HASH_REQ_0 .. _<n-1>, and n is
MLV_VENUE_HASH_REQ_PARTS. Reading it is no I/O, so the child's first file operation is preceded by its first deadline check (r9, A5: a child started after its end HALTs
with no lookup). It carries items [{label, name, path, sha, floor}], endTs, stallTicks and minTicks (counter ticks, integers), startDelayMs (-TestArtifactDelayMs) and the
test-only seams chunkDelayMs, openLogPath, parkFile, parkNth, parkMs and parkLateMs (production passes 0 / ''). r9 (A10): a request that is not exactly that shape (a root
array, a tick that is not a JSON integer, items that are not a non-empty list of objects with four non-empty strings and a Boolean floor) is a FAIL, never a hash.
#>
$ErrorActionPreference = 'Stop'
$out = [IO.StreamWriter]::new([Console]::OpenStandardOutput(), [Text.UTF8Encoding]::new($false))
$out.NewLine = "`n"
$out.AutoFlush = $true
try {
    $parts = 0
    if (-not [int]::TryParse([string]$env:MLV_VENUE_HASH_REQ_PARTS, [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$parts) -or $parts -lt 1) {
        throw 'the request is not in this process environment (MLV_VENUE_HASH_REQ_PARTS)'
    }
    # r12 (sol r11 hardening, pass 22 A8): every part the count names must be present and non-empty, so a request missing a part is a FAIL, never a hash of what is left
    $req = ConvertFrom-Json -NoEnumerate -InputObject (-join @(for ($k = 0; $k -lt $parts; $k++) {
                $part = [Environment]::GetEnvironmentVariable('MLV_VENUE_HASH_REQ_' + $k)
                if ([string]::IsNullOrEmpty($part)) { throw "the request is not whole: part $k of $parts is missing" }
                $part
            }))
    if ($req -isnot [Management.Automation.PSCustomObject]) { throw 'the request is not one JSON object' }
    foreach ($f in 'endTs', 'stallTicks', 'minTicks') { if ($req.$f -isnot [long] -and $req.$f -isnot [int]) { throw "the request is not well formed: $f is not a JSON integer" } }
    if ($req.items -isnot [object[]]) { throw 'the request is not well formed: items is not a list' }
    foreach ($i in $req.items) {
        if ($i -isnot [Management.Automation.PSCustomObject]) { throw 'the request is not well formed: an item is not an object' }
        foreach ($f in 'label', 'name', 'path') { if ($i.$f -isnot [string] -or -not $i.$f) { throw "the request is not well formed: an item's $f is not a non-empty string" } }
        # the claimed digest is compared, never trusted, so any string is taken (an empty claim is a MISMATCH, as the in-process probe reports it)
        if ($i.sha -isnot [string]) { throw "the request is not well formed: an item's sha is not a string" }
        if ($i.floor -isnot [bool]) { throw "the request is not well formed: an item's floor is not a Boolean" }
    }
    # r9 fix iteration 2 (adversary-fe9f87bc.json A1): the waiter's start bound (its launch stamp startTs and startTicks), so READY's delivery is measured too; optional
    # (a direct call may omit both), and when present each is a JSON integer
    foreach ($f in 'startTs', 'startTicks') { if ($null -ne $req.$f -and $req.$f -isnot [long] -and $req.$f -isnot [int]) { throw "the request is not well formed: $f is not a JSON integer" } }
} catch {
    $out.WriteLine([string][Diagnostics.Stopwatch]::GetTimestamp() + ' FAIL ' + (([string]$_.Exception.Message) -replace '[\r\n]+', ' '))
    exit 1
}
$endTs = [long]$req.endTs
$stallTicks = [long]$req.stallTicks
$minTicks = [long]$req.minTicks
$script:last = $(if ($null -ne $req.startTs -and $null -ne $req.startTicks) { [long]$req.startTs } else { [long]0 })
$startTicks = $(if ($null -ne $req.startTicks) { [long]$req.startTicks } else { [long]0 })
$script:ready = $false
$script:typedN = 0
$script:parkSeen = 0
$script:late = $null

function Say([string]$Kind, [string]$Payload = '') {
    # the event's tick, then the line (flushed): the waiter judges the interval this line closes by this tick
    $ts = [Diagnostics.Stopwatch]::GetTimestamp()
    # test-only (r9 fix iteration 1, adversary-6c7f510e.json A3): once, the first line of kind sayParkKind parks sayParkMs between its stamp and its write (production: none)
    if ([string]$req.sayParkKind -and $Kind -ceq [string]$req.sayParkKind -and -not $script:sayParked) { $script:sayParked = $true; [Threading.Thread]::Sleep([int]$req.sayParkMs) }
    $out.WriteLine($(if ($Payload) { [string]$ts + ' ' + $Kind + ' ' + $Payload } else { [string]$ts + ' ' + $Kind }))
    # r9 fix iteration 1 (adversary-6c7f510e.json A3): the line is DELIVERED once its write (flushed) returned; a counter read now is that instant. A line stamped inside its
    # interval but delivered after it (the child paused between its stamp and its write, or blocked on a full pipe) may already have been judged a stall by the waiter (no
    # line delivered by the interval's end), so the child takes that delivery as its own stall: it records it and issues no further lookup, open or read (Check halts),
    # and its HALT names it ('late <the interval's start stamp> <delivered>') for the waiter to verify.
    # r9 fix iteration 2 (adversary-fe9f87bc.json A1): READY is measured too, against the waiter's start bound (startTs + startTicks, when the request carries them).
    $delivered = [Diagnostics.Stopwatch]::GetTimestamp()
    $limit = $(if ($script:ready) { $stallTicks } else { $startTicks })
    if ($null -eq $script:late -and $script:last -ne 0 -and $delivered -gt $script:last + $limit) { $script:late = 'late ' + [string]$script:last + ' ' + [string]$delivered }
    $script:last = $ts
    $script:ready = $true
}

function Stop-Child {
    # the child's stop (HALT), naming a late delivery when that was its reason, then exit 0 (the waiter judges the HALT by its tick, and a late one by its two stamps)
    if ($null -ne $script:late) { Say 'HALT' $script:late } else { Say 'HALT' }
    exit 0
}

function Line([string]$Typed) { Say 'LINE' $Typed; $script:typedN++ }

function Check($Item, [bool]$Park, [bool]$Floor) {
    # one check before an operation: 'go', 'halt' (the deadline or the end has passed: issue nothing more) or 'notime' (under -ArtifactMinSec left)
    if ($Park -and [string]$req.parkFile -and [string]$Item.label -ceq [string]$req.parkFile) {
        $script:parkSeen++
        $nth = [int]$req.parkNth
        if ($nth -lt 1) { $nth = 1 }
        if ($script:parkSeen -eq $nth) {
            if ([int]$req.parkMs -gt 0) { [Threading.Thread]::Sleep([int]$req.parkMs) }
            if ([int]$req.parkLateMs -gt 0) { [Threading.Thread]::Sleep([int]$req.parkLateMs) }
        }
    }
    # the ONE counter read of the check, its last statement before the operation
    $now = [Diagnostics.Stopwatch]::GetTimestamp()
    if ($null -ne $script:late -or $now -gt $script:last + $stallTicks -or $now -gt $endTs) { return 'halt' }
    if ($Floor -and $Item.floor -eq $true -and ($endTs - $now) -lt $minTicks) { return 'notime' }
    'go'
}

function Log([string]$Text) { if ([string]$req.openLogPath) { [IO.File]::AppendAllText([string]$req.openLogPath, $Text + "`n") } }

try {
    Say 'READY'
    # r8 fix 1 (adversary-3652b5a4.json A9): a request with no item hashes nothing, so it can never END as a sound hash
    if (@($req.items).Count -lt 1) { throw 'the request names no artifact to hash' }
    if ([int]$req.startDelayMs -gt 0) { [Threading.Thread]::Sleep([int]$req.startDelayMs) }
    foreach ($i in @($req.items)) {
        $tag = [string]$i.label + ':' + [string]$i.name
        # -ArtifactMinSec is the least EACH file's read may start with (r7 adversary A2)
        $c = Check $i $false $true
        if ($c -ceq 'halt') { Stop-Child }
        if ($c -ceq 'notime') { Line ('NOTIME:' + $tag); break }
        Say 'FILE' ([string]$i.label + ' ' + [string]$i.name)
        $c = Check $i $true $true
        if ($c -ceq 'halt') { Stop-Child }
        if ($c -ceq 'notime') { Line ('NOTIME:' + $tag); break }
        if (-not (Test-Path -LiteralPath ([string]$i.path) -PathType Leaf)) { Line ('MISSING:' + $tag); continue }
        Say 'STEP' 'lookup'
        # r8b adversary A1: the existence check can take the time too, so the minimum is checked again before the open
        $c = Check $i $true $true
        if ($c -ceq 'halt') { Stop-Child }
        if ($c -ceq 'notime') { Line ('NOTIME:' + $tag); break }
        $got = $null
        # FileShare.Read, as the leg job hashes it (AttrCudaArtifacts.psm1 Get-Sha): a writer holding the file open fails this read as it would fail the leg
        $fs = [IO.File]::Open([string]$i.path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
        $stop = $false
        try {
            Log ([string]$i.label)
            Say 'STEP' 'open'
            # r10 adversary A1: the open can take the time too (an SMB open), so the minimum is checked once more with the file open
            $c = Check $i $false $true
            if ($c -ceq 'halt') { Stop-Child }
            if ($c -ceq 'notime') { Line ('NOTIME:' + $tag); $stop = $true }
            else {
                $sha = [Security.Cryptography.SHA256]::Create()
                try {
                    # streamed in 1 MiB reads (ComputeHash read 4 KiB at a time: one SMB round trip per 4 KiB of a large package zip); every read that returns is progress
                    $buf = [byte[]]::new(1048576)
                    $firstRead = $true
                    while ($true) {
                        # r8 fix 1 (adversary-3652b5a4.json A4): the FIRST read of a file is its hash's start, so the floor is read by that check's one counter read too
                        $c = Check $i $true $firstRead
                        $firstRead = $false
                        if ($c -ceq 'halt') { Stop-Child }
                        if ($c -ceq 'notime') { Line ('NOTIME:' + $tag); $stop = $true; break }
                        Log ([string]$i.label + ':read')
                        $n = $fs.Read($buf, 0, $buf.Length)
                        Say 'READ' ([string]$n)
                        if ($n -le 0) { break }
                        [void]$sha.TransformBlock($buf, 0, $n, $null, 0)
                        if ([int]$req.chunkDelayMs -gt 0) { [Threading.Thread]::Sleep([int]$req.chunkDelayMs) }
                    }
                    [void]$sha.TransformFinalBlock($buf, 0, 0)
                    $got = ([BitConverter]::ToString($sha.Hash) -replace '-', '').ToLowerInvariant()
                } finally { $sha.Dispose() }
            }
        } finally { $fs.Dispose() }
        if ($stop) { break }
        if ($got -cne [string]$i.sha) { Line ('MISMATCH:' + $tag + ':' + $got) }
    }
    # r9 fix iteration 2 (adversary-fe9f87bc.json A1): a late delivery already recorded is a stop, never an END; and an END that was ITSELF delivered late is followed by
    # the HALT naming it and a non-zero exit, so the waiter (an END answers only with a zero exit) never takes it as an answer
    if ($null -ne $script:late) { Stop-Child }
    Say 'END' ([string]$script:typedN)
    if ($null -ne $script:late) { Say 'HALT' $script:late; exit 1 }
    exit 0
} catch {
    # r12 (sol r11 B2): a FAIL that was itself delivered past its interval is followed by the HALT naming that delivery, as a late END is, so the waiter judges the stall
    try { Say 'FAIL' (([string]$_.Exception.Message) -replace '[\r\n]+', ' '); if ($null -ne $script:late) { Say 'HALT' $script:late } } catch { }
    exit 1
}
