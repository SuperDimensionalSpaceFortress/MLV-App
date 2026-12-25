# VenueChain.psm1 -- the venue claim and the quiet-rate table behind Invoke-VenueChain.ps1 (VENUE-CHAIN-RUNNER-1).
#
# ONE CLAIM PER VENUE. A claim is one JSON file, <ClaimDir>\<venue>.claim.json (default <main checkout>\.claude-state\dual-venue\claims), naming the
# owner pid, that process's creation time, the run dir, a purpose, an expiry and a nonce. It is TAKEN only by creating the file with CreateNew (never
# read-then-write), so two takers can never both hold it. A claim is STALE when its pid is dead (dead-pid), when the pid is alive but its process was
# started at another time (pid-reused), when its expiry has passed (expired), or when it has been unparseable for longer than a writer needs
# (unreadable). A stale claim may be broken. Breaking and releasing both open the file exclusively, re-read it and delete it only when it still holds
# the bytes that were judged (release: the owner's nonce), so a breaker can never delete a claim that another chain took a moment earlier.
#
# TICKET QUEUE (VENUE-CLAIM-FIFO-1). The claim alone is a polling race: every waiter retries CreateNew on its own 30 s phase, so the waiter whose poll lands
# first after a release wins, and a chain that releases and re-asks within seconds beats every sleeping waiter (q02 of PLAYBACK-CPU-PACE-GAP-1 r5 lost 5
# handoffs in a row, 60 min). A ticket-aware waiter therefore takes a TICKET first: one file, <ClaimDir>\<venue>.tickets\<utc ticks, 19 digits>-p<pid>-<start
# ticks>.ticket.json, taken by CreateNew (so names sort in arrival order and two takers can never share one; a clash moves to the next tick, so the 19 digits are
# the arrival tick plus that bump). Equal ticks order by owner pid, then by owner start ticks, never by directory enumeration. Only the OLDEST LIVE ticket may try the
# claim (Request-VenueClaim -UseTicket); every other ticket holder gets state QUEUED. A ticket is STALE when its owner pid is dead (dead-pid), was reused
# (pid-reused), has not refreshed its heartbeat for staleAfterSec (heartbeat; default 3 x ClaimPollSec, widened by the owner to the probe's real upper bound
# while it sits in a quiet probe, Get-VenueTicketProbeStaleSec; a dead or reused pid is still stale at once),
# or has been unparseable for more than a writer needs (unreadable); the next waiter removes it (Request-VenueClaim reports it in .staleTickets) and the line
# moves up. A chain that releases its claim on GATE_BUSY keeps its ticket (it does not go to the back of the line) for a bounded number of cycles
# (Invoke-VenueChain.ps1 -TicketKeepMax); Remove-VenueTicket ends it.
# READINESS (VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1). A ticket has a phase. The caller's own request always refreshes its ticket to 'waiting' (ready). A holder that cannot take the
# claim yet (a lease batch waiting out Bachelor's lease cooldown or 3 h budget, Invoke-VenueLeaseBatch.ps1) sets phase 'cooldown' (New-VenueTicket -Phase, Update-VenueTicket -Phase):
# the claim goes to the oldest live ticket that is not in 'cooldown', so a waiter that is not ready keeps its place but never blocks a ready one, and when it turns ready it is again
# ahead of every later arrival (2026-11-20: a later batch took the claim 09:25:10Z ahead of one that had waited since 08:17:03Z, because lease batches took no ticket).
# A heartbeat rewrites the ticket as a WHOLE new file moved over the old one (Update-VenueTicket / Write-VenueTicketAtomic), never in place: an in-place rewrite showed a younger reader a
# busy or empty file, so an older READY ticket read as not ready and was overtaken (Grok CoS G4 on #878). Ticket readers share Delete so that rename never waits on a read.
# BACK-COMPAT: the claim file, its name and its CreateNew semantics are unchanged, and Request-VenueClaim called WITHOUT -UseTicket / -Ticket is the old
# one-shot attempt. Ticketing orders ONLY ticket holders: a legacy (ticketless) chain still takes any free claim (it can win a race against the line), and a
# ticket holder never waits on a legacy waiter (nothing ticketless is ever in the line), so the two kinds cannot deadlock; they only share the claim.
#
# A claim is held ONLY around a leg: a chain that is waiting for quiet holds nothing, and nothing but a LIVE claim blocks another chain (no process
# scan, no lane-prompt scan: the 2026-10-09 mutual wait came from two waiters each treating the other's WAITING as venue use). Hand-written chains
# adopt it the same way:
#   Import-Module tools\profiling\dual-venue\VenueChain.psm1
#   $c = Request-VenueClaim -Venue bachelor -RunDir $rd -Purpose 'leg film'
#   if ($c.granted) { try { <run the leg> } finally { Release-VenueClaim -Venue bachelor -Nonce $c.claim.nonce | Out-Null } }
#
# QUIET RATE. ConvertFrom-VenueGateLog reads the PROBE lines Wait-VenueQuiet.ps1 appends to a gate log (v1 shape:
# `PROBE venue-quiet-probe-<yyyyMMddTHHmmssfff>Z <venue> samples=<a/b/c> mean=<m> state=QUIET|BUSY|UNKNOWN ...`); the hour is the UTC hour of the job id's
# stamp and a job id seen in two logs is counted once. Get-VenueQuietRateTable groups them by UTC hour of day (rate = QUIET / measured probes; UNKNOWN is
# counted apart and is never a probe that measured anything). Select-VenueQuietWindow decides whether a chain should wait for a later hour.
# Nothing here reads a venue share, submits a job or touches a process.

# r13 (adversary r12 A1): the agent's results and receipts are read with their lease ids and tokens as the raw strings written (ConvertFrom-Json made a timestamp-shaped one a DateTime)
Import-Module (Join-Path $PSScriptRoot 'VenueRawJson.psm1') -DisableNameChecking

$script:ClaimSchema = 'mlv-app/venue-claim/v1'
$script:UnreadableGraceSec = 30
$script:PidStartToleranceSec = 2

function Get-VenueMainRoot {
    # The MAIN checkout (where the gitignored .claude-state lives), resolved from the git common dir: a worktree has no .claude-state of its own.
    param([string]$From = $PSScriptRoot)
    $common = (& git -C $From rev-parse --path-format=absolute --git-common-dir 2>$null)
    if ($LASTEXITCODE -eq 0 -and $common) { return (Split-Path -Parent ([string]$common)) }
    (Resolve-Path (Join-Path $From '..\..\..')).Path
}

function Get-VenueClaimPath {
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '')
    if ($Venue -cnotmatch '^[a-z0-9][a-z0-9-]{0,62}$') { throw "VENUE_CLAIM_USAGE '$Venue' is not a venue name" }
    $dir = $(if ($ClaimDir) { $ClaimDir } else { Join-Path (Get-VenueMainRoot) '.claude-state\dual-venue\claims' })
    Join-Path $dir "$Venue.claim.json"
}

function ConvertTo-VenueUtc($Value) {
    # ConvertFrom-Json turns ISO strings into DateTime on PowerShell 7, so accept a DateTime, a DateTimeOffset or a string. $null when unparseable.
    if ($null -eq $Value) { return $null }
    if ($Value -is [DateTime]) { if ($Value.Kind -eq [DateTimeKind]::Unspecified) { return [DateTime]::SpecifyKind($Value, [DateTimeKind]::Utc) }; return $Value.ToUniversalTime() }
    if ($Value -is [DateTimeOffset]) { return $Value.UtcDateTime }
    $o = [DateTimeOffset]::MinValue
    if ([DateTimeOffset]::TryParse([string]$Value, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$o)) { return $o.UtcDateTime }
    $null
}

function Get-VenueProcessStartUtc([int]$ProcessId) {
    # $null when there is no such process; [DateTime]::MinValue when it exists but its start time cannot be read.
    $p = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
    if (-not $p) { return $null }
    try { return $p.StartTime.ToUniversalTime() } catch { return [DateTime]::MinValue }
}

function Get-VenueClaimStaleReason {
    <#
    .SYNOPSIS
    Why a parsed claim is stale ('dead-pid', 'pid-reused', 'expired', 'unreadable'), or $null when it is live.
    #>
    param([Parameter(Mandatory)]$Claim, [DateTime]$NowUtc = [DateTime]::UtcNow)
    $pidValue = 0
    if (-not [int]::TryParse([string]$Claim.ownerPid, [ref]$pidValue) -or $pidValue -le 0) { return 'unreadable' }
    $created = ConvertTo-VenueUtc $Claim.ownerCreatedUtc
    $expires = ConvertTo-VenueUtc $Claim.expiresUtc
    if ($null -eq $created -or $null -eq $expires) { return 'unreadable' }
    $started = Get-VenueProcessStartUtc $pidValue
    if ($null -eq $started) { return 'dead-pid' }
    # A start time that cannot be read cannot prove a reuse: the claim stays live until its expiry.
    if ($started -ne [DateTime]::MinValue -and [Math]::Abs(($started - $created).TotalSeconds) -gt $script:PidStartToleranceSec) { return 'pid-reused' }
    if ($NowUtc -ge $expires) { return 'expired' }
    $null
}

function Read-VenueClaimFile {
    # One read with FileShare.Read: a writer (CreateNew, FileShare.None) or a breaker (FileShare.Delete) holding the file makes it BUSY, never half-read.
    # -ShareDelete (tickets only): the reader also lets the file be renamed over while it reads, so a heartbeat's replacing rename (Write-VenueTicketAtomic) never waits on a reader.
    param([string]$Path, [switch]$ShareDelete)
    $share = $(if ($ShareDelete) { [IO.FileShare]::Read -bor [IO.FileShare]::Delete } else { [IO.FileShare]::Read })
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return [pscustomobject]@{ exists = $false; busy = $false; text = $null; lastWriteUtc = $null } }
    try {
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, $share)
        try {
            $sr = [IO.StreamReader]::new($fs, [Text.UTF8Encoding]::new($false), $false, 4096, $true)
            $text = $sr.ReadToEnd(); $sr.Dispose()
        } finally { $fs.Dispose() }
        return [pscustomobject]@{ exists = $true; busy = $false; text = $text; lastWriteUtc = [IO.File]::GetLastWriteTimeUtc($Path) }
    } catch {
        if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return [pscustomobject]@{ exists = $false; busy = $false; text = $null; lastWriteUtc = $null } }
        return [pscustomobject]@{ exists = $true; busy = $true; text = $null; lastWriteUtc = $null }
    }
}

function Get-VenueClaim {
    <#
    .SYNOPSIS
    The venue's claim and its state: FREE (no claim), LIVE (held), STALE (may be broken; .reason says why) or BUSY (being written or broken right now).
    #>
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', [DateTime]$NowUtc = [DateTime]::UtcNow)
    $path = Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir
    $f = Read-VenueClaimFile $path
    $out = [ordered]@{ venue = $Venue; path = $path; state = 'FREE'; reason = $null; claim = $null; text = $f.text }
    if (-not $f.exists) { return [pscustomobject]$out }
    if ($f.busy) { $out.state = 'BUSY'; return [pscustomobject]$out }
    $claim = $null
    try { $claim = $f.text | ConvertFrom-Json -ErrorAction Stop } catch { $claim = $null }
    if ($null -eq $claim -or [string]$claim.schema -cne $script:ClaimSchema -or [string]$claim.venue -cne $Venue) {
        # unparseable: a writer gets a grace period before the file counts as abandoned
        if ($null -ne $f.lastWriteUtc -and ($NowUtc - $f.lastWriteUtc).TotalSeconds -lt $script:UnreadableGraceSec) { $out.state = 'LIVE'; $out.reason = 'being-written' }
        else { $out.state = 'STALE'; $out.reason = 'unreadable' }
        $out.claim = $claim
        return [pscustomobject]$out
    }
    $out.claim = $claim
    $why = Get-VenueClaimStaleReason -Claim $claim -NowUtc $NowUtc
    if ($why) { $out.state = 'STALE'; $out.reason = $why } else { $out.state = 'LIVE' }
    [pscustomobject]$out
}

function Remove-VenueClaimIfUnchanged {
    # Opens the claim exclusively (only FileShare.Delete, so no one can read, write or take it meanwhile), re-reads it and deletes it only when it still
    # holds -ExpectedText (or, with -ExpectedNonce, that nonce). Returns REMOVED | CHANGED | ABSENT | BUSY.
    # r11 pass 1 (adversary A1): -MaxAttempts (1..5, default 5) is how many opens are tried; the late grant's final probe asks for one.
    param([Parameter(Mandatory)][string]$Path, [string]$ExpectedText = $null, [string]$ExpectedNonce = '', [ValidateRange(1, 5)][int]$MaxAttempts = 5)
    for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
        if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return 'ABSENT' }
        $fs = $null
        # r11 (sol r10 B2): no sleep after the LAST attempt. It was followed by nothing but the BUSY answer, so a call that found the file held answered at 750 ms (opens at 0, 50, 150, 300, 500) when its last
        # open was at 500 ms: the late grant's release (reserve 0.75 s) took that one answer as the end of the reserve and gave up on a reader that let go at 650 ms. It now answers BUSY right after its last open (500 ms).
        try { $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::Delete) } catch { if ($attempt -lt $MaxAttempts) { Start-Sleep -Milliseconds (50 * $attempt) }; continue }
        try {
            $sr = [IO.StreamReader]::new($fs, [Text.UTF8Encoding]::new($false), $false, 4096, $true)
            $text = $sr.ReadToEnd(); $sr.Dispose()
            $same = $false
            if ($ExpectedNonce) {
                $j = $null; try { $j = $text | ConvertFrom-Json -ErrorAction Stop } catch { $j = $null }
                $same = ($null -ne $j -and [string]$j.nonce -ceq $ExpectedNonce)
            } else { $same = ($text -ceq $ExpectedText) }
            if (-not $same) { return 'CHANGED' }
            [IO.File]::Delete($Path)   # allowed while our handle is open because it shares Delete; the name is gone once the handle closes
            return 'REMOVED'
        } finally { $fs.Dispose() }
    }
    'BUSY'
}

function Invoke-VenueClaimAttempt {
    # The one-shot, ticketless attempt: the pre-VENUE-CLAIM-FIFO-1 Request-VenueClaim, unchanged.
    param([Parameter(Mandatory)][string]$Venue, [Parameter(Mandatory)][string]$RunDir, [string]$Purpose = '', [int]$TtlSec = 10800,
        [string]$ClaimDir = '', [int]$OwnerPid = $PID)
    $path = Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $path) | Out-Null
    $ownerStart = Get-VenueProcessStartUtc $OwnerPid
    if ($null -eq $ownerStart -or $ownerStart -eq [DateTime]::MinValue) { throw "VENUE_CLAIM_USAGE the owner pid $OwnerPid has no readable start time: a claim must be checkable for pid reuse" }
    $broken = [System.Collections.Generic.List[object]]::new()
    for ($attempt = 1; $attempt -le 4; $attempt++) {
        $now = [DateTime]::UtcNow
        $claim = [ordered]@{
            schema = $script:ClaimSchema; venue = $Venue; ownerPid = $OwnerPid; ownerCreatedUtc = $ownerStart.ToString('o'); host = $env:COMPUTERNAME
            runDir = $RunDir; purpose = $Purpose; claimedUtc = $now.ToString('o'); expiresUtc = $now.AddSeconds($TtlSec).ToString('o'); nonce = [guid]::NewGuid().ToString('N')
        }
        $bytes = [Text.UTF8Encoding]::new($false).GetBytes(($claim | ConvertTo-Json -Compress) + "`n")
        $created = $false
        try {
            $fs = [IO.File]::Open($path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)   # the only way a claim is taken
            try { $fs.Write($bytes, 0, $bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }
            $created = $true
        } catch { $created = $false }
        if ($created) { return [pscustomobject]@{ granted = $true; state = 'TAKEN'; claim = [pscustomobject]$claim; path = $path; broken = @($broken) } }
        $seen = Get-VenueClaim -Venue $Venue -ClaimDir $ClaimDir
        switch ($seen.state) {
            'FREE' { continue }   # it went away between the two calls: try again
            'LIVE' { return [pscustomobject]@{ granted = $false; state = 'LIVE'; claim = $seen.claim; path = $path; broken = @($broken) } }
            'BUSY' { Start-Sleep -Milliseconds 100; continue }
            'STALE' {
                $r = Remove-VenueClaimIfUnchanged -Path $path -ExpectedText $seen.text
                if ($r -ceq 'REMOVED') { $broken.Add([pscustomobject]@{ reason = $seen.reason; claim = $seen.claim }) }
                continue
            }
        }
    }
    [pscustomobject]@{ granted = $false; state = 'BUSY'; claim = $null; path = $path; broken = @($broken) }
}

$script:TicketSchema = 'mlv-app/venue-ticket/v1'
$script:TicketNameRx = [regex]'^([0-9]{19})-p([0-9]+)-([0-9]+)\.ticket\.json$'   # [0-9], never \d: \d also matches Arabic-Indic and other Unicode digits in .NET, which the [int64] cast then throws on (adversary A10)

function Resolve-VenueNow($Value) { if ($null -eq $Value) { [DateTime]::UtcNow } else { ConvertTo-VenueUtc $Value } }

# r8 rule 2 (adversary r7 pass 3 A1): the last phase this PROCESS read from each ticket (by path, with the nonce it was read under), so a ticket whose file is busy for longer than a settle window keeps
# the phase it was last seen with, and a ticket this process never read stays "phase unknown, not ready". Bounded: cleared past 512 entries; pruned to the files present at every census.
$script:TicketPhaseSeen = [Collections.Generic.Dictionary[string, object]]::new([StringComparer]::OrdinalIgnoreCase)

function Get-VenueTicketNameKey {
    # r8 rule 1: the owner pid and start ticks a ticket's file NAME carries (<ticks>-p<pid>-<start>.ticket.json), as text; $null for a name that is no ticket's. The name is readable when the file is not.
    param([string]$Name)
    $m = $script:TicketNameRx.Match([string]$Name)
    if (-not $m.Success) { return $null }
    [pscustomobject]@{ pidText = $m.Groups[2].Value; startText = $m.Groups[3].Value }
}

function Test-VenueOwnTicketRow {
    # r8 rule 1 (adversary r7 pass 3 A2, A7; the r6 A9 class "a batch queued behind itself"): a row that is ANOTHER ticket of the caller's own process (the pid and start ticks in the names match) and run directory
    # (compared when the ticket is readable; a busy file has only its name to go by) is the caller's own, and never blocks it: a stranded or half-made ticket of this very owner must not queue its next place behind it.
    param($Row, [string]$MyName, [string]$MyRunDir = '')
    if ($Row.name -ceq $MyName) { return $false }
    $mine = Get-VenueTicketNameKey $MyName
    $theirs = Get-VenueTicketNameKey $Row.name
    if ($null -eq $mine -or $null -eq $theirs -or $mine.pidText -cne $theirs.pidText -or $mine.startText -cne $theirs.startText) { return $false }
    if ($null -ne $Row.ticket) { return ([string]$Row.ticket.runDir -ceq $MyRunDir) }
    $true
}

function Get-VenueRowPhase {
    # r8 rule 2: a row's phase: the parsed ticket's, or (a BUSY file) the last one this process read, or $null (unknown).
    # A scalar string or $null, never the raw value: a one-element array would be unrolled by the pipeline into its element, and read as that string (the r7 A10 array case).
    param($Row)
    if ($null -ne $Row.ticket) { $own = $Row.ticket.phase; if ($own -is [string]) { return [string]$own } else { return $null } }
    $p = $Row.PSObject.Properties['lastPhase']
    if ($Row.state -ceq 'BUSY' -and $null -ne $p) { return $p.Value }
    $null
}

function Get-VenueClaimAgeSec {
    # r8 rule 4 (adversary r7 pass 3 A5): the age of a claim by its OWN claimedUtc, the clock the claim's expiry runs on (not the moment a caller's request happened to return). $null when it cannot be read.
    param($Claim, $NowUtc = $null)
    if ($null -eq $Claim) { return $null }
    $claimed = ConvertTo-VenueUtc $Claim.claimedUtc
    if ($null -eq $claimed) { return $null }
    [Math]::Max(0.0, ((Resolve-VenueNow $NowUtc) - $claimed).TotalSeconds)
}

function Get-VenueTicketDir {
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '')
    Join-Path (Split-Path -Parent (Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir)) "$Venue.tickets"
}

function ConvertTo-VenueTicketBytes($Fields) { [Text.UTF8Encoding]::new($false).GetBytes(($Fields | ConvertTo-Json -Compress) + "`n") }

function ConvertTo-VenueTicketPhase {
    # r9 (adversary r9 A4): ValidateSet compares with the current culture and ignores characters such as U+00AD, U+200D and U+0000, so 'wait<U+00AD>ing' bound as a valid phase and was STORED with the extra
    # character, a spelling no ordinal reader knows as ready. The stored value is the canonical lower-case word the set names, matched ORDINALLY (case-insensitive only); anything else is refused like a failed binding.
    param([AllowEmptyString()][string]$Phase, [Parameter(Mandatory)][string[]]$Allowed)
    foreach ($candidate in $Allowed) { if ([string]::Equals($Phase, $candidate, [StringComparison]::OrdinalIgnoreCase)) { return $candidate } }
    throw "VENUE_CLAIM_USAGE the ticket phase '$Phase' is not one of: $($Allowed -join ', ')"
}

function New-VenueTicket {
    <#
    .SYNOPSIS
    Take a place in the venue's line: one ticket file, created with CreateNew, named by the UTC ticks it was taken at (a clash moves to the next tick).
    .OUTPUTS
    [pscustomobject]@{ name; path; nonce; venue; runDir; ownerPid; createdUtc }
    #>
    param([Parameter(Mandatory)][string]$Venue, [Parameter(Mandatory)][string]$RunDir, [string]$Purpose = '', [ValidateRange(1, 86400)][int]$StaleAfterSec = 90,
        [string]$ClaimDir = '', [int]$OwnerPid = $PID, $NowUtc = $null, [ValidateSet('waiting', 'cooldown')][string]$Phase = 'waiting')
    $storedPhase = ConvertTo-VenueTicketPhase $Phase @('waiting', 'cooldown')   # r9 A4: before any file work
    $dir = Get-VenueTicketDir -Venue $Venue -ClaimDir $ClaimDir
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $ownerStart = Get-VenueProcessStartUtc $OwnerPid
    if ($null -eq $ownerStart -or $ownerStart -eq [DateTime]::MinValue) { throw "VENUE_CLAIM_USAGE the owner pid $OwnerPid has no readable start time: a ticket must be checkable for pid reuse" }
    $now = Resolve-VenueNow $NowUtc
    for ($n = 0; $n -lt 500; $n++) {
        $name = '{0:D19}-p{1}-{2}.ticket.json' -f ($now.Ticks + $n), $OwnerPid, $ownerStart.Ticks
        $path = Join-Path $dir $name
        $fields = [ordered]@{
            schema = $script:TicketSchema; venue = $Venue; ownerPid = $OwnerPid; ownerCreatedUtc = $ownerStart.ToString('o'); host = $env:COMPUTERNAME
            runDir = $RunDir; purpose = $Purpose; createdUtc = $now.ToString('o'); heartbeatUtc = $now.ToString('o'); staleAfterSec = $StaleAfterSec
            phase = $storedPhase; nonce = [guid]::NewGuid().ToString('N')   # ValidateSet is case-insensitive and culture-aware: the stored spelling is the canonical word (ConvertTo-VenueTicketPhase)
        }
        $bytes = ConvertTo-VenueTicketBytes $fields
        $made = $false
        try {
            $fs = [IO.File]::Open($path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)   # the only way a ticket is taken
            $made = $true
            try { $fs.Write($bytes, 0, $bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }
        } catch {
            # adversary A9: a create that succeeded but whose write or flush then failed left a live ticket of this owner in the line, and the next tick's ticket queued behind it (a batch behind itself): that half-made one is taken back out.
            # r7 A9: a reader that holds the file for a moment refuses the delete, so it is retried for up to 1 s; a file that STILL cannot be removed is this owner's ticket, and it is the one returned (never a second one beside it).
            if ($made) {
                $gone = $false
                for ($retry = 0; $retry -lt 10 -and -not $gone; $retry++) {
                    try { [IO.File]::Delete($path); $gone = $true } catch { Start-Sleep -Milliseconds 100 }
                }
                if (-not $gone) { return [pscustomobject]@{ name = $name; path = $path; nonce = $fields.nonce; venue = $Venue; runDir = $RunDir; ownerPid = $OwnerPid; createdUtc = $now.ToString('o') } }
            }
            continue
        }
        return [pscustomobject]@{ name = $name; path = $path; nonce = $fields.nonce; venue = $Venue; runDir = $RunDir; ownerPid = $OwnerPid; createdUtc = $now.ToString('o') }
    }
    throw "VENUE_CLAIM_USAGE could not create a ticket in '$dir'"
}

function Get-VenueTicketStaleReason {
    <#
    .SYNOPSIS
    Why a parsed ticket is stale ('dead-pid', 'pid-reused', 'heartbeat', 'unreadable'), or $null when it is live.
    #>
    param([Parameter(Mandatory)]$Ticket, $NowUtc = $null)
    $now = Resolve-VenueNow $NowUtc
    $pidValue = 0
    if (-not [int]::TryParse([string]$Ticket.ownerPid, [ref]$pidValue) -or $pidValue -le 0) { return 'unreadable' }
    $created = ConvertTo-VenueUtc $Ticket.ownerCreatedUtc
    $beat = ConvertTo-VenueUtc $Ticket.heartbeatUtc
    $after = 0.0
    if ($null -eq $created -or $null -eq $beat -or -not [double]::TryParse([string]$Ticket.staleAfterSec, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$after)) { return 'unreadable' }
    $started = Get-VenueProcessStartUtc $pidValue
    if ($null -eq $started) { return 'dead-pid' }
    if ($started -ne [DateTime]::MinValue -and [Math]::Abs(($started - $created).TotalSeconds) -gt $script:PidStartToleranceSec) { return 'pid-reused' }
    if (($now - $beat).TotalSeconds -gt $after) { return 'heartbeat' }
    $null
}

function Get-VenueTicketProbeStaleSec {
    <#
    .SYNOPSIS
    How long a ticket may go without a heartbeat while its owner sits in ONE Wait-VenueQuiet probe: the probe's real upper bound plus a margin. Wait-VenueQuiet stops
    re-probing at -MaxWaitSec, but a probe already submitted runs on under um-run.ps1: its queue wait (-MaxQueueWaitSec 300), the agent's admission gate
    (-MaxAdmissionWaitSec, passed by the chain) and the claimed job (-TimeoutSec 120 + -MaxClaimedWaitSec 120).
    #>
    param([Parameter(Mandatory)][ValidateRange(0, 86400)][int]$QuietMaxWaitSec, [Parameter(Mandatory)][ValidateRange(1, 86400)][int]$AdmissionWaitSec,
        [ValidateRange(0, 86400)][int]$MarginSec = 90)
    $queueWaitSec = 300; $jobBudgetSec = 120; $claimedGraceSec = 120   # the um-run call in Wait-VenueQuiet.ps1
    $QuietMaxWaitSec + $queueWaitSec + $AdmissionWaitSec + $jobBudgetSec + $claimedGraceSec + $MarginSec
}

function Get-VenueTickets {
    <#
    .SYNOPSIS
    The venue's line, oldest ticket first. One row per ticket: name, path, state (LIVE | STALE | BUSY = being rewritten, counts as live), reason, text, ticket (parsed),
    position (1-based among the non-stale tickets; 0 for a stale one), ageSec and heartbeatAgeSec ($null when unreadable).
    #>
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', $NowUtc = $null)
    $now = Resolve-VenueNow $NowUtc
    $dir = Get-VenueTicketDir -Venue $Venue -ClaimDir $ClaimDir
    $rows = [System.Collections.Generic.List[object]]::new()
    $present = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    if (Test-Path -LiteralPath $dir -PathType Container) {
        foreach ($file in @(Get-ChildItem -LiteralPath $dir -Filter '*.ticket.json' -File -ErrorAction SilentlyContinue)) {
            $m = $script:TicketNameRx.Match($file.Name)
            if (-not $m.Success) { continue }
            [void]$present.Add($file.FullName)
            $keys = $null
            try { $keys = @([decimal]$m.Groups[1].Value, [decimal]$m.Groups[2].Value, [decimal]$m.Groups[3].Value) } catch { continue }   # a name whose number is past any decimal is no ticket of ours (pass 2 A7): skipped, never a throw out of the census
            $f = Read-VenueClaimFile $file.FullName -ShareDelete
            if (-not $f.exists) { continue }
            $row = [ordered]@{ name = $file.Name; path = $file.FullName; key = $keys[0]; pidKey = $keys[1]; startKey = $keys[2]; state = 'LIVE'; reason = $null; text = $f.text; ticket = $null; position = 0; ageSec = $null; heartbeatAgeSec = $null; lastPhase = $null }
            if ($f.busy) {
                $row.state = 'BUSY'
                $seen = $null
                if ($script:TicketPhaseSeen.TryGetValue($file.FullName, [ref]$seen)) { $row.lastPhase = $seen.phase }   # r8 rule 2: a busy file keeps the phase this process last read from it
            }
            else {
                $t = $null
                try { $t = $f.text | ConvertFrom-Json -ErrorAction Stop -NoEnumerate } catch { $t = $null }
                if ($t -is [Collections.IEnumerable] -and $t -isnot [string]) { $t = $null }   # r7 A10: a root array (which the pipeline would unwrap to its one element) is no ticket
                if ($null -eq $t -or [string]$t.schema -cne $script:TicketSchema -or [string]$t.venue -cne $Venue) {
                    if ($null -ne $f.lastWriteUtc -and ($now - $f.lastWriteUtc).TotalSeconds -lt $script:UnreadableGraceSec) { $row.reason = 'being-written' }
                    else { $row.state = 'STALE'; $row.reason = 'unreadable' }
                } else {
                    $row.ticket = $t
                    if ($script:TicketPhaseSeen.Count -ge 512) { $script:TicketPhaseSeen.Clear() }
                    $script:TicketPhaseSeen[$file.FullName] = [pscustomobject]@{ nonce = [string]$t.nonce; phase = $(if ($t.phase -is [string]) { [string]$t.phase } else { $null }) }
                    $why = Get-VenueTicketStaleReason -Ticket $t -NowUtc $now
                    if ($why) { $row.state = 'STALE'; $row.reason = $why }
                    $c = ConvertTo-VenueUtc $t.createdUtc; $b = ConvertTo-VenueUtc $t.heartbeatUtc
                    # r7 A12: clamped to the Int32 range ([int] of 4004121600 s, a ticket dated 1900, threw out of the census and out of a granted request)
                    if ($null -ne $c) { $row.ageSec = [int][Math]::Min(2147483647.0, [Math]::Max(0.0, ($now - $c).TotalSeconds)) }
                    if ($null -ne $b) { $row.heartbeatAgeSec = [int][Math]::Min(2147483647.0, [Math]::Max(0.0, ($now - $b).TotalSeconds)) }
                }
            }
            $rows.Add([pscustomobject]$row)
        }
    }
    $prefix = $null
    try { $prefix = [IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($dir)).TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar } catch { $prefix = $null }
    if ($null -ne $prefix) { foreach ($k in @($script:TicketPhaseSeen.Keys)) { if ($k.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase) -and -not $present.Contains($k)) { [void]$script:TicketPhaseSeen.Remove($k) } } }   # r8 rule 2: a ticket no longer in its folder is forgotten
    $sorted = @($rows | Sort-Object -Property key, pidKey, startKey, name)   # arrival tick, then owner pid, then owner start ticks: equal ticks never fall back to enumeration order
    $pos = 0
    foreach ($r in $sorted) { if ($r.state -cne 'STALE') { $pos++; $r.position = $pos } }
    $sorted
}

function Write-VenueTicketAtomic {
    # VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1 r5 (Grok CoS G4): the new body goes to a name beside the ticket and is moved over it in one replacing rename, so a reader sees the whole old
    # ticket or the whole new one, never a zero-length or half-written file (an in-place SetLength(0)+Write made an older READY ticket read as not ready, and a younger waiter overtook it).
    # The temp name does not end in .ticket.json, so Get-VenueTickets never lists it. Throws when the rename is refused (a handle without FileShare.Delete): Update-VenueTicket retries it
    # (five attempts, then returns BUSY), and Request-VenueClaim retries a BUSY for up to 2 s, then returns QUEUED with a TICKET_PHASE_BUSY note. A process that dies between the CreateNew and the
    # rename leaves its temp behind: Remove-VenueOrphanTicketTemps reaps those older than 5 minutes in Request-VenueClaim's stale sweep.
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][byte[]]$Bytes, [Diagnostics.Stopwatch]$Clock = $null, [ValidateRange(0.0, 3600.0)][double]$BudgetSec = 0)
    $tmp = $Path + '.' + [guid]::NewGuid().ToString('N') + '.tmp'
    try {
        # r8 rule 6: the budget is asked before the temp is written too, not only before the rename (a rename already running cannot be cut short: that half is the platform's)
        if ($BudgetSec -gt 0 -and $null -ne $Clock -and $Clock.Elapsed.TotalSeconds -ge $BudgetSec) { throw 'TICKET_BUDGET the budget ended before the temp write: nothing was written' }
        $fs = [IO.File]::Open($tmp, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
        try { $fs.Write($Bytes, 0, $Bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }
        if ($BudgetSec -gt 0 -and $null -ne $Clock -and $Clock.Elapsed.TotalSeconds -ge $BudgetSec) { throw 'TICKET_BUDGET the budget ended before the rename: nothing was published' }
        [IO.File]::Move($tmp, $Path, $true)   # MoveFileEx replace-existing. NOT [IO.File]::Replace: ReplaceFileW is not atomic for a concurrent open (measured: a reader saw the name ABSENT 1009 and BUSY 1541 times in 6 s of heartbeats, and an absent older ticket is no ticket at all), the rename-over showed 0 in 19058 reads. A ticket reaped between our read and this rename comes back, but only its heartbeating (so live) owner could have written it.
    } finally { if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue } }
}

$script:TicketTmpRx = [regex]'^[0-9]{19}-p[0-9]+-[0-9]+\.ticket\.json\.[0-9a-f]{32}\.tmp$'   # ASCII digits only (adversary A10)

function Test-VenueTicketPhaseReady {
    # A ticket may be the head of the line only with a stored phase that is a KNOWN ready one. cooldown is not; neither is a null, missing, mis-spelled or unknown phase (adversary A13: only the string cooldown was excluded, so any other value counted as ready).
    # r7 A10: a SCALAR string, compared ORDINALLY (the -c operators are culture-aware: a soft hyphen inside 'wait-ing' compared equal, and a one-element array stringified to its element).
    param($Phase)
    ($Phase -is [string]) -and $script:ReadyTicketPhases.Contains($Phase)
}
$script:ReadyTicketPhases = [Collections.Generic.HashSet[string]]::new([string[]]@('waiting', 'probing', 'supplementary'), [StringComparer]::Ordinal)

function Remove-VenueOrphanTicketTemps {
    # VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1 r6 (Grok CoS G8): reaps the `<ticket>.<guid>.tmp` files Write-VenueTicketAtomic leaves when its process dies between the temp's CreateNew and the rename.
    # Best effort: only a name of exactly that shape, only older than -OlderThanSec, and a file in use or already gone is skipped, never an error. A fresh temp is a heartbeat in flight and is kept.
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', [int]$OlderThanSec = 300)
    $dir = Get-VenueTicketDir -Venue $Venue -ClaimDir $ClaimDir
    if (-not (Test-Path -LiteralPath $dir -PathType Container)) { return }
    # r7 A14: under the ticket directory's lock, which a heartbeat holds from before its temp is written until after its rename: a temp seen here is no publisher's in flight (a wall-clock step or a long pause
    # made a live one look older than 5 minutes). Lock not free in 0.2 s: the sweep is skipped, it is best effort.
    $lock = Enter-VenueTicketLock -TicketPath (Join-Path $dir 'sweep') -TimeoutMs 200
    if ($null -eq $lock) { return }
    try {
        $cut = [DateTime]::UtcNow.AddSeconds(-$OlderThanSec)
        foreach ($f in @(Get-ChildItem -LiteralPath $dir -Filter '*.ticket.json.*.tmp' -File -ErrorAction SilentlyContinue)) {
            if (-not $script:TicketTmpRx.IsMatch($f.Name) -or $f.LastWriteTimeUtc -ge $cut) { continue }
            try { [IO.File]::Delete($f.FullName) } catch { $null = $_ }
        }
    } finally { Exit-VenueTicketLock $lock }
}

function Test-VenueAdoptedByName {
    # r8 rule 1: a ticket object Find-VenueOwnTicket made for a BUSY file carries adopted='by-name' and no nonce; the file it names is this owner's only when its pid is the one in the name and its run directory is the caller's.
    param($Ticket, $Parsed)
    $flag = $Ticket.PSObject.Properties['adopted']
    if ($null -eq $flag -or [string]$flag.Value -cne 'by-name' -or $null -eq $Parsed) { return $false }
    $k = Get-VenueTicketNameKey ([string]$Ticket.name)
    ($null -ne $k) -and ([string]$Parsed.ownerPid -ceq $k.pidText) -and ([string]$Parsed.runDir -ceq [string]$Ticket.runDir) -and -not [string]::IsNullOrEmpty([string]$Parsed.nonce)
}

function Update-VenueTicket {
    <#
    .SYNOPSIS
    Heartbeat: rewrite the ticket's heartbeat (and, when given, its phase and staleAfterSec) as a whole new file moved over the old one (Write-VenueTicketAtomic).
    Returns OK | LOST (the ticket is gone or is not ours) | BUSY (a reader or the rename was refused five times; nothing was written). Every caller branches on all three:
    Request-VenueClaim retries BUSY for up to 2 s and then answers QUEUED (note TICKET_PHASE_BUSY); the lease batch's cooldown heartbeat retakes on LOST and logs TICKET_HEARTBEAT_MISSED on BUSY;
    the chain's probing/supplementary phase sets log TICKET_PHASE_<result> on LOST or BUSY.
    #>
    param([Parameter(Mandatory)]$Ticket, [ValidateSet('', 'waiting', 'cooldown', 'probing', 'supplementary')][string]$Phase = '', [int]$StaleAfterSec = 0, $NowUtc = $null, [ValidateRange(0.0, 3600.0)][double]$BudgetSec = 0)   # r8 rule 6: 0 (none) through 3600 s; NaN, a negative and Infinity are refused at binding. Every phase a caller passes (the chain runner sets probing and supplementary; the lease batch cooldown; a request waiting). ValidateSet is case-insensitive: stored lower-case below, as New-VenueTicket does. -BudgetSec (adversary A6, 0 = none): no attempt starts, and no back-off sleeps, past this many seconds (a monotonic clock), so a caller's bound is a bound
    $storedPhase = if ($Phase) { ConvertTo-VenueTicketPhase $Phase @('waiting', 'cooldown', 'probing', 'supplementary') } else { '' }   # r9 A4: the canonical word, matched ordinally
    $now = Resolve-VenueNow $NowUtc
    $clock = [Diagnostics.Stopwatch]::StartNew()
    for ($attempt = 1; $attempt -le 5; $attempt++) {
        if ($attempt -gt 1) { Start-Sleep -Milliseconds (Get-VenueBackoffMs ($attempt - 1) $clock $BudgetSec) }   # every retry path below is a `continue`, and the back-off is slept here, never while the lock is held
        if ($BudgetSec -gt 0 -and $clock.Elapsed.TotalSeconds -ge $BudgetSec) { break }
        # adversary A2: the nonce check and the rename are one critical section under the ticket directory's lock, which every remover of a ticket (Remove-VenueTicket, the reaper) takes too. A File.Move over an ABSENT
        # name creates it (a rename-over also fails while ANY handle is open on the destination, measured, so no read handle can be held across it), so without the lock a ticket removed between the check and the rename came back.
        if (-not (Test-Path -LiteralPath $Ticket.path -PathType Leaf)) { return 'LOST' }   # no lock for a ticket that is not there
        if ($BudgetSec -gt 0 -and $clock.Elapsed.TotalSeconds -ge $BudgetSec) { break }   # r9 A5: asked again after the path check (a slow share can spend the whole budget in it): no lock attempt starts past the budget
        $lock = Enter-VenueTicketLock -TicketPath $Ticket.path -TimeoutMs $(if ($BudgetSec -gt 0) { [int][Math]::Max(1.0, [Math]::Min(1000.0, ($BudgetSec - $clock.Elapsed.TotalSeconds) * 1000.0)) } else { 1000 })
        if ($null -eq $lock) { continue }
        try {
            if ($BudgetSec -gt 0 -and $clock.Elapsed.TotalSeconds -ge $BudgetSec) { continue }   # r8 rule 6: asked again with the lock taken, before the read (the lock can be won late)
            if (-not (Test-Path -LiteralPath $Ticket.path -PathType Leaf)) { return 'LOST' }
            if ($BudgetSec -gt 0 -and $clock.Elapsed.TotalSeconds -ge $BudgetSec) { continue }   # r9 A5: and once more after this path check, before the read handle is opened
            $text = $null
            $fs = $null
            try {
                $fs = [IO.File]::Open($Ticket.path, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::Read -bor [IO.FileShare]::Delete))
                try { $sr = [IO.StreamReader]::new($fs, [Text.UTF8Encoding]::new($false), $false, 4096, $true); $text = $sr.ReadToEnd(); $sr.Dispose() } finally { $fs.Dispose() }
            } catch { continue }
            $j = $null; try { $j = $text | ConvertFrom-Json -ErrorAction Stop } catch { $j = $null }
            $want = [string]$Ticket.nonce
            if ($null -ne $j -and $want -ceq '' -and (Test-VenueAdoptedByName $Ticket $j)) { $want = [string]$j.nonce; try { $Ticket.nonce = $want } catch { $null = $_ } }   # r8 rule 1: a ticket adopted by NAME (its file was busy) takes its nonce from the file, once the file proves to be this owner's
            if ($null -eq $j -or $want -ceq '' -or [string]$j.nonce -cne $want) { return 'LOST' }
            $fields = [ordered]@{
                schema = [string]$j.schema; venue = [string]$j.venue; ownerPid = [int]$j.ownerPid; ownerCreatedUtc = (ConvertTo-VenueUtc $j.ownerCreatedUtc).ToString('o'); host = [string]$j.host
                runDir = [string]$j.runDir; purpose = [string]$j.purpose; createdUtc = (ConvertTo-VenueUtc $j.createdUtc).ToString('o'); heartbeatUtc = $now.ToString('o')
                staleAfterSec = $(if ($StaleAfterSec -gt 0) { $StaleAfterSec } else { [int]$j.staleAfterSec }); phase = $(if ($storedPhase) { $storedPhase } else { [string]$j.phase }); nonce = [string]$j.nonce
            }
            try { Write-VenueTicketAtomic -Path $Ticket.path -Bytes (ConvertTo-VenueTicketBytes $fields) -Clock $clock -BudgetSec $BudgetSec }   # r7 A6: the budget is asked once more right before the publish
            catch { if (-not (Test-Path -LiteralPath $Ticket.path -PathType Leaf)) { return 'LOST' }; continue }
            return 'OK'
        } finally { Exit-VenueTicketLock $lock }
    }
    'BUSY'
}

function Enter-VenueTicketLock {
    # adversary A2: one lock per ticket directory, held only for a ticket's nonce-check-and-publish, for a ticket's removal and for the orphan-temp sweep. Returns the lock once owned, or $null when it could not be
    # taken in -TimeoutMs (the caller then answers BUSY and retries).
    # r7 A4 + pass 2 A3: the lock is an EXCLUSIVELY OPENED FILE (<ticket dir>\.ticket.lock, FileMode.OpenOrCreate, FileShare.None), never a name: the file system decides what is the same directory, so a relative, dot-dot or
    # junction spelling of the claim folder all reach the one lock file (a named mutex keyed on the path's spelling did not). A holder that dies releases it with its process; the file is left in place and never listed
    # (it is neither *.ticket.json nor a ticket temp). Works across sessions and over a shared claim folder. The directory must exist (a ticket is in it).
    param([Parameter(Mandatory)][string]$TicketPath, [int]$TimeoutMs = 1000)
    $dir = $null
    try { $dir = [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($TicketPath))) } catch { $dir = $null }
    if ([string]::IsNullOrEmpty($dir) -or -not (Test-Path -LiteralPath $dir -PathType Container)) { return $null }
    $lockPath = Join-Path $dir '.ticket.lock'
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while ($true) {
        try { return [IO.File]::Open($lockPath, [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None) }
        catch { if ($clock.Elapsed.TotalMilliseconds -ge $TimeoutMs) { return $null } }
        Start-Sleep -Milliseconds 15
        if ($clock.Elapsed.TotalMilliseconds -ge $TimeoutMs) { return $null }   # r8 rule 6: no attempt starts after the timeout (the budget of an update): the lock may have been released during the sleep
    }
}

function Exit-VenueTicketLock($Lock) {
    if ($null -eq $Lock) { return }
    try { $Lock.Dispose() } catch { $null = $_ }
}

function Remove-VenueTicketFile {
    # adversary A2: the one way a ticket file is removed (the owner's Remove-VenueTicket and the reaper in Request-VenueClaim): under the ticket directory's lock, so a heartbeat between its nonce
    # check and its rename cannot bring the ticket back. Same answers as Remove-VenueClaimIfUnchanged (REMOVED | CHANGED | ABSENT | BUSY); BUSY also when the lock was not free in 1 s.
    param([Parameter(Mandatory)][string]$Path, [string]$ExpectedText = $null, [string]$ExpectedNonce = '')
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return 'ABSENT' }
    $lock = Enter-VenueTicketLock -TicketPath $Path -TimeoutMs 1000
    if ($null -eq $lock) { return 'BUSY' }
    try { Remove-VenueClaimIfUnchanged -Path $Path -ExpectedText $ExpectedText -ExpectedNonce $ExpectedNonce } finally { Exit-VenueTicketLock $lock }
}

function Get-VenueBackoffMs {
    # The back-off before the next attempt: 40 ms x attempt, cut to what is left of a budget (adversary A6) so a sleep never runs past it.
    param([int]$Attempt, [Diagnostics.Stopwatch]$Clock, [double]$BudgetSec = 0)
    $ms = 40.0 * $Attempt
    if ($BudgetSec -gt 0) { $ms = [Math]::Min([double]$ms, ($BudgetSec - $Clock.Elapsed.TotalSeconds) * 1000.0) }   # a [double] first operand (the Int32 overload rounds)
    [int][Math]::Floor([Math]::Max(0.0, $ms))   # Floor, never a cast ([int]0.6 is 1): a back-off never outlasts what is left
}

function Remove-VenueTicket {
    <#
    .SYNOPSIS
    End the caller's place in the line (only when the file still carries the ticket's nonce). Returns REMOVED | CHANGED | ABSENT | BUSY.
    #>
    param([Parameter(Mandatory)]$Ticket)
    $nonce = [string]$Ticket.nonce
    if ($nonce -ceq '' -and $null -ne $Ticket.PSObject.Properties['adopted']) {
        # r8 rule 1: a ticket adopted by NAME (its file was busy when Find-VenueOwnTicket found it): the nonce is read now. A file still busy cannot be ended yet (BUSY, kept and tried again); one that is not this owner's is CHANGED.
        $f = Read-VenueClaimFile $Ticket.path -ShareDelete
        if (-not $f.exists) { return 'ABSENT' }
        if ($f.busy) { return 'BUSY' }
        $j = $null; try { $j = $f.text | ConvertFrom-Json -ErrorAction Stop } catch { $j = $null }
        if (-not (Test-VenueAdoptedByName $Ticket $j)) { return 'CHANGED' }
        $nonce = [string]$j.nonce
    }
    Remove-VenueTicketFile -Path $Ticket.path -ExpectedNonce $nonce
}

function Find-VenueOwnTicket {
    # r7 adversary A7: this owner's oldest live ticket for the same run directory and purpose, as the ticket object New-VenueTicket returns, or $null. Used to take over a ticket whose creating call the caller gave up on.
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', [string]$RunDir = '', [string]$Purpose = '', [int]$OwnerPid = $PID, $NowUtc = $null)
    $ownStart = Get-VenueProcessStartUtc $OwnerPid
    foreach ($row in @(Get-VenueTickets -Venue $Venue -ClaimDir $ClaimDir -NowUtc $NowUtc)) {   # oldest first
        if ($row.state -ceq 'STALE') { continue }
        if ($null -eq $row.ticket) {
            # r8 rule 1 (adversary r7 pass 3 A7): a ticket whose file is BUSY (its creating call was given up on while the write still held it) is this owner's when the pid and start ticks in its NAME are this owner's.
            # It is adopted by name (no nonce yet: Update-VenueTicket and Remove-VenueTicket read it from the file once it opens), never replaced by a second, later ticket.
            if ($row.state -ceq 'BUSY' -and $null -ne $ownStart -and $ownStart -ne [DateTime]::MinValue -and $row.pidKey -eq [decimal]$OwnerPid -and $row.startKey -eq [decimal]$ownStart.Ticks) {
                $seen = $null; $nonce = ''
                if ($script:TicketPhaseSeen.TryGetValue($row.path, [ref]$seen)) { $nonce = [string]$seen.nonce }
                return [pscustomobject]@{ name = $row.name; path = $row.path; nonce = $nonce; venue = $Venue; runDir = $RunDir; ownerPid = $OwnerPid; createdUtc = ''; adopted = 'by-name' }
            }
            continue
        }
        $tk = $row.ticket
        if ([string]$tk.runDir -cne $RunDir -or [string]$tk.purpose -cne $Purpose -or [string]$tk.ownerPid -cne [string]$OwnerPid -or [string]::IsNullOrEmpty([string]$tk.nonce)) { continue }
        return [pscustomobject]@{ name = $row.name; path = $row.path; nonce = [string]$tk.nonce; venue = $Venue; runDir = $RunDir; ownerPid = $OwnerPid; createdUtc = [string]$tk.createdUtc }
    }
    $null
}

function Get-VenueSettledLive {
    # r7 adversary A3 / A2: the live line (tickets that are not STALE) with every OLDER ticket whose file was busy for a moment (no parsed ticket, so no known phase) read again, for up to 1 s, before a head is chosen
    # from it (a ticket being created or renamed over is busy for milliseconds). One still unreadable after that stays "phase unknown, not ready", so a ticket held for good never blocks the line.
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', $NowUtc = $null, [Parameter(Mandatory)][string]$MyName, $Live = $null, [string]$MyRunDir = '')
    $now = Resolve-VenueNow $NowUtc
    if ($null -eq $Live) { $Live = @(Get-VenueTickets -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now | Where-Object { $_.state -cne 'STALE' }) }
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while ($clock.Elapsed.TotalSeconds -lt 1.0) {
        $mine = @($Live | Where-Object { $_.name -ceq $MyName })
        # r8 rules 1 and 2: an older busy file is waited for only when it is neither the caller's own (never blocks it) nor last seen ready (its phase is known: a head)
        if ($mine.Count -eq 0 -or @($Live | Where-Object { $null -eq $_.ticket -and $_.name -cne $MyName -and $_.position -lt $mine[0].position -and -not (Test-VenueTicketPhaseReady (Get-VenueRowPhase $_)) -and -not (Test-VenueOwnTicketRow $_ $MyName $MyRunDir) }).Count -eq 0) { break }
        Start-Sleep -Milliseconds 100
        $Live = @(Get-VenueTickets -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now | Where-Object { $_.state -cne 'STALE' })
    }
    $Live   # unrolled: every caller wraps the call in @()
}

function Select-VenueHead {
    # The head of a live line: the caller's own ticket, or the oldest ticket that is READY (a known ready phase). Returns zero or one row.
    # r8 rules 1 and 2: a ticket of the caller's own process and run never blocks it, and a busy file counts with the phase this process last read from it (a ticket never read stays "phase unknown, not ready").
    param($Live, [Parameter(Mandatory)][string]$MyName, [string]$MyRunDir = '')
    @($Live | Where-Object { $_.name -ceq $MyName -or ((Test-VenueTicketPhaseReady (Get-VenueRowPhase $_)) -and -not (Test-VenueOwnTicketRow $_ $MyName $MyRunDir)) } | Select-Object -First 1)
}

function Request-VenueClaim {
    <#
    .SYNOPSIS
    Try ONCE to take the venue's claim (it never waits; the caller decides whether to poll). Stale claims found on the way are broken (each once).
    With -UseTicket (or a -Ticket from an earlier call) the caller first takes / refreshes its place in the line, removes stale tickets, and only the OLDEST LIVE
    ticket may try the claim; any other gets state QUEUED. Without either it is the old ticketless attempt.
    .OUTPUTS
    [pscustomobject]@{ granted; state (TAKEN | LIVE | BUSY | QUEUED); claim (ours when granted, the holder's when LIVE or QUEUED); path; broken (one {reason; claim} per stale claim broken);
    ticket (the caller's, keep it and pass it back; $null when ticketless); queue (the live tickets, oldest first); position (the caller's place, 0 when ticketless); staleTickets (one {reason; name; ticket} per stale ticket removed); note ('' or a typed line the caller logs: TICKET_PHASE_BUSY when the flip to waiting stayed BUSY for 2 s, state QUEUED) }
    -NowUtc is the clock for tickets only (a test seam); the claim's own expiry always uses the real clock.
    #>
    param([Parameter(Mandatory)][string]$Venue, [Parameter(Mandatory)][string]$RunDir, [string]$Purpose = '', [ValidateRange(60, 86400)][int]$TtlSec = 10800,
        [string]$ClaimDir = '', [int]$OwnerPid = $PID, [switch]$UseTicket, $Ticket = $null, [ValidateRange(1, 86400)][int]$TicketStaleAfterSec = 90, $NowUtc = $null)
    $attemptArgs = @{ Venue = $Venue; RunDir = $RunDir; Purpose = $Purpose; TtlSec = $TtlSec; ClaimDir = $ClaimDir; OwnerPid = $OwnerPid }
    if (-not $UseTicket -and $null -eq $Ticket) {
        return (Invoke-VenueClaimAttempt @attemptArgs | Add-Member -NotePropertyName ticket -NotePropertyValue $null -PassThru | Add-Member -NotePropertyName queue -NotePropertyValue @() -PassThru |
            Add-Member -NotePropertyName position -NotePropertyValue 0 -PassThru | Add-Member -NotePropertyName staleTickets -NotePropertyValue @() -PassThru | Add-Member -NotePropertyName note -NotePropertyValue '' -PassThru)
    }
    $now = Resolve-VenueNow $NowUtc
    $t = $Ticket
    # r7 adversary A7: one place in the line per owner. A ticket this owner already made for this same run and purpose, whose creating call was given up on by the caller after the file was written (so the
    # caller holds no reference to it), is taken over here instead of being queued behind by a second, later ticket of the same owner. It then goes through the same flip to waiting as any ticket.
    if ($null -eq $t) { $t = Find-VenueOwnTicket -Venue $Venue -ClaimDir $ClaimDir -RunDir $RunDir -Purpose $Purpose -OwnerPid $OwnerPid -NowUtc $now }
    if ($null -ne $t) {
        # Grok CoS G7 (#878): act on EVERY answer of the cooldown -> waiting flip. LOST: taken out from under us, back of the line. BUSY: the rename was refused (a handle without FileShare.Delete), the ticket
        # still reads its old phase, so do NOT go on as if it landed (the line would see a not-ready ticket while we try for the claim): retry for up to 2 s, then answer QUEUED with a typed note.
        # adversary A6: the 2 s is measured on a monotonic clock and handed to every update as its budget (-BudgetSec), so no attempt starts and no back-off sleeps past it: a flip that lands is inside 2 s.
        $flipClock = [Diagnostics.Stopwatch]::StartNew()
        $flip = ''
        while ($true) {
            $room = 2.0 - $flipClock.Elapsed.TotalSeconds
            if ($room -le 0) { $flip = 'BUSY'; break }
            $flip = [string](Update-VenueTicket -Ticket $t -Phase 'waiting' -StaleAfterSec $TicketStaleAfterSec -NowUtc $now -BudgetSec $room)
            if ($flip -cne 'BUSY') { break }
        }
        if ($flip -ceq 'LOST') { $t = $null }
        elseif ($flip -cne 'OK') {
            $busyLine = @(Get-VenueTickets -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now | Where-Object { $_.state -cne 'STALE' })
            $busyMine = @($busyLine | Where-Object { $_.name -ceq $t.name })
            # adversary A4: a refused heartbeat only matters when it left the ticket NOT ready. A ticket that already reads a ready phase (a read-only observer without FileShare.Delete refused the rename) goes on to the claim like any ready head.
            $mineReady = ($busyMine.Count -gt 0 -and $null -ne $busyMine[0].ticket -and (Test-VenueTicketPhaseReady $busyMine[0].ticket.phase))
            if (-not $mineReady) {
                $busySeen = Get-VenueClaim -Venue $Venue -ClaimDir $ClaimDir
                return [pscustomobject]@{ granted = $false; state = 'QUEUED'; claim = $busySeen.claim; path = $busySeen.path; broken = @(); ticket = $t; queue = $busyLine; position = $(if ($busyMine.Count -gt 0) { [int]$busyMine[0].position } else { 0 }); staleTickets = @()
                    note = "TICKET_PHASE_BUSY ticket=$($t.name) phase=waiting result=$flip (the flip to waiting did not land in 2 s; queued, tried again at the next request)" }
            }
        }
    }
    if ($null -eq $t) { $t = New-VenueTicket -Venue $Venue -RunDir $RunDir -Purpose $Purpose -StaleAfterSec $TicketStaleAfterSec -ClaimDir $ClaimDir -OwnerPid $OwnerPid -NowUtc $now }
    $removed = [System.Collections.Generic.List[object]]::new()
    Remove-VenueOrphanTicketTemps -Venue $Venue -ClaimDir $ClaimDir   # G8: best-effort reap of temps an earlier writer died on
    $line = Get-VenueTickets -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now
    $stale = @($line | Where-Object { $_.state -ceq 'STALE' })
    foreach ($s in $stale) {
        if ((Remove-VenueTicketFile -Path $s.path -ExpectedText $s.text) -ceq 'REMOVED') { $removed.Add([pscustomobject]@{ reason = $s.reason; name = $s.name; ticket = $s.ticket }) }
    }
    if ($stale.Count -gt 0) { $line = Get-VenueTickets -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now }
    # adversary A3 / r7 A2: an OLDER ticket whose file is busy for a moment is read again (Get-VenueSettledLive) before the head is chosen, here and again after a grant
    $live = @(Get-VenueSettledLive -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now -MyName $t.name -MyRunDir $RunDir -Live @($line | Where-Object { $_.state -cne 'STALE' }))
    $mine = @($live | Where-Object { $_.name -ceq $t.name })
    $position = $(if ($mine.Count -gt 0) { [int]$mine[0].position } else { 0 })
    # VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1: the head is the oldest live ticket that is READY. A ticket in phase 'cooldown' (its holder is waiting out Bachelor's lease cooldown or budget and
    # cannot take the claim yet) keeps its place but never blocks a ready waiter behind it; the caller's own ticket was just refreshed to 'waiting', so it is always ready.
    # A ticket whose phase cannot be read (no parsed ticket), or is not a KNOWN ready phase (adversary A13), is not known to be ready, so it cannot block either: it keeps its place and is judged at the next request.
    $head = @(Select-VenueHead -Live $live -MyName $t.name -MyRunDir $RunDir)
    if ($head.Count -eq 0 -or $head[0].name -cne $t.name) {
        $seen = Get-VenueClaim -Venue $Venue -ClaimDir $ClaimDir
        return [pscustomobject]@{ granted = $false; state = 'QUEUED'; claim = $seen.claim; path = $seen.path; broken = @(); ticket = $t; queue = $live; position = $position; staleTickets = @($removed); note = '' }
    }
    $r = Invoke-VenueClaimAttempt @attemptArgs
    if ($r.granted) {
        # adversary A1: the head was chosen from a snapshot, and an older ticket may have become ready since (its flip out of cooldown landed after the snapshot, while the claim was still held by another): a claim taken
        # from that stale snapshot is given back when the line NOW has an older ready ticket ahead of ours, so "ready first in line" holds when the claim frees. The older one asks again at its next poll.
        # r7 A3: the give-back is retried (a reader of the claim file refuses a release), and a claim that cannot be given back is KEPT as a grant (it still names this owner; a QUEUED answer would leak it).
        # r7 A12: a census that cannot be made (any throw) never costs a granted claim: the base returned the grant without one.
        $grantClock = [Diagnostics.Stopwatch]::StartNew()
        try {
            $after = @(Get-VenueSettledLive -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now -MyName $t.name -MyRunDir $RunDir)
            $headAfter = @(Select-VenueHead -Live $after -MyName $t.name -MyRunDir $RunDir)
            if ($headAfter.Count -gt 0 -and $headAfter[0].name -cne $t.name) {
                $back = ''
                for ($giveBack = 1; $giveBack -le 5; $giveBack++) {
                    $back = [string](Release-VenueClaim -Venue $Venue -Nonce $r.claim.nonce -ClaimDir $ClaimDir)
                    if ($back -cin @('RELEASED', 'ABSENT', 'NOT_OURS')) { break }
                    Start-Sleep -Milliseconds (100 * $giveBack)
                }
                if ($back -cin @('RELEASED', 'ABSENT', 'NOT_OURS')) {
                    $seen = $null; try { $seen = Get-VenueClaim -Venue $Venue -ClaimDir $ClaimDir } catch { $seen = $null }
                    # r8 rule 7 (adversary r7 pass 3 A11): the queue returned is the census made AFTER the give-back, so the place returned is the caller's in that census (the snapshot's place could be one past it)
                    $myAfter = @($after | Where-Object { $_.name -ceq $t.name })
                    return [pscustomobject]@{ granted = $false; state = 'QUEUED'; claim = $(if ($seen) { $seen.claim }); path = $r.path; broken = @($r.broken); ticket = $t; queue = $after; position = $(if ($myAfter.Count -gt 0) { [int]$myAfter[0].position } else { $position }); staleTickets = @($removed); note = '' }
                }
            }
        } catch { $null = $_ }
        # r7 pass 2 A2: the census above can take long (a slow claim folder) and a short claim can expire meanwhile and be replaced: a grant that is more than 2 s old is checked to still name this owner before it
        # is handed over; one that does not is answered QUEUED with the holder's claim, never as a grant with an obsolete nonce.
        if ($grantClock.Elapsed.TotalSeconds -gt 2.0) {
            $own = $null; try { $own = Get-VenueClaim -Venue $Venue -ClaimDir $ClaimDir } catch { $own = $null }
            # r8 rule 3 (adversary r7 pass 3 A4): lost only on a POSITIVE answer: no claim (FREE), a stale one, or a live one that names ANOTHER nonce. A BUSY read (the file is held, and still names this owner) is not a loss.
            $lost = $null -ne $own -and ($own.state -cin @('FREE', 'STALE') -or ($own.state -ceq 'LIVE' -and $null -ne $own.claim -and -not [string]::IsNullOrEmpty([string]$own.claim.nonce) -and [string]$own.claim.nonce -cne [string]$r.claim.nonce))
            if ($lost) {
                return [pscustomobject]@{ granted = $false; state = 'QUEUED'; claim = $own.claim; path = $r.path; broken = @($r.broken); ticket = $t; queue = $live; position = $position; staleTickets = @($removed); note = '' }
            }
        }
    }
    $r | Add-Member -NotePropertyName ticket -NotePropertyValue $t -PassThru | Add-Member -NotePropertyName queue -NotePropertyValue $live -PassThru |
        Add-Member -NotePropertyName position -NotePropertyValue $position -PassThru | Add-Member -NotePropertyName staleTickets -NotePropertyValue @($removed) -PassThru | Add-Member -NotePropertyName note -NotePropertyValue '' -PassThru
}

function Update-VenueClaim {
    <#
    .SYNOPSIS
    BACHELOR-LEASE-BATCH-LEGS-1 r5 (dot 242171b3 B1): move the expiry of the venue's claim to now + -TtlSec, if it is still the one with -Nonce. The file is opened
    exclusively (FileShare.None: a reader sees BUSY, never a half-written claim), re-read, and only its expiresUtc is rewritten in place; every other byte stays, so a
    breaker that judged the old text finds it CHANGED and never removes a renewed claim. Returns @{ state (RENEWED | NOT_OURS | ABSENT | BUSY); expiresUtc }.
    #>
    param([Parameter(Mandatory)][string]$Venue, [Parameter(Mandatory)][string]$Nonce, [ValidateRange(60, 86400)][int]$TtlSec = 10800, [string]$ClaimDir = '')
    $path = Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir
    for ($attempt = 1; $attempt -le 5; $attempt++) {
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return [pscustomobject]@{ state = 'ABSENT'; expiresUtc = $null } }
        $fs = $null
        try { $fs = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None) } catch { Start-Sleep -Milliseconds (50 * $attempt); continue }
        try {
            $sr = [IO.StreamReader]::new($fs, [Text.UTF8Encoding]::new($false), $false, 4096, $true)
            $text = $sr.ReadToEnd(); $sr.Dispose()
            $j = $null; try { $j = $text | ConvertFrom-Json -ErrorAction Stop } catch { $j = $null }
            if ($null -eq $j -or [string]$j.nonce -cne $Nonce -or $text -cnotmatch '"expiresUtc":"[^"]*"') { return [pscustomobject]@{ state = 'NOT_OURS'; expiresUtc = $null } }
            $expires = [DateTime]::UtcNow.AddSeconds($TtlSec).ToString('o')
            $bytes = [Text.UTF8Encoding]::new($false).GetBytes(($text -creplace '"expiresUtc":"[^"]*"', ('"expiresUtc":"' + $expires + '"')))
            $fs.SetLength(0); $fs.Position = 0
            $fs.Write($bytes, 0, $bytes.Length); $fs.Flush($true)
            return [pscustomobject]@{ state = 'RENEWED'; expiresUtc = $expires }
        } finally { $fs.Dispose() }
    }
    [pscustomobject]@{ state = 'BUSY'; expiresUtc = $null }
}

function Get-VenueClaimStatus {
    <#
    .SYNOPSIS
    The venue's claim and its whole line in one object: venue, claim (Get-VenueClaim), tickets (Get-VenueTickets, stale ones included, oldest first).
    #>
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', $NowUtc = $null)
    $now = Resolve-VenueNow $NowUtc
    [pscustomobject]@{ venue = $Venue; claim = (Get-VenueClaim -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now); tickets = (Get-VenueTickets -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now); nowUtc = $now.ToString('o') }
}

function Format-VenueClaimStatus {
    # One CLAIM_STATUS line, one TICKET_QUEUE line, then one TICKET / TICKET_STALE line per ticket with its owner run dir, pid and age.
    param([Parameter(Mandatory)]$Status)
    $c = $Status.claim
    $held = ''
    if ($c.claim) {
        $claimed = ConvertTo-VenueUtc $c.claim.claimedUtc
        $age = $(if ($null -ne $claimed) { [int][Math]::Max(0.0, ((ConvertTo-VenueUtc $Status.nowUtc) - $claimed).TotalSeconds) } else { 'UNKNOWN' })
        $held = " holderPid=$($c.claim.ownerPid) runDir=$($c.claim.runDir) purpose=$($c.claim.purpose) ageSec=$age expiresUtc=$((ConvertTo-VenueUtc $c.claim.expiresUtc).ToString('o'))"
    }
    "CLAIM_STATUS venue=$($Status.venue) state=$($c.state)$(if ($c.reason) { " reason=$($c.reason)" })$held"
    $live = @($Status.tickets | Where-Object { $_.state -cne 'STALE' })
    "TICKET_QUEUE venue=$($Status.venue) live=$($live.Count) stale=$(@($Status.tickets).Count - $live.Count)"
    foreach ($r in $Status.tickets) {
        $t = $r.ticket
        $who = $(if ($t) { "pid=$($t.ownerPid) runDir=$($t.runDir) purpose=$($t.purpose) ageSec=$($r.ageSec) heartbeatAgeSec=$($r.heartbeatAgeSec) phase=$($t.phase) staleAfterSec=$($t.staleAfterSec)" } else { "state=$($r.state) (unparsed)" })
        if ($r.state -ceq 'STALE') { "TICKET_STALE reason=$($r.reason) $who name=$($r.name)" } else { "TICKET position=$($r.position) $who name=$($r.name)" }
    }
}

function Format-VenueTicketQueue {
    # The line on one short string for a log line: "#1 pid=.. age=..s run=..; #2 ...".
    param([AllowEmptyCollection()][object[]]$Queue = @())
    if (@($Queue).Count -eq 0) { return 'empty' }
    (@($Queue | ForEach-Object { "#$($_.position) pid=$($_.ticket.ownerPid) age=$($_.ageSec)s run=$($_.ticket.runDir)" })) -join '; '
}

function Release-VenueClaim {
    <#
    .SYNOPSIS
    Release the venue's claim if it is still the one with -Nonce. Returns RELEASED | NOT_OURS | ABSENT | BUSY.
    #>
    param([Parameter(Mandatory)][string]$Venue, [Parameter(Mandatory)][string]$Nonce, [string]$ClaimDir = '', [ValidateRange(1, 5)][int]$MaxAttempts = 5)
    $path = Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir
    switch (Remove-VenueClaimIfUnchanged -Path $path -ExpectedNonce $Nonce -MaxAttempts $MaxAttempts) {
        'REMOVED' { 'RELEASED' }
        'CHANGED' { 'NOT_OURS' }
        default { $_ }
    }
}

function ConvertFrom-VenueGateLog {
    <#
    .SYNOPSIS
    The venue's quiet probes from one or more gate logs: one record per job id (a job id seen twice counts once), hour = the UTC hour of the job id's stamp.
    #>
    param([AllowEmptyCollection()][string[]]$Path = @(), [Parameter(Mandatory)][string]$Venue)
    $rx = [regex]'^PROBE (venue-quiet-probe-(\d{8}T\d{6})\d{3}Z) (\S+) samples=\S+ mean=(\S+) state=(QUIET|BUSY|UNKNOWN)\b'
    $seen = @{}
    $records = [System.Collections.Generic.List[object]]::new()
    foreach ($p in $Path) {
        if ([string]::IsNullOrWhiteSpace($p) -or -not (Test-Path -LiteralPath $p -PathType Leaf)) { continue }
        foreach ($line in [IO.File]::ReadAllLines($p)) {
            $m = $rx.Match($line)
            if (-not $m.Success -or $m.Groups[3].Value -cne $Venue) { continue }
            $id = $m.Groups[1].Value
            if ($seen.ContainsKey($id)) { continue }
            $seen[$id] = $true
            $utc = [DateTime]::ParseExact($m.Groups[2].Value, 'yyyyMMddTHHmmss', [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal)
            $records.Add([pscustomobject]@{ jobId = $id; venue = $Venue; utc = $utc; hour = $utc.Hour; date = $utc.ToString('yyyy-MM-dd'); state = $m.Groups[5].Value; mean = $m.Groups[4].Value; log = $p })
        }
    }
    , $records.ToArray()
}

function Get-VenueQuietRateTable {
    <#
    .SYNOPSIS
    One row per UTC hour of day that has probes: hourUtc, probes (measured: QUIET + BUSY), quiet, unknown, ratePercent (QUIET / probes, 0.1; $null with no
    measured probe) and days (distinct dates the hour was seen on).
    #>
    param([AllowEmptyCollection()][object[]]$Records = @())
    $rows = [System.Collections.Generic.List[object]]::new()
    foreach ($g in @($Records | Group-Object { [int]$_.hour } | Sort-Object { [int]$_.Name })) {
        $quiet = @($g.Group | Where-Object { $_.state -ceq 'QUIET' }).Count
        $busy = @($g.Group | Where-Object { $_.state -ceq 'BUSY' }).Count
        $unknown = @($g.Group | Where-Object { $_.state -ceq 'UNKNOWN' }).Count
        $probes = $quiet + $busy
        $rows.Add([pscustomobject]@{
            hourUtc = [int]$g.Name; probes = $probes; quiet = $quiet; unknown = $unknown
            ratePercent = $(if ($probes -gt 0) { [Math]::Round(100.0 * $quiet / $probes, 1) } else { $null })
            days = @($g.Group | ForEach-Object { $_.date } | Sort-Object -Unique).Count
        })
    }
    , $rows.ToArray()
}

function Format-VenueQuietRateTable {
    param([AllowEmptyCollection()][object[]]$Table = @(), [string]$Venue = '')
    $p = ($Table | Measure-Object -Property probes -Sum).Sum; $q = ($Table | Measure-Object -Property quiet -Sum).Sum; $u = ($Table | Measure-Object -Property unknown -Sum).Sum
    "QUIET_RATE_TABLE venue=$Venue hours=$(@($Table).Count) probes=$([int]$p) quiet=$([int]$q) unknown=$([int]$u)"
    foreach ($r in $Table) {
        "QUIET_RATE hour={0:00}Z probes={1} quiet={2} unknown={3} rate={4} days={5}" -f $r.hourUtc, $r.probes, $r.quiet, $r.unknown, $(if ($null -eq $r.ratePercent) { 'n/a' } else { '{0:0.0}%' -f $r.ratePercent }), $r.days
    }
}

function Select-VenueQuietWindow {
    <#
    .SYNOPSIS
    Whether a chain should run now or wait for a later UTC hour. WAIT only when the current hour has at least -MinProbes measured probes at a rate under
    -PreferRatePercent AND a later hour within -HorizonHours (searched in order, nearest first) has at least -MinProbes at a rate at or above it, and that
    hour starts before -DeadlineUtc. Otherwise RUN_NOW, with the reason.
    .OUTPUTS
    [pscustomobject]@{ action (RUN_NOW | WAIT); reason; currentHour; currentRate; currentProbes; targetHour; targetUtc; targetRate; waitSec }
    #>
    param([AllowEmptyCollection()][object[]]$Table = @(), [DateTime]$NowUtc = [DateTime]::UtcNow, [double]$PreferRatePercent = 30.0,
        [ValidateRange(1, 23)][int]$HorizonHours = 6, [ValidateRange(1, 1000)][int]$MinProbes = 3, $DeadlineUtc = $null)
    $now = $NowUtc.ToUniversalTime()
    $byHour = @{}; foreach ($r in $Table) { $byHour[[int]$r.hourUtc] = $r }
    $cur = $byHour[$now.Hour]
    $out = [ordered]@{ action = 'RUN_NOW'; reason = ''; currentHour = $now.Hour; currentRate = $(if ($cur) { $cur.ratePercent } else { $null }); currentProbes = $(if ($cur) { $cur.probes } else { 0 })
        targetHour = $null; targetUtc = $null; targetRate = $null; waitSec = 0 }
    if ($null -eq $cur -or $cur.probes -lt $MinProbes) { $out.reason = 'current-hour-unmeasured'; return [pscustomobject]$out }
    if ($cur.ratePercent -ge $PreferRatePercent) { $out.reason = 'current-rate-ok'; return [pscustomobject]$out }
    $top = [DateTime]::new($now.Year, $now.Month, $now.Day, $now.Hour, 0, 0, [DateTimeKind]::Utc)
    for ($h = 1; $h -le $HorizonHours; $h++) {
        $start = $top.AddHours($h)
        $r = $byHour[$start.Hour]
        if ($null -eq $r -or $r.probes -lt $MinProbes -or $r.ratePercent -lt $PreferRatePercent) { continue }
        if ($null -ne $DeadlineUtc -and $start -ge ([DateTime]$DeadlineUtc).ToUniversalTime()) { $out.reason = 'window-after-deadline'; $out.targetHour = $start.Hour; $out.targetUtc = $start.ToString('o'); $out.targetRate = $r.ratePercent; return [pscustomobject]$out }
        $out.action = 'WAIT'; $out.reason = 'later-window-better'; $out.targetHour = $start.Hour; $out.targetUtc = $start.ToString('o'); $out.targetRate = $r.ratePercent
        $out.waitSec = [int][Math]::Ceiling(($start - $now).TotalSeconds)
        return [pscustomobject]$out
    }
    $out.reason = 'no-window-in-horizon'
    [pscustomobject]$out
}

# SUPPLEMENTARY LEGS (VENUE-UM-SUPPLEMENTARY-WHEN-BACHELOR-HELD-1). A Bachelor chain may offer the same leg on ultra-magnus as a SUPPLEMENTARY run (Invoke-VenueChain.ps1).
# These helpers only READ (the spec, the venue's claim and line, the venue's staged-build cache) or run one bounded child; none of them claims, stages, builds or submits.

function Get-VenueSupplementarySpecSkip {
    <#
    .SYNOPSIS
    $null when the leg spec carries a criteria.supplementary block for the backend (an empty list counts: the leg is informational there), else the typed skip reason:
    SPEC_UNREADABLE | BACKEND_NOT_IN_SPEC | NO_SUPPLEMENTARY_CRITERIA. -Backend '' means the spec's first backend, as Invoke-VenueLeg does.
    #>
    param([Parameter(Mandatory)][string]$SpecPath, [string]$Backend = '', [AllowNull()][string]$SpecText = $null)
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A5): -SpecText is the text the caller planned the leg from (the bytes its child is bound to); given, the file is never read again
    $spec = $null
    try { $spec = $(if ($PSBoundParameters.ContainsKey('SpecText')) { [string]$SpecText } else { [IO.File]::ReadAllText($SpecPath) }) | ConvertFrom-Json -ErrorAction Stop } catch { return 'SPEC_UNREADABLE' }
    $backends = @($spec.backends | Where-Object { $_ })
    $b = $(if ($Backend) { $Backend } elseif ($backends.Count -gt 0) { [string]$backends[0] } else { '' })
    if ($backends.Count -gt 0 -and $backends -cnotcontains $b) { return 'BACKEND_NOT_IN_SPEC' }
    $block = $null
    if ($null -ne $spec.criteria -and $null -ne $spec.criteria.supplementary -and $b) { $block = $spec.criteria.supplementary.PSObject.Properties[$b] }
    if ($null -eq $block) { return 'NO_SUPPLEMENTARY_CRITERIA' }
    $null
}

function Get-VenueSupplementaryIdle {
    <#
    .SYNOPSIS
    Is the venue idle for a supplementary leg? Read-only, from the venue's own claim and line (never a process scan): idle when its claim is FREE or STALE and no LIVE ticket
    queues. .holder names the live claim or the queue when it is not. -OwnNonce: the caller already holds the claim with that nonce (it does not count as held), so the
    answer is "still no live ticket" -- the revalidation a supplementary claim makes BEFORE any work (Dot 180e287f: a waiter may queue between the first check and the claim).
    #>
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', [string]$OwnNonce = '')
    $s = Get-VenueClaimStatus -Venue $Venue -ClaimDir $ClaimDir
    $live = @($s.tickets | Where-Object { $_.state -cne 'STALE' })
    $held = ($s.claim.state -cin @('LIVE', 'BUSY')) -and -not ($OwnNonce -and $s.claim.claim -and [string]$s.claim.claim.nonce -ceq $OwnNonce)
    $holder = $(if ($s.claim.claim) { "pid=$($s.claim.claim.ownerPid) runDir=$($s.claim.claim.runDir)" } else { "claimState=$($s.claim.state)" })
    [pscustomobject]@{ idle = (-not $held -and $live.Count -eq 0); claimState = [string]$s.claim.state; liveTickets = $live.Count; holder = $holder }
}

# r11 (Grok G17 on #814): the predicate's module path, a string only (no I/O at import). The file itself is read by Get-VenueClaimShapeSource on every call.
$script:VenueClaimShapeModulePath = Join-Path $PSScriptRoot '..\bachelor\AttrCudaArtifacts.psm1'
function Get-VenueClaimShapeSource {
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3 (adversary A1 on ce5a0380): the verbatim text of Get-AttrCudaBuildManifestClaimSha256, extracted from AttrCudaArtifacts.psm1 by
    # the same contract Get-AttrCudaEmbeddedFunctionSource embeds it into the leg and stage jobs with ("function <Name> {" ... "}" at column 0). Read as text, never imported:
    # this module imports nothing from the bachelor tree. A missing function is an error, never a silently different predicate.
    # r11 (Grok G17 on #814): read on EVERY call, never cached. Get-VenueStagedBuildManifest runs this very function INSIDE its bounded read (its text is embedded in
    # the worker's script), so the read is always inside -CallCapSec (r10's A1 on a4b659de) and a failed read (a scanner holding the file, a share blip) clears itself on
    # the next call. r10 read it once at import and kept a failure for the module's life.
    param([string]$Path = $script:VenueClaimShapeModulePath)
    # r5 (CI run 43580040634): a module that will not read is a typed refusal naming the file, never a bare ReadAllText exception
    $src = try { [IO.File]::ReadAllText($Path) } catch { throw "VENUE_CLAIM_PREDICATE_UNREADABLE the claim-shape predicate's module $Path could not be read: $($_.Exception.Message -replace '\s+', ' ')" }
    $mm = [regex]::Match($src, '(?ms)^function\s+Get-AttrCudaBuildManifestClaimSha256\s*\{.*?^\}')
    if (-not $mm.Success) { throw 'VENUE_CLAIM_PREDICATE_MISSING AttrCudaArtifacts.psm1 defines no extractable Get-AttrCudaBuildManifestClaimSha256' }
    $mm.Value
}

function Get-VenueStagedBuildManifest {
    <#
    .SYNOPSIS
    The sha256 of the build manifest already staged on a venue (<AgentShare>\cache\playback-attr-3-cuda-<sha12>-build.json, the file Invoke-VenueLeg hashes), read
    on a worker thread and given up after -TimeoutSec (a UNC path of a host that is down can block a Test-Path for minutes). Never stages anything.
    r5 (adversary A2): the same read also reports what the leg job's own validator (Assert-AttrCudaBuildManifest) needs INSIDE the file: it parses, it declares
    -SourceCommit, its dllPairManifestSha256 is 64 hex and its pendingSymbolPresence is a boolean. contentProblem says which fails ('' = none; $null = not checked,
    which is what an offline -ProbeScript that returns only a hash gets).
    .OUTPUTS
    [pscustomobject]@{ state (STAGED | NOT_STAGED | UNREACHABLE); sha256; path; error; contentProblem }
    #>
    param([Parameter(Mandatory)][string]$AgentShare, [Parameter(Mandatory)][ValidatePattern('^[0-9a-f]{40}\z')][string]$SourceCommit, [ValidateRange(1.0, 600.0)][double]$TimeoutSec = 30, [scriptblock]$ProbeScript = $null,
        [switch]$VerifyArtifacts, [ValidateRange(0, 600)][int]$ArtifactTimeoutSec = 0, [scriptblock]$ArtifactProbeScript = $null, [ValidateRange(1.0, 600.0)][double]$ArtifactMinSec = 1,
        # Test-only (VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r2): the default manifest read first blocks its worker this long, as a read stuck on a dead SMB host does
        # (Thread.Sleep: a stop request cannot interrupt it). test_venue_stage_nightly.py uses it; production passes none.
        [ValidateRange(0, 600000)][int]$TestReadDelayMs = 0,
        # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r6 (Grok G6/G7 on #814): the whole call (manifest read plus artifact hash) ends inside -CallCapSec seconds of its start
        # (0 = no such bound): the manifest read gets min(-TimeoutSec, -CallCapSec) (fix iteration, adversary A2 on 424df284), and the hash gets min(-ArtifactTimeoutSec,
        # what is left of -CallCapSec), none under -ArtifactMinSec (UNREACHABLE).
        # The stage nightly passes what is left of its -MaxTotalSec, so a 300 s hash never runs past the call's own cap.
        [ValidateRange(0.0, 86400.0)][double]$CallCapSec = 0,
        # Test-only (r6): the default artifact hash first blocks its worker this long, as a slow SMB hash of a large cached package does. Production passes none.
        [ValidateRange(0, 600000)][int]$TestArtifactDelayMs = 0,
        # Test-only (r10, adversary A3 on e9e6c210): the call's own thread waits this long before the manifest read, as time spent preparing it does. Production passes none.
        [ValidateRange(0, 600000)][int]$TestPreReadDelayMs = 0,
        # Test-only (r11, adversary A1 on 7754d16e): the call's own thread waits this long after the hash's budget is taken and before the hash starts, as a caller
        # descheduled there is. Production passes none.
        [ValidateRange(0, 600000)][int]$TestPreHashDelayMs = 0,
        # r12 (adversary A1 on 7754d16e, sibling Invoke-VenueStageNightly.ps1:287/:300): the caller's own deadline as an instant. -CallCapSec becomes at most what is left
        # of it when this call's clock starts, so a delay between the caller's sample and this call never moves the call's end later. $null = none.
        [Nullable[DateTime]]$CallDeadlineUtc = $null,
        # r22 (sol r21 blocker = adversary pass-23 A1 on a8e76648): a caller whose budget is MONOTONIC (the lease batch's guard budget, a Stopwatch) hands it over as that Stopwatch and its
        # end on it, never as a UTC instant: turning the remainder into an instant and back with a second UtcNow read let a forward wall-clock step (NTP, a VM resume) between the two
        # reads read as the budget spent. -CallCapSec becomes at most what is left of (-CallBudgetEndSec - -CallBudgetClock.Elapsed) when this call's clock starts, so a delay
        # between the caller's sample and this call still never moves the end later, and no wall-clock read sits between the two monotonic clocks. $null / 0 = none.
        [Diagnostics.Stopwatch]$CallBudgetClock = $null, [double]$CallBudgetEndSec = 0,
        # VENUE-PLAN-CHECK-HASH-TIMEOUT-1: a per-file progress deadline for the artifact hash (0 = none). A file whose reads stop answering for this long ends the hash
        # UNREACHABLE with artifactStall = '<label> <file name>', instead of the whole -ArtifactTimeoutSec being spent on it; a file that keeps moving is never cut by it.
        # r8 (hub ruling 2026-12-05T03:50Z, fallback (a)): with it the hash runs in a CHILD PROCESS (Invoke-VenueArtifactHashChild) that the waiter kills at its deadline.
        [ValidateRange(0.0, 600.0)][double]$ArtifactStallSec = 0)
    # -ArtifactTimeoutSec 0 (the default): the artifact hash gets what is left of -TimeoutSec after the manifest read (under -ArtifactMinSec left, no hash: UNREACHABLE), so the whole call stays inside -TimeoutSec, as
    # every caller that passes 30 relies on. A caller that can afford more (the pre-claim plan preflight) or must afford less (the post-claim guard) says so.
    # r7 (sol r6 B1): -TimeoutSec and what is left of it are seconds with their fraction, never floored: the lease batch guard hands over a 2.8 s remainder as 2.8.
    # r28 (sol r27 blocker VENUE-STAGE-NONFINITE-ENDPOINT-ERASES-CAP-1, catalogue B-03): a -CallBudgetEndSec that is not a finite number (NaN, +Inf, -Inf) is REFUSED, typed,
    # before the call's clock starts and before any read. NaN passed through [Math]::Max/[Math]::Min and replaced a finite -CallCapSec (or, on a PowerShell that let the
    # assignment through, erased it: the read ran to -TimeoutSec). A non-finite endpoint never widens, and never silently narrows, the call's bound. -TimeoutSec and
    # -CallCapSec need no such check: their [ValidateRange] already refuses NaN and +/-Inf at binding.
    if (-not [double]::IsFinite($CallBudgetEndSec)) { throw "VENUE_BUDGET_ENDPOINT_NONFINITE -CallBudgetEndSec is $($CallBudgetEndSec.ToString([Globalization.CultureInfo]::InvariantCulture)); a budget endpoint that is not a finite number is refused, never read as a bound wider than -CallCapSec or -TimeoutSec" }
    $callClock = [Diagnostics.Stopwatch]::StartNew()
    if ($script:VenueTestPostClockStartDelayMs -gt 0) { $stallMs = $script:VenueTestPostClockStartDelayMs; $script:VenueTestPostClockStartDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
    if ($null -ne $CallBudgetClock -or $null -ne $CallDeadlineUtc) {
        # r12: the caller's end as what is left of it when this call's clock starts (a deadline or budget already past is a cap of 0.001 s: UNREACHABLE below, never "no cap")
        # (PowerShell hands a [Nullable[DateTime]] parameter over as the DateTime itself: no .Value)
        # r22 (sol r21 blocker): -CallBudgetClock/-CallBudgetEndSec is the caller's own monotonic budget (a Stopwatch and its end on it): no wall clock is read for it at all.
        # r22 fix iteration 1 (adversary pass-24 A1 on e3e61e8e, sibling of r12's own sample): the left-over is taken on the CALLER's clock, so it is a remainder AT THE SAMPLE, and the cap is
        # held against this call's clock, which has run since its start: the cap is that remainder plus what this clock read at the same instant. The two reads are two instants, so they
        # are BRACKETED: this clock, the caller's, this clock again. A caller descheduled before the first read is charged once (it is in both); a stall INSIDE the bracket (over
        # 50 ms between its two reads of this clock) is a sample of no instant, so the bracket is taken again (up to 5 times; the last keeps the first read, which only shortens).
        $sampleTry = 0
        do {
            $sampleTry++
            $sampleElapsed = $callClock.Elapsed.TotalSeconds
            if ($script:VenueTestDeadlineSampleDelayMs -gt 0) { $stallMs = $script:VenueTestDeadlineSampleDelayMs; $script:VenueTestDeadlineSampleDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
            $bdLeft = $(if ($null -ne $CallBudgetClock) { $CallBudgetEndSec - $CallBudgetClock.Elapsed.TotalSeconds } else { $null })
            $dlLeft = $(if ($null -ne $CallDeadlineUtc) { (([DateTime]$CallDeadlineUtc).ToUniversalTime() - [DateTime]::UtcNow.AddSeconds($script:VenueTestUtcStepSec)).TotalSeconds } else { $null })
        } while (($callClock.Elapsed.TotalSeconds - $sampleElapsed) -gt 0.05 -and $sampleTry -lt 5)
        if ($null -ne $bdLeft) {
            $bdCap = [Math]::Min(86400.0, [Math]::Max(0.001, $bdLeft + $sampleElapsed))
            $CallCapSec = $(if ($CallCapSec -gt 0) { [Math]::Min($CallCapSec, $bdCap) } else { $bdCap })
        }
        if ($null -ne $dlLeft) {
            $dlCap = [Math]::Min(86400.0, [Math]::Max(0.001, $dlLeft + $sampleElapsed))
            $CallCapSec = $(if ($CallCapSec -gt 0) { [Math]::Min($CallCapSec, $dlCap) } else { $dlCap })
        }
    }
    $path = $AgentShare.TrimEnd('\') + '\cache\playback-attr-3-cuda-' + $SourceCommit.Substring(0, 12) + '-build.json'
    # -ProbeScript is the offline test seam for a read that never answers; production passes none.
    $read = $(if ($null -ne $ProbeScript) { $ProbeScript } else {
            {
                param($p)
                # r13 (Dot A1''): a read that fails (a manifest a writer holds open, a share error) ends the read, so it is UNREACHABLE with its own error. Under the runspace's default
                # Continue, a failed byte read went on with no bytes and the read reported NOT_STAGED, a manifest it never looked at.
                $ErrorActionPreference = 'Stop'
                if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { return '' }
                # ONE read: the digest and the facts below come from the same bytes (a file replaced between two reads would pair one version's hash with another's content)
                $bytes = [IO.File]::ReadAllBytes($p)
                $sha = [Security.Cryptography.SHA256]::Create()
                try { ([BitConverter]::ToString($sha.ComputeHash($bytes)) -replace '-', '').ToLowerInvariant() } finally { $sha.Dispose() }
                # r6 (adversary A1): decoded exactly as Assert-AttrCudaBuildManifest's own file read does (UTF-8 default, ONE BOM consumed, UTF-16/32 by BOM), from the bytes already hashed
                $m = try { [IO.StreamReader]::new([IO.MemoryStream]::new($bytes), [Text.Encoding]::UTF8, $true).ReadToEnd() | ConvertFrom-Json } catch { $null }
                if ($null -eq $m) { 'UNPARSEABLE'; return }
                $c = $m.PSObject.Properties['sourceCommit']; 'C:' + $(if ($null -eq $c) { '' } else { [string]$c.Value })
                $d = $m.PSObject.Properties['dllPairManifestSha256']; 'D:' + $(if ($null -eq $d) { '' } else { ([string]$d.Value).ToLowerInvariant() })
                $s = $m.PSObject.Properties['pendingSymbolPresence']; 'S:' + $(if ($null -ne $s -and $s.Value -is [bool]) { 'bool' } else { 'bad' })
                # r13 (adversary r13 A1): and the three artifact digests the job hashes the cached artifacts against (playback-attr-3-cuda-job.ps1 $manifestChecks): a string of
                # 64 hex, the only value Get-Sha's digest can ever equal; a blank one makes the job throw, a non-string one throws in ToUpperInvariant.
                # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3 (adversary A1 on ce5a0380): each claim is read by Get-AttrCudaBuildManifestClaimSha256, the ONE claim-shape predicate
                # (tools/profiling/bachelor/AttrCudaArtifacts.psm1). Its TEXT is defined in this read's runspace below, the same text the leg job, the reference-frame runner and the
                # stage job's generator, binding and host guard embed, so every one of them accepts exactly the same claims. ('' = not of the accepted shape.)
                # This read is the ONE share-side soundness predicate: the nightly's reuse decision and the lease batch's plan and post-claim guards all take it.
                foreach ($k in 'packageZip', 'exe', 'dll') {
                    $v = Get-AttrCudaBuildManifestClaimSha256 $m $k
                    'A:' + $k + '=' + $(if ($v -cmatch '^[0-9a-f]{64}\z') { 'ok' } else { 'bad' })
                    # LEASE-BATCH-PLAN-ARTIFACT-PREFLIGHT-1: the digest itself, for -VerifyArtifacts (the same bytes as the facts above)
                    if ($v -cmatch '^[0-9a-f]{64}\z') { 'H:' + $k + '=' + $v }
                }
            } })
    # r3: the default read runs with the claim-shape predicate defined (the read's own scriptblock is invoked inside, so it sees the function)
    # r12 (Grok G17 on #814): the predicate's module is read INSIDE this bounded read, on every call: Get-VenueClaimShapeSource's own text is defined in the worker and
    # run there, so the cap bounds that read too (r10's A1 on a4b659de) and a failed read (a scanner holding the file) clears on the next call. Its typed refusal comes
    # back as one VENUE_PREDICATE_REFUSED: line and is rethrown here, as the caller-side read threw it.
    $predicatePath = [string]$script:VenueClaimShapeModulePath
    $readText = $(if ($null -eq $ProbeScript) {
            "param(`$p)`nfunction Get-VenueClaimShapeSource {" + ${function:Get-VenueClaimShapeSource}.ToString() + "}`n" +
            "try { . ([scriptblock]::Create((Get-VenueClaimShapeSource -Path '" + ($predicatePath -replace "'", "''") + "'))) } catch { 'VENUE_PREDICATE_REFUSED:' + `$_.Exception.Message; return }`n" +
            $(if ($TestReadDelayMs -gt 0) { "[Threading.Thread]::Sleep($TestReadDelayMs)`n" } else { '' }) + "& {" + $read.ToString() + "`n} `$p"
        } else { $read.ToString() })
    # r6 fix iteration (adversary A2 on 424df284): -CallCapSec bounds the WHOLE call, the manifest read too (it bounded only the hash, so a read stuck past the cap
    # answered NOT_STAGED after it). Under 1 s of it (the least a read can be given) there is no read: UNREACHABLE.
    if ($TestPreReadDelayMs -gt 0) { [Threading.Thread]::Sleep($TestPreReadDelayMs) }
    # r12 (adversary A1 on 7754d16e, sibling :695): the read's end is fixed ONCE on the call clock, when its budget is taken, and the bounded wait ends at it (-Clock/-EndSec):
    # a remainder handed over as a number was counted again from the wait's own later start
    $readStartSec = $callClock.Elapsed.TotalSeconds
    # r10 (adversary A3 on e9e6c210): the end of the call's bound on its own clock (-TimeoutSec, or -CallCapSec when sooner), what an unbounded hash is given what is left of.
    # $readSec is a remainder already (the cap less the time before the read), so the hash's remainder taken from it counted that time twice.
    $boundEndSec = $(if ($CallCapSec -gt 0) { [Math]::Min($TimeoutSec, $CallCapSec) } else { $TimeoutSec })
    if ($CallCapSec -gt 0) {
        $capLeft = $CallCapSec - $readStartSec
        # r14 fix iteration 1 (adversary A1 on f7408e9f, sibling :723): the floor is $script:VenueMinReadSec (0.5 s), never 1: -TimeoutSec / -CallCapSec 1 (the least
        # they accept) less ANY preparation time was under 1 s, so the minimum bound could never read at all
        if ($capLeft -lt $script:VenueMinReadSec) { return [pscustomobject]@{ state = 'UNREACHABLE'; sha256 = $null; path = $path; error = "the staged manifest could not be read: no time is left of -CallCapSec $([Math]::Round($CallCapSec, 2))$(if ($null -ne $CallDeadlineUtc) { ' (-CallDeadlineUtc ' + ([DateTime]$CallDeadlineUtc).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ss.fffZ', [Globalization.CultureInfo]::InvariantCulture) + ')' })$(if ($null -ne $CallBudgetClock) { ' (-CallBudgetEndSec ' + [Math]::Round($CallBudgetEndSec, 2).ToString([Globalization.CultureInfo]::InvariantCulture) + ' on the caller''s clock)' }) ($([Math]::Floor([Math]::Max(0.0, $capLeft) * 100.0) / 100.0) s left, under $script:VenueMinReadSec)"; contentProblem = $null } }
    }
    # r13 (adversary A1 on 5fe750fa, siblings Invoke-VenueChain.ps1:354 / Invoke-VenueLeaseBatch.ps1:1250): the read ends at the BOUND's end on the call clock
    # ($boundEndSec: -TimeoutSec, or -CallCapSec when sooner), the end the hash below is measured against. r12 ended it at $readStartSec + -TimeoutSec, so time
    # spent before the read (preparing it, a descheduled caller) ran the call past -TimeoutSec: -TimeoutSec 1 after 1.5 s answered NOT_STAGED at ~2.2 s.
    # Under 1 s of it left (the least a read can be given) there is no read: UNREACHABLE.
    $readSec = $boundEndSec - $readStartSec
    if ($readSec -lt $script:VenueMinReadSec) { return [pscustomobject]@{ state = 'UNREACHABLE'; sha256 = $null; path = $path; error = "the staged manifest could not be read: no time is left of -TimeoutSec $([Math]::Round($TimeoutSec, 2)) ($([Math]::Floor([Math]::Max(0.0, $readSec) * 100.0) / 100.0) s left, under $script:VenueMinReadSec)"; contentProblem = $null } }
    # r14 (Grok G21 on #814): the read is handed the caller's REAL bound (-TimeoutSec) and -EndSec does the clamping, so a cut-short wait names the bound the
    # operator set ("cut the 2 s bound short"), never the remainder $readSec, which the wait's own later sample is always a little under (the clause fired on every timeout)
    # r16 (Grok G22 on #814): the read's end is the bound's OWN end unless -CallCapSec lowered it under -TimeoutSec; only then did something cut the bound short
    # (-EndIsBoundEnd off), so a plain timeout carries no clause
    $readCapped = ($CallCapSec -gt 0 -and $CallCapSec -lt $TimeoutSec)
    $r = Invoke-VenueBoundedRead -ScriptText $readText -Argument $path -TimeoutSec $TimeoutSec -Clock $callClock -EndSec $boundEndSec -EndIsBoundEnd:(-not $readCapped)
    if (-not $r.answered) { return [pscustomobject]@{ state = 'UNREACHABLE'; sha256 = $null; path = $path; error = $r.error; contentProblem = $null } }
    if ($null -eq $ProbeScript -and $r.value.Count -gt 0 -and ([string]$r.value[0]).StartsWith('VENUE_PREDICATE_REFUSED:', [StringComparison]::Ordinal)) { throw ([string]$r.value[0]).Substring('VENUE_PREDICATE_REFUSED:'.Length) }
    $sha = $(if ($r.value.Count -gt 0) { [string]$r.value[0] } else { '' })
    if ($sha -cmatch '^[0-9a-f]{64}$') {
        $problem = $null
        if ($r.value.Count -gt 1) {
            $facts = @($r.value | Select-Object -Skip 1 | ForEach-Object { [string]$_ })
            $commit = @($facts | Where-Object { $_.StartsWith('C:') }) | Select-Object -First 1
            $dll = @($facts | Where-Object { $_.StartsWith('D:') }) | Select-Object -First 1
            $sym = @($facts | Where-Object { $_.StartsWith('S:') }) | Select-Object -First 1
            $problem = $(if ($facts -contains 'UNPARSEABLE') { 'ATTRCUDA_BUILD_MANIFEST_UNPARSEABLE the staged manifest is not JSON' }
                elseif (-not [string]::Equals($commit.Substring(2), $SourceCommit, [StringComparison]::OrdinalIgnoreCase)) { "ATTRCUDA_BUILD_MANIFEST_COMMIT_MISMATCH the staged manifest declares '$($commit.Substring(2))', expected '$SourceCommit'" }
                elseif ($dll.Substring(2) -notmatch '^[0-9a-f]{64}$') { "ATTRCUDA_BUILD_MANIFEST_DLLPAIR_UNBOUND the staged manifest carries no well-formed dllPairManifestSha256 (got '$($dll.Substring(2))')" }
                elseif ($sym -ne 'S:bool') { 'ATTRCUDA_BUILD_MANIFEST_SYMBOL_PRESENCE_INVALID the staged manifest pendingSymbolPresence is not a boolean' }
                elseif ($badArt = @('packageZip', 'exe', 'dll' | Where-Object { $facts -cnotcontains "A:$_=ok" })) { "ATTRCUDA_BUILD_MANIFEST_ARTIFACT_SHA_MISSING the staged manifest carries no 64-hex sha256 for $($badArt -join ', ') (the leg job hashes the cached artifact against it)" }
                else { '' })
        }
        # LEASE-BATCH-PLAN-ARTIFACT-PREFLIGHT-1 (Dot 6440180395): a manifest whose digests are well-formed is not yet a build the leg job can run -- it hashes the CACHED exe, dll and
        # package zip against them (playback-attr-3-cuda-job.ps1 $manifestChecks) and throws after the lease opened when one is absent or differs. With -VerifyArtifacts the same
        # hash is taken here, once the manifest content is sound: artifactProblem is '' (all three match), BUILD_ARTIFACT_MISSING or BUILD_ARTIFACT_MISMATCH (first word = the typed
        # code), or $null (not asked, or the digests were not read). An artifact read that does not answer is UNREACHABLE, as a manifest read that does not answer is.
        $artifactProblem = $null
        # r3 pass 6 (adversary-739331e3.json A2): a typed refusal kept on a stall still names the file that stalled
        $typedStall = $null
        if ($VerifyArtifacts -and $problem -ceq '') {
            $names = Get-VenueStagedArtifactNames -SourceCommit $SourceCommit
            $cacheDir = $AgentShare.TrimEnd('\') + '\cache'
            $items = @(foreach ($k in 'packageZip', 'exe', 'dll') {
                    $h = @($r.value | Select-Object -Skip 1 | ForEach-Object { [string]$_ } | Where-Object { $_.StartsWith("H:$k=") }) | Select-Object -First 1
                    @{ label = $k; name = $names[$k]; path = ($cacheDir + '\' + $names[$k]); sha = $h.Substring(("H:$k=").Length) }
                })
            $probe = $(if ($null -ne $ArtifactProbeScript) { $ArtifactProbeScript } else {
                    {
                        param($items)
                        # a read that fails ends the read (UNREACHABLE), never "absent": an unreadable file is not a missing one
                        $ErrorActionPreference = 'Stop'
                        foreach ($i in $items) {
                            # r7 adversary A2: -ArtifactMinSec is the least EACH file's read may start with, not only the first: a slow packageZip left the exe and the dll under it
                            if ($null -ne $i.clock -and ($i.endSec - $i.clock.Elapsed.TotalSeconds) -lt $i.minSec) { 'NOTIME:' + $i.label + ':' + $i.name; break }
                            if (-not (Test-Path -LiteralPath $i.path -PathType Leaf)) { 'MISSING:' + $i.label + ':' + $i.name; continue }
                            # r8b adversary A1: the existence check can take the time too, so the minimum is checked again before the open and the hash start
                            if ($null -ne $i.clock -and ($i.endSec - $i.clock.Elapsed.TotalSeconds) -lt $i.minSec) { 'NOTIME:' + $i.label + ':' + $i.name; break }
                            # r8b adversary A1: FileShare.Read, as the leg job hashes it (AttrCudaArtifacts.psm1 Get-Sha): a writer holding the file open fails this read as it would fail the leg
                            $fs = [IO.File]::Open($i.path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
                            try {
                                $sha = [Security.Cryptography.SHA256]::Create()
                                # VENUE-PLAN-CHECK-HASH-TIMEOUT-1 r8 fix 1 (adversary-3652b5a4.json A5): streamed in 1 MiB reads, as the plan check's child hashes it (ComputeHash read the
                                # stream 4 KiB at a time: one SMB round trip per 4 KiB), so the post-claim guard's hash costs what the preflight's did and its 330 s share covers it
                                try {
                                    $buf = [byte[]]::new(1048576)
                                    # r10 adversary A1: the open can take the time too (an SMB open), so the minimum is checked once more with the file open, before the hash starts
                                    # r13 (adversary-2a5e10d2.json A6): as the LAST statement before the first read (after the hasher and the 1 MiB buffer exist), as the child's
                                    # first-read check is, so the hash setup cannot spend the floor between the check and the read
                                    if ($null -ne $i.clock -and ($i.endSec - $i.clock.Elapsed.TotalSeconds) -lt $i.minSec) { 'NOTIME:' + $i.label + ':' + $i.name; break }
                                    while (($n = $fs.Read($buf, 0, $buf.Length)) -gt 0) { [void]$sha.TransformBlock($buf, 0, $n, $null, 0) }
                                    [void]$sha.TransformFinalBlock($buf, 0, 0)
                                    $got = ([BitConverter]::ToString($sha.Hash) -replace '-', '').ToLowerInvariant()
                                } finally { $sha.Dispose() }
                            } finally { $fs.Dispose() }
                            if ($got -cne $i.sha) { 'MISMATCH:' + $i.label + ':' + $i.name + ':' + $got }
                        }
                    } })
            # adversary r2 A2: with no explicit bound the hash gets what is LEFT of -TimeoutSec, and none when less than -ArtifactMinSec is left (a 1 s floor would run the call past its own bound)
            # r12 (adversary A1 on 7754d16e, siblings :754/:762/:769/:776): the hash's END is fixed once, here, on the call clock -- explicit: min(now + -ArtifactTimeoutSec,
            # -CallCapSec); implicit: the bound's end -- and everything after is measured against it. r6-r11 took a remainder here and re-anchored it at the hash start
            # (hashEnd = elapsed + remainder), so a caller descheduled in between moved the end past the cap.
            $hashStartSec = $callClock.Elapsed.TotalSeconds
            $hashEndSec = $boundEndSec
            # r16 (Grok G22 on #814): did -CallCapSec lower the hash's end? Implicit budget: exactly when it lowered the bound's end; explicit: set below
            $hashCapped = $readCapped
            $artSec = $ArtifactTimeoutSec
            if ($artSec -gt 0) { $hashEndSec = $hashStartSec + $artSec; $hashCapped = $false }
            if ($artSec -gt 0 -and $CallCapSec -gt 0) {
                # r6 (Grok G6/G7 on #814): an explicit hash budget never runs the call past -CallCapSec; under -ArtifactMinSec left of it, no hash (UNREACHABLE)
                $capLeft = $CallCapSec - $hashStartSec
                if ($capLeft -lt $ArtifactMinSec) { return [pscustomobject]@{ state = 'UNREACHABLE'; sha256 = $null; path = $path; error = "the cached artifacts could not be hashed: no time is left of -CallCapSec $([Math]::Round($CallCapSec, 2)) after the manifest read ($([Math]::Floor([Math]::Max(0.0, $capLeft) * 100.0) / 100.0) s left, under $ArtifactMinSec)"; contentProblem = $null; artifactProblem = $null; artifactsUnhashed = $true } }
                if ($CallCapSec -lt $hashEndSec) { $hashEndSec = $CallCapSec; $hashCapped = $true }
            }
            if ($artSec -le 0) {
                # r7 (sol r6 B1): the exact remainder, not its whole seconds (2.7 s left was floored to 1, under the guard's 2 s minimum, and a healthy hash never started)
                # r6 fix iteration (A2): what is left of the manifest read's own bound, which -CallCapSec already shortened
                # r10 (adversary A3 on e9e6c210): from the bound's end on the call clock, never from $readSec (the time before the read was subtracted twice)
                $left = $boundEndSec - $hashStartSec
                # r10 (adversary pass 2 A3): the time left is printed rounded DOWN to hundredths -- Round(1.999, 2) printed "2 s left, under 2"
                # r5 (adversary r5 A2): -ArtifactMinSec is the least a hash may START with; the lease batch guard asks for its own minimum ($script:GuardReadMinSec, the same rule)
                if ($left -lt $ArtifactMinSec) { return [pscustomobject]@{ state = 'UNREACHABLE'; sha256 = $null; path = $path; error = "the cached artifacts could not be hashed: no time is left of -TimeoutSec $([Math]::Round($TimeoutSec, 2)) after the manifest read ($([Math]::Floor([Math]::Max(0.0, $left) * 100.0) / 100.0) s left, under $ArtifactMinSec)"; contentProblem = $null; artifactProblem = $null; artifactsUnhashed = $true } }
            }
            if ($TestPreHashDelayMs -gt 0) { [Threading.Thread]::Sleep($TestPreHashDelayMs) }
            # r12 (A1 on 7754d16e): what is left of that fixed end is taken again right before the launch; under -ArtifactMinSec of it, no hash (UNREACHABLE)
            $left = $hashEndSec - $callClock.Elapsed.TotalSeconds
            if ($left -lt $ArtifactMinSec) { return [pscustomobject]@{ state = 'UNREACHABLE'; sha256 = $null; path = $path; error = "the cached artifacts could not be hashed: no time is left before the hash's end ($([Math]::Round($hashEndSec, 2)) s into the call) to start it ($([Math]::Floor([Math]::Max(0.0, $left) * 100.0) / 100.0) s left, under $ArtifactMinSec)"; contentProblem = $null; artifactProblem = $null; artifactsUnhashed = $true } }
            # r7 adversary A2: the hash's end on the call's own clock, so the worker checks the minimum again before each file (r12: the fixed end, never re-anchored)
            $hashEnd = $hashEndSec
            foreach ($it in $items) { $it.clock = $callClock; $it.endSec = $hashEnd; $it.minSec = $ArtifactMinSec }
            # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r8 (adversary A1 on 0c0eafd7): the default hash reads the manifest itself again LAST, in the same bounded read, against the
            # digest read above: a manifest a stager retired or replaced while its artifacts were hashed is BUILD_ARTIFACT_MISSING / _MISMATCH, never sound on its successor's
            # artifacts. No clock: a few-byte read is never NOTIME. An offline -ArtifactProbeScript still sees the three artifacts only.
            if ($null -eq $ArtifactProbeScript) { $items += @{ label = 'manifest'; name = [IO.Path]::GetFileName($path); path = $path; sha = $sha } }
            $probeText = $(if ($TestArtifactDelayMs -gt 0 -and $null -eq $ArtifactProbeScript) { "param(`$items)`n[Threading.Thread]::Sleep($TestArtifactDelayMs)`n& {" + $probe.ToString() + "`n} `$items" } else { $probe.ToString() })
            # r14 (Grok G21 on #814): the hash is handed its configured budget (-ArtifactTimeoutSec, or -TimeoutSec when it has none) and -EndSec ($hashEnd) clamps it,
            # as the manifest read above: the clause names the budget the operator set, never a remainder of it (the remainder stores into $artSec went with it; the
            # fixed end $hashEndSec, clamped to -CallCapSec above, is the only bound the wait takes)
            # VENUE-PLAN-CHECK-HASH-TIMEOUT-1 r8 (hub ruling 2026-12-05T03:50Z, fallback (a)): with -ArtifactStallSec the default hash runs in a CHILD PROCESS that streams
            # timestamped lines and is killed (whole tree) at the waiter's one deadline (Invoke-VenueArtifactHashChild); no state is shared between threads. Without it, or
            # with an offline -ArtifactProbeScript, the in-process bounded read above, unchanged: one bound over all files.
            $artBudget = $(if ($ArtifactTimeoutSec -gt 0) { [double]$ArtifactTimeoutSec } else { $TimeoutSec })
            $ar = $(if ($ArtifactStallSec -gt 0 -and $null -eq $ArtifactProbeScript) {
                    Invoke-VenueArtifactHashChild -Items $items -Clock $callClock -EndSec $hashEnd -StallSec $ArtifactStallSec -MinSec $ArtifactMinSec -TimeoutSec $artBudget -StartDelayMs $TestArtifactDelayMs
                } else { Invoke-VenueBoundedRead -ScriptText $probeText -Argument $items -TimeoutSec $artBudget -Clock $callClock -EndSec $hashEnd -EndIsBoundEnd:(-not $hashCapped) })
            # r2 (adversary-a9bd88ea.json A5): a stall ends the hash with the typed lines the child sent before it (.partial); an artifact already found absent or different keeps
            # that typed refusal (BUILD_ARTIFACT_MISSING / _MISMATCH, decoded below as an answered hash would be), and artifactStall names the file that stalled. With none, UNREACHABLE.
            $known = @(@($ar.partial) | ForEach-Object { [string]$_ } | Where-Object { $_.StartsWith('MISSING:') -or $_.StartsWith('MISMATCH:') })
            $typedOnStall = (-not $ar.answered -and $ar.stalled -eq $true -and $known.Count -gt 0)
            # r9 fix iteration 1 (adversary-6c7f510e.json A5): the hash child's kill proof travels with the refusal (artifactKillConfirmed / artifactKillProof, and in the text the
            # lease batch prints when the kill is unconfirmed); the in-process read has no child, so both stay $null there
            $killWords = $(if ($ar.killConfirmed -is [bool] -and -not $ar.killConfirmed) { " (the hash child's kill is unconfirmed (killProof=$($ar.killProof)))" } else { '' })
            if (-not $ar.answered -and -not $typedOnStall) { return [pscustomobject]@{ state = 'UNREACHABLE'; sha256 = $null; path = $path; error = "the cached artifacts could not be hashed: $($ar.error)$killWords"; contentProblem = $null; artifactProblem = $null; artifactsUnhashed = $true; artifactStall = $ar.stalledOn; artifactKillConfirmed = $ar.killConfirmed; artifactKillProof = $ar.killProof } }
            if ($typedOnStall -and $ar.stalledOn) { $typedStall = [string]$ar.stalledOn }
            $lines = @($(if ($ar.answered) { $ar.value } else { $known }) | ForEach-Object { [string]$_ })
            $missing = @($lines | Where-Object { $_.StartsWith('MISSING:') } | ForEach-Object { $p = $_.Split(':', 3); "$($p[1]) $($p[2])" })
            $differs = @($lines | Where-Object { $_.StartsWith('MISMATCH:') } | ForEach-Object { $p = $_.Split(':', 4); "$($p[1]) $($p[2]) hashes to $($p[3])" })
            $notime = @($lines | Where-Object { $_.StartsWith('NOTIME:') } | ForEach-Object { $p = $_.Split(':', 3); "$($p[1]) $($p[2])" })
            # a file found absent or different before the time ran out is still that typed problem; with none, a file never started is a hash that did not finish (UNREACHABLE)
            if (-not $missing.Count -and -not $differs.Count -and $notime.Count) { return [pscustomobject]@{ state = 'UNREACHABLE'; sha256 = $null; path = $path; error = "the cached artifacts could not be hashed: no time is left of -TimeoutSec $([Math]::Round($TimeoutSec, 2)) to start hashing $($notime[0]) (under $ArtifactMinSec s left)"; contentProblem = $null; artifactProblem = $null; artifactsUnhashed = $true } }
            # r9 (Grok G11 on #814): the manifest item gone or changed keeps its typed code, but its cause is the manifest, never a missing exe
            $manifestGone = @(@($missing) + @($differs) | Where-Object { $_.StartsWith('manifest ') })
            $artifactProblem = $(if ($manifestGone.Count) { "$(if (@($missing | Where-Object { $_.StartsWith('manifest ') }).Count) { 'BUILD_ARTIFACT_MISSING' } else { 'BUILD_ARTIFACT_MISMATCH' }) the build manifest was retired or replaced while its artifacts were hashed: $($manifestGone -join '; ') in $cacheDir" }
                elseif ($missing.Count) { "BUILD_ARTIFACT_MISSING the cached artifact is absent from $cacheDir`: $($missing -join '; ') (the leg job hashes it against the build manifest and throws after the lease opened)" }
                elseif ($differs.Count) { "BUILD_ARTIFACT_MISMATCH the cached artifact does not hash to the build manifest's digest in ${cacheDir}: $($differs -join '; ') (the leg job throws after the lease opened)" }
                else { '' })
        }
        return [pscustomobject]@{ state = 'STAGED'; sha256 = $sha; path = $path; error = $null; contentProblem = $problem; artifactProblem = $artifactProblem; artifactStall = $typedStall }
    }
    [pscustomobject]@{ state = 'NOT_STAGED'; sha256 = $null; path = $path; error = $null; contentProblem = $null; artifactProblem = $null }
}

function Get-VenueStagedArtifactNames {
    <#
    .SYNOPSIS
    The cached artifact file names for a build, by the formulas Get-AttrCudaArtifactNames (tools/profiling/bachelor/AttrCudaArtifacts.psm1) derives and the leg job reads from the
    agent cache. Kept here as a copy because this module imports nothing from the bachelor tree; test_venue_lease_batch.py pins the two together.
    #>
    param([Parameter(Mandatory)][ValidatePattern('^[0-9a-f]{40}\z')][string]$SourceCommit)
    $s = $SourceCommit.Substring(0, 12)
    @{ exe = "MLVApp-playback-attr-3-cuda-$s.exe"; dll = "igpu_recon_cuda-playback-attr-3-cuda-$s.dll"; packageZip = "MLVApp-playback-attr-3-cuda-$s-pkg.zip" }
}

$script:VenueAbandonedReads = 0
# r14 fix iteration 1 (adversary A1 on f7408e9f): the least time a staged-manifest read may START with. Under 1, so the least bound the call accepts
# (-TimeoutSec 1, -CallCapSec 1) still reads once its preparation took a few ms; the read itself is handed the caller's bound and ends at -EndSec.
$script:VenueMinReadSec = 0.5
# Test-only seams (r12 fix iteration, adversary A1/A2 on 09421b77), set from a test through the module scope; production leaves both 0. The first stalls the
# caller between the two clock samples -CallDeadlineUtc is taken from, the second between a bounded read's launch and its wait (a descheduled caller).
$script:VenueTestDeadlineSampleDelayMs = 0
$script:VenueTestPreWaitDelayMs = 0
# Test-only (r22 fix iteration 1, adversary pass-24 A1 on e3e61e8e): ONE stall right after the call's own clock starts and before the caller's budget or deadline is sampled, as a callee
# descheduled there is. It clears itself once used, and so does -VenueTestDeadlineSampleDelayMs (a deschedule happens once, and the sample is then taken again). Production leaves both 0.
$script:VenueTestPostClockStartDelayMs = 0
# Test-only (r22, sol r21 blocker / adversary pass-23 A1): the wall clock Get-VenueStagedBuildManifest's -CallDeadlineUtc is read against is stepped forward this many seconds, as an
# NTP/VM-resume step between a caller's own wall-clock sample and this call's is. Production leaves it 0. The lease batch no longer hands a monotonic budget over as an instant at
# all (-CallBudgetClock/-CallBudgetEndSec), so a step cannot reach its call; -CallDeadlineUtc stays for the nightly, whose own cap is a UTC deadline end to end.
$script:VenueTestUtcStepSec = 0
# Test-only (VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1): Get-VenueUtcLeftSec reads the wall clock from this scriptblock instead of [DateTime]::UtcNow (a reader that throws or answers anything
# but one DateTime is the case under test: it reads as expired). Production leaves it $null.
$script:VenueTestUtcNowScript = $null
# VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1 (sol r7 A1 on #906): a bounded read handed an absolute UTC end waits in slices of at most this many seconds and re-reads both clocks between
# them, so a wall-clock step inside the wait is seen within one slice (a single WaitOne sized at the start cannot see a step that comes later).
$script:VenueUtcWaitSliceSec = 0.25
# Test-only (VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1, adversary-677afe0a.json A1): ONE stall in Invoke-VenueBoundedRead right after the wait's remainder is sampled and before the wait starts,
# as a caller descheduled there is. It clears itself once used. Production leaves it 0.
$script:VenueTestPostWaitSampleDelayMs = 0
# Test-only (VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-R3-ADV-RESIDUE-1 r2, adversary-7efea617.json A4): Read-VenueFileBytesBounded's worker sleeps this many ms before it reads, as a share that
# answers late does. Production leaves it 0.
$script:VenueTestFileReadDelayMs = 0
# Test-only (VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R4-NARROW-1 r2, adversary-6596e055.json A3): Invoke-VenueBoundedRead sleeps this many ms after it created the worker and gave it its script and
# argument, right before the budget is looked at again and BeginInvoke runs, as a caller descheduled during worker setup does. Production leaves it 0.
$script:VenueTestPreBeginDelayMs = 0
# VENUE-PLAN-CHECK-HASH-TIMEOUT-1 r8: the artifact hash child (Invoke-VenueArtifactHashChild). Its START (the launch to its READY line) may take this many seconds on top of
# -ArtifactStallSec (a pwsh start is not the share's I/O); the hash's end bounds it as it bounds everything else.
$script:VenueArtifactChildStartSec = 30.0
# Test-only seams of the hash child; production leaves every one of them '' / 0:
#   VenueTestArtifactHashChildPath  another child script (a test's fake child: one that never answers, exits non-zero, writes a partial result or forged ticks)
#   VenueTestArtifactChunkDelayMs   the child sleeps this long after each 1 MiB read, as a slow share that keeps answering does
#   VenueTestArtifactOpenLogPath    the child appends '<label>' to this file when it OPENS a file, and '<label>:read' before each read it issues
#   VenueTestPubParkFile / ParkNth / ParkMs / ParkLateMs   the child parks ParkMs + ParkLateMs in its ParkNth check on the file with that label (1 = pre-lookup,
#                                   2 = pre-open, 3+ = pre-read), BEFORE that check's one clock read, as a descheduled child would be
#   VenueTestPostBeginDelayMs       the waiter sleeps right after the launch; VenueTestWaiterJudgeDelayMs once, after a counter read and before its drain;
#   VenueTestPreStopDelayMs         once, after a verdict and before the kill; VenueTestPreSliceDelayMs once, after a wait is sized and before it starts
$script:VenueTestArtifactHashChildPath = ''
$script:VenueTestArtifactChunkDelayMs = 0
$script:VenueTestArtifactOpenLogPath = ''
$script:VenueTestPubParkFile = ''
$script:VenueTestPubParkNth = 1
$script:VenueTestPubParkMs = 0
$script:VenueTestPubParkLateMs = 0
$script:VenueTestPostBeginDelayMs = 0
$script:VenueTestWaiterJudgeDelayMs = 0
$script:VenueTestPreStopDelayMs = 0
$script:VenueTestPreSliceDelayMs = 0
# Test-only (r8 fix 1, adversary-3652b5a4.json A3): once, inside the waiter's first bracket of the end's sample (between its counter read and the clock's read); production 0
$script:VenueTestEndSampleDelayMs = 0
# Test-only (r8 fix 2, adversary-d7dc2649.json A1): once, after an END line and before the wait for the child's exit. Production 0. (r9: the request file and its
# VenueTestRequestRoot seam are gone; the request travels in the child's environment.)
$script:VenueTestPreExitWaitDelayMs = 0
# Test-only (r9, adversary-d0956e70.json A7): when above 0, the remainder (ms) the exit wait after an END line is sized from. Production 0.
$script:VenueTestExitLeftMs = 0
# r12 (sol r11 B3): the most one wait of the hash waiter grants before it re-reads the counter toward its target, so a grant made stale by a pause between its sizing read
# and its dispatch overshoots that target by at most this (ms)
$script:VenueWaitGrantMs = 50
# Test-only (r12, sol r11 B3): once, the waiter's wait named here ('pace', 'settle', 'exit', 'trail', 'kill', 'err') pauses this many ms BETWEEN sizing its grant and
# dispatching it (a deschedule between the two statements). Production '' / 0.
$script:VenueTestPreDispatchTag = ''
$script:VenueTestPreDispatchDelayMs = 0
# Test-only (r12, sol r11 B2 / pass 22 A4): once, inside a drain, after a LINE line is accepted (a drain that takes long, so the sample taken before it is stale when the
# same drain then finds the EOF). Production 0.
$script:VenueTestPostLineDelayMs = 0
# Test-only (r21, sol r20 B2): inside a drain, this many ms after EVERY record is taken (the waiter's cost per queued line, so a pump backlog takes known time to drain).
# Production 0.
$script:VenueTestPerRecordDelayMs = 0
# Test-only (r9 fix iteration 1, adversary-6c7f510e.json A2/A4): the waiter's FIRST drain sees no line even when one is buffered (an async read still pending across a poll),
# and the kill sleeps this many ms before it calls Kill (a kill that returns late). Production $false / 0.
$script:VenueTestDrainBlindOnce = $false
$script:VenueTestKillDelayMs = 0
# Test-only (r9 fix iteration 2, adversary-fe9f87bc.json A6): every drain sees no line until this many ms after the launch (a read completion delayed longer). Production 0.
$script:VenueTestDrainBlindUntilMs = 0
# Test-only (VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R4-NARROW-1 r2, adversary-d10f5241.json A2): Read-VenueFileBytesBounded sleeps this many ms after its read answered and before it judges the answer against
# -EndUtc, as a caller suspended (or a wall clock stepped) inside the read does. Production leaves it 0.
$script:VenueTestPostReadDelayMs = 0
# Test-only (R2-RESIDUE-1 r1, adversary-3be19c39.json A2): Get-VenueLegHostLoad sleeps this many ms after Read-VenueFileBytesBounded handed it its bytes and before it classifies them, as a caller suspended
# between the read's own end check and the classification is. Production leaves it 0.
$script:VenueTestPostBytesDelayMs = 0
$script:VenueTestPostReceiptBytesDelayMs = 0   # the same stall after the RECEIPT read (the export-exemption return acts on that answer)
# Test-only (BACHELOR-QUIET-PRELOAD-UNKNOWN-1 r3): simulated elapsed seconds added before read 1 and between read 1 and read 2 in
# Test-VenueLegSummaryBoundByReceipt so the per-read 1 s floor ($readFloor) can be swept deterministically without real sleeps. Production leaves both 0.0.
$script:VenueTestBindPreRead1ElapsedSec = 0.0
$script:VenueTestBindAfterRead1ElapsedSec = 0.0
# Test-only (R2-NARROW-1 r7, adversary-aab90f89.json A1): Get-VenueLegHostLoad sleeps this many ms after it starts its read stopwatch and before it samples the caller's deadline, as a caller descheduled there is. Production leaves it 0.
$script:VenueTestPreDeadlineSampleDelayMs = 0
# VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R4-NARROW-1 r2 (adversary-6596e055.json A3): the worker of Read-VenueFileBytesBounded. It is handed the ABSOLUTE UTC end of the caller's budget (endUtcTicks, 0 = none) and
# checks it before the existence probe and again before ReadAllBytes, so a read that was started in time still performs no I/O once the end has passed. (No apostrophe in the messages: this is single-quoted text.)
# Test-only (R2-NARROW-1 r2, adversary-baf2e69a.json A1): Read-VenueFileBytesBounded sleeps this many ms right after it samples the caller's stopwatch, as a caller descheduled there is, and with
# -VenueTestCaptureWorkerArg set keeps the argument it handed its worker in -VenueTestLastFileWorkerArg. Production leaves them 0 / $false / $null.
$script:VenueTestReadSampleDelayMs = 0
$script:VenueTestCaptureWorkerArg = $false
$script:VenueTestLastFileWorkerArg = $null
# R2-NARROW-1 r2 (adversary-7c5bfe86.json A4): the worker is handed the caller's STOPWATCH and its end too (clock, clockEndSec), and refuses when EITHER end has passed: a wall clock stepped back after the UTC end
# was projected leaves that end far in the future, while the stopwatch cannot step.
$script:VenueFileReadWorkerText = 'param($a) $ErrorActionPreference = ''Stop''; if ($a.delayMs -gt 0) { [Threading.Thread]::Sleep([int]$a.delayMs) }; if (($a.endUtcTicks -gt 0 -and [DateTime]::UtcNow.Ticks -ge $a.endUtcTicks) -or ($null -ne $a.clock -and $a.clock.Elapsed.TotalSeconds -ge $a.clockEndSec)) { throw ''the call end had passed before the read started; no file was touched'' }; if ($a.missingOk -and -not (Test-Path -LiteralPath $a.path -PathType Leaf)) { return }; if (($a.endUtcTicks -gt 0 -and [DateTime]::UtcNow.Ticks -ge $a.endUtcTicks) -or ($null -ne $a.clock -and $a.clock.Elapsed.TotalSeconds -ge $a.clockEndSec)) { throw ''the call end passed during the existence probe; the file was not read'' }; ,[IO.File]::ReadAllBytes($a.path)'

function Complete-VenueProcess {
    <#
    .SYNOPSIS
    The last call of a script that used Invoke-VenueBoundedRead. An abandoned read is still a live (foreground) thread, and the host waits for it when the script ends, so a read
    stuck on a dead UNC host would hold the process for as long as it lasts. When one was abandoned, flush and exit NOW with -ExitCode (everything was already written); else return.
    #>
    param([Parameter(Mandatory)][int]$ExitCode)
    if ($script:VenueAbandonedReads -gt 0) { [Console]::Out.Flush(); [Console]::Error.Flush(); [Environment]::Exit($ExitCode) }
}

function Get-VenueRollbackKeep {
    <#
    .SYNOPSIS
    VENUE-PLAN-CHECK-HASH-TIMEOUT-1 r21 (sol r20 B1): the ONE cut of a stall's rollback in Invoke-VenueArtifactHashChild, on integers only. -Hist holds the waiter's
    accepted lines after READY, in order: [stamp, kind, payload, received tick or $null (no pump), the instant of the interval the line closed]. The rollback is to the
    interval that began at stamp -Ts; the answer is how many lines, from the first, stay evidence. Module-private (no clock read, no I/O).
    #>
    param($Hist, [long]$Ts, [long]$LaunchTs, [long]$ReadyTs, [bool]$ReadyRcvLate)
    if ($Ts -eq $LaunchTs -and $ReadyRcvLate) { return 0 }
    # r21 (sol r20 B1): the ANCHOR, the line stamped -Ts that opened the rolled-back interval, is evidence whatever its receipt. The child names a stamp in 'HALT late'
    # only after its own post-write stamp found that line delivered in time (its late record is set at the FIRST late delivery, and it writes a later line only after a
    # timely one), and on the unconfirmed path the interval's start is the line the candidate after it confirmed (or one received in time). Either stamp bounds the
    # delivery, so one in time is enough (r17b A1 is the receipt's half of the same rule). The anchor is exempt only when it is ONE line: when READY or a second line
    # carries the same stamp (r17b A7's row), which of them opened the interval is unknown and each is judged by its receipt, as before. Never at the launch (no line).
    $anchor = -1
    if ($Ts -ne $LaunchTs -and $Ts -ne $ReadyTs) {
        for ($i = 0; $i -lt $Hist.Count; $i++) {
            $hs = [long]$Hist[$i][0]
            if ($hs -gt $Ts) { break }
            if ($hs -eq $Ts) { if ($anchor -ge 0) { $anchor = -1; break }; $anchor = $i }
        }
    }
    $keep = 0
    for ($i = 0; $i -lt $Hist.Count; $i++) {
        $h = $Hist[$i]
        if ($i -eq $anchor) { }
        elseif ($null -ne $h[3]) { if ([long]$h[0] -ge $Ts -and [long]$h[3] -gt [long]$h[4]) { break } }
        elseif ([long]$h[0] -gt $Ts) { break }
        $keep = $i + 1
    }
    $keep
}

function Invoke-VenueArtifactHashChild {
    <#
    .SYNOPSIS
    VENUE-PLAN-CHECK-HASH-TIMEOUT-1 r8 (hub ruling 2026-12-05T03:50Z, fallback (a)): the artifact hash with a progress deadline, run in a CHILD PROCESS
    (VenueArtifactHashChild.ps1, beside this module). r2-r7 hashed on a worker thread that shared a progress record with its waiter, and every adversary pass found a new
    interleaving of that shared state. Here nothing is shared: the child's one channel is its stdout, one line per event, '<tick> <KIND> <payload>', where <tick> is the
    child's [Diagnostics.Stopwatch]::GetTimestamp() (the machine-wide QueryPerformanceCounter, the counter this waiter reads too), and THIS waiter is the only judge:
    - every instant is an integer tick of that one counter: the end ($endTs, fixed ONCE before the launch, at or before -EndSec on -Clock), each line's tick and the
      waiter's own reads; the progress deadline is the integer $stallTicks. ONE comparison form decides: an observation O (a line's tick, or a waiter read taken BEFORE a
      drain that then found no new line) expires the interval that began at the last line L when O > L + stallTicks, and expires the end when O > endTs; an expired
      interval is the verdict exactly when its instant L + stallTicks < endTs, otherwise the end is (no float, no subtraction of two samples);
    - lines are judged one at a time, in the order the child wrote them, each BEFORE its content counts: a typed result that came after an expired interval or after the
      end never counts, and no line is skipped (there is no second look that could miss one);
    - a wait only paces the next drain, sized from a fresh read each time; no verdict depends on when a wait returned, so a wait that starts late delays the kill only;
    - progress counts once DELIVERED: an interval in which no line was delivered past its deadline is the stall (the r3 ruling: a pause, of either process, is a stall).
    The child checks -MinSec with ONE counter read, the last thing before each lookup and open, and stops itself (HALT) once its own last line is older than the
    deadline or the end passed; a HALT is judged like any line, by its tick, so it can never contradict the waiter. The launch to the child's READY line is its start,
    bounded by -StallSec + $script:VenueArtifactChildStartSec (and the end); the progress interval starts at READY and names the first file. The child, and every
    process it started, is killed (Process.Kill(entireProcessTree)) before any verdict is returned and again on every exit path (finally).
    .OUTPUTS
    [pscustomobject]@{ answered; value (the typed lines MISSING / MISMATCH / NOTIME, as the in-process probe outputs them); error; stalled; stalledOn ('<label> <name>');
    partial (the typed lines judged before a stall); childPid }
    #>
    param([Parameter(Mandatory)][object[]]$Items, [Parameter(Mandatory)][Diagnostics.Stopwatch]$Clock, [Parameter(Mandatory)][double]$EndSec,
        [Parameter(Mandatory)][ValidateRange(0.0, 600.0)][double]$StallSec, [ValidateRange(0.0, 600.0)][double]$MinSec = 1, [ValidateRange(0.0, 600.0)][double]$TimeoutSec = 300,
        [ValidateRange(0, 600000)][int]$StartDelayMs = 0)
    if (-not [double]::IsFinite($EndSec)) { throw 'VENUE_BOUNDED_READ_USAGE -EndSec is not a finite number; the hash child is never started without one finite end' }
    # r9 (adversary-d0956e70.json A13): a finite end too far to count in counter ticks (one Int64) is refused as usage too, before anything starts
    if ([Math]::Abs($EndSec) -gt 1.0e9) { throw 'VENUE_BOUNDED_READ_USAGE -EndSec is past 1e9 s; its counter ticks would not fit one integer, so the hash child is never started' }
    # r8 fix 1 (adversary-3652b5a4.json A7): every positive -StallSec the caller's -ArtifactStallSec accepts is taken (0.0005 is one counter tick or more), never refused here
    if (-not ($StallSec -gt 0.0)) { throw 'VENUE_BOUNDED_READ_USAGE -StallSec must be more than 0 (the caller runs the in-process hash when it is 0)' }
    $freq = [double][Diagnostics.Stopwatch]::Frequency
    $stallTicks = [long][Math]::Ceiling($StallSec * $freq)
    $minTicks = [long][Math]::Ceiling($MinSec * $freq)
    $startTicks = [long][Math]::Ceiling(($StallSec + [double]$script:VenueArtifactChildStartSec) * $freq)
    $first = [string]$Items[0].label + ' ' + [string]$Items[0].name
    $childPath = $(if ([string]$script:VenueTestArtifactHashChildPath) { [string]$script:VenueTestArtifactHashChildPath } else { Join-Path $PSScriptRoot 'VenueArtifactHashChild.ps1' })
    $exe = Join-Path $PSHOME $(if ($IsWindows -or $env:OS -ceq 'Windows_NT') { 'pwsh.exe' } else { 'pwsh' })
    # r8 fix 1 (adversary-3652b5a4.json A3): the end is -EndSec after -Clock's OWN start tick, so a pause anywhere in this sampling can only make it earlier, never move it: the start
    # tick is read as (a counter read) - (the clock's elapsed ticks, read after it), which is at or before the true start by the width of that bracket, and a bracket wider than
    # 50 ms is read again (up to 5 times; the last read stands, early by at most its own width). r8 (3652b5a4) projected from "now" and a pause between its two reads backdated the end.
    # r9 (adversary-d0956e70.json A6): a pause inside a bracket narrower than 50 ms still moved that start earlier by the pause. The start is now read EXACTLY: a running
    # Stopwatch's raw elapsed ticks are _elapsed + (now - _startTimeStamp) on this same counter, so its start tick is _startTimeStamp - _elapsed, two fields that do not
    # change while it runs (no clock read, so no pause can move it). Only when those fields cannot be read (another runtime) or the clock is stopped does the bracket stand.
    $startTs = $null
    try {
        $bf = [Reflection.BindingFlags]'NonPublic,Instance'
        $fStart = [Diagnostics.Stopwatch].GetField('_startTimeStamp', $bf); $fElapsed = [Diagnostics.Stopwatch].GetField('_elapsed', $bf)
        if ($Clock.IsRunning -and $null -ne $fStart -and $null -ne $fElapsed -and $fStart.FieldType -eq [long] -and $fElapsed.FieldType -eq [long]) {
            $s0 = [long]$fStart.GetValue($Clock)
            if ($script:VenueTestEndSampleDelayMs -gt 0) { $stallMs = $script:VenueTestEndSampleDelayMs; $script:VenueTestEndSampleDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
            $startTs = $s0 - [long]$fElapsed.GetValue($Clock)
        }
    } catch { $startTs = $null }
    if ($null -eq $startTs) {
        for ($try = 1; $try -le 5; $try++) {
            $b1 = [Diagnostics.Stopwatch]::GetTimestamp()
            if ($script:VenueTestEndSampleDelayMs -gt 0) { $stallMs = $script:VenueTestEndSampleDelayMs; $script:VenueTestEndSampleDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
            $el = [long]$Clock.ElapsedTicks
            $b2 = [Diagnostics.Stopwatch]::GetTimestamp()
            $startTs = $b1 - $el
            if (($b2 - $b1) -le [long]($freq * 0.05)) { break }
        }
    }
    $endTs = $startTs + [long][Math]::Floor($EndSec * $freq)
    if ($script:VenueTestPreBeginDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPreBeginDelayMs) }
    # r9 fix iteration 2 (adversary-fe9f87bc.json A1): the launch stamp is taken before the request is built, so the child is handed the waiter's own start bound
    # (startTs + startTicks) and measures its READY's delivery against it, as it measures every later line against the stall bound
    $launchTs = [Diagnostics.Stopwatch]::GetTimestamp()
    $request = [ordered]@{
        items = @(foreach ($i in $Items) { [ordered]@{ label = [string]$i.label; name = [string]$i.name; path = [string]$i.path; sha = [string]$i.sha; floor = ($null -ne $i.clock) } })
        endTs = $endTs; stallTicks = $stallTicks; minTicks = $minTicks; startTs = $launchTs; startTicks = $startTicks; startDelayMs = $StartDelayMs
        chunkDelayMs = [int]$script:VenueTestArtifactChunkDelayMs; openLogPath = [string]$script:VenueTestArtifactOpenLogPath
        parkFile = [string]$script:VenueTestPubParkFile; parkNth = [int]$script:VenueTestPubParkNth; parkMs = [int]$script:VenueTestPubParkMs; parkLateMs = [int]$script:VenueTestPubParkLateMs
    }
    # r8 fix 1 (adversary-3652b5a4.json A6): no path length may push the command line past the Windows limit, so the request never travels as an argument.
    # r9 (adversary-d0956e70.json A3/A4): r8 wrote it to a FILE, whose folder could resolve to a share through a reparse point (a synchronous SMB write and delete outside the
    # bound, A3) and whose delete could fail unseen (A4). It now travels in the child's ENVIRONMENT, process memory handed to CreateProcess: no file, no folder, no delete.
    # One variable holds at most 32 767 characters, so the compact JSON is split into parts of at most 30 000 (never between the two halves of a surrogate pair):
    # MLV_VENUE_HASH_REQ_0 .. _<n-1>, and n in MLV_VENUE_HASH_REQ_PARTS. Any such variable this process inherited is dropped first.
    $reqText = ConvertTo-Json -InputObject $request -Depth 5 -Compress
    # explicit arguments, one per ArgumentList entry (no command string is parsed by a shell): absolute pwsh, absolute child script
    $psi = [Diagnostics.ProcessStartInfo]::new($exe)
    foreach ($a in '-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', $childPath) { $psi.ArgumentList.Add([string]$a) }
    foreach ($k in @($psi.Environment.Keys)) { if ([string]$k -match '^MLV_VENUE_HASH_REQ') { [void]$psi.Environment.Remove($k) } }
    $reqParts = 0; $at = 0
    while ($at -lt $reqText.Length) {
        $len = [Math]::Min(30000, $reqText.Length - $at)
        if ($at + $len -lt $reqText.Length -and [char]::IsHighSurrogate($reqText[$at + $len - 1])) { $len-- }
        $psi.Environment['MLV_VENUE_HASH_REQ_' + $reqParts] = $reqText.Substring($at, $len)
        $reqParts++; $at += $len
    }
    $psi.Environment['MLV_VENUE_HASH_REQ_PARTS'] = [string]$reqParts
    $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $psi.RedirectStandardInput = $true; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
    $psi.StandardOutputEncoding = [Text.UTF8Encoding]::new($false); $psi.StandardErrorEncoding = [Text.UTF8Encoding]::new($false)
    $proc = $null; $childPid = $null; $errTask = $null; $started = $null; $reader = $null
    $v = $null; $detail = ''; $code = $null
    $typed = [Collections.Generic.List[string]]::new()
    $ready = $false; $lastTs = [long]0; $lastFile = $first; $lastBytes = [int64]0
    # r9 fix iteration 2 (adversary-fe9f87bc.json A2): every accepted line after READY, in order ([tick, kind, payload]), so a verified late delivery can roll back
    # everything stamped after the interval it names
    $accepted = [Collections.Generic.HashSet[long]]::new(); $hist = [Collections.Generic.List[object]]::new()
    # r8 fix 1 (adversary-3652b5a4.json A2): no launch once less than -MinSec is left of the end, read right before the start (and, in a job, right before the resume)
    $inTime = { ([Diagnostics.Stopwatch]::GetTimestamp() + $minTicks) -le $endTs }.GetNewClosure()
    # r12 (sol r11 B3): ONE rule for every wait of this waiter (the drain's pace, the exited child's settle, the exit after END, the trailing HALT, the kill, stderr): it waits
    # toward a fixed target TICK, and each grant is sized from a counter read taken right before it is dispatched and is at most $script:VenueWaitGrantMs, then the counter
    # is read again. A pause between a grant's read and its dispatch can overshoot the target by at most one grant; past the target it only LOOKS (a zero wait), and no grant
    # is ever sized from a remainder read before a wait. $true when the waitable completed (a task: done, faulted included; a process: exited).
    $waitTo = {
        param($Waitable, [long]$TargetTs, [string]$Tag)
        while ($true) {
            $leftMs = [double]($TargetTs - [Diagnostics.Stopwatch]::GetTimestamp()) * 1000.0 / $freq
            $grant = $(if ($leftMs -le 0.0) { 0 } else { [int][Math]::Ceiling([Math]::Min([double]$leftMs, [double]$script:VenueWaitGrantMs)) })
            if ($script:VenueTestPreDispatchDelayMs -gt 0 -and $Tag -ceq $script:VenueTestPreDispatchTag) { $stallMs = $script:VenueTestPreDispatchDelayMs; $script:VenueTestPreDispatchDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
            $done = $false
            if ($Waitable -is [Diagnostics.Process]) { try { $done = [bool]$Waitable.WaitForExit($grant) } catch { return $false } }
            else { try { $done = [bool]$Waitable.Wait($grant) } catch { $done = $true } }
            if ($done) { return $true }
            if ($grant -eq 0) { return $false }
        }
    }
    # r12 (sol r11 B2, pass 21/22 A1/A2): the ONE judge of 'HALT late <s> <d>', wherever it is read (the drain, or after a terminal END / FAIL line). It is the stall exactly
    # when s is a stamp this waiter accepted (or the launch stamp: the start), d > s + the interval's bound, and d is no later than the HALT's own tick. When that interval's
    # instant s + bound is at or past the end, the END came first and is the refusal ('end'). A stall rolls back every line stamped after s (they were delivered after the
    # interval's end): the typed lines, the file and the bytes are rebuilt from the lines stamped at or before s. Dot-sourced, so it sets the waiter's own variables.
    # $null: not a valid late HALT.
    $haltOf = {
        param([long]$HaltTs, [string]$HaltPayload)
        if ($HaltPayload -cnotmatch '^late (\d+) (\d+)\z') { return $null }
        $ls = [long]0; $ld = [long]0
        $okS = [long]::TryParse($Matches[1], [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$ls)
        $okD = [long]::TryParse($Matches[2], [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$ld)
        $isStart = ($okS -and $ls -eq $launchTs)
        $lim = $(if ($isStart) { $startTicks } else { $stallTicks })
        if (-not ($okS -and $okD -and ($isStart -or $accepted.Contains($ls)) -and $ld -gt $ls + $lim -and $ld -le $HaltTs)) { return $null }
        if (($ls + $lim) -ge $endTs) { return 'end' }
        . $rollTo $ls
        $(if ($isStart) { 'start' } else { 'stall' })
    }
    # r13 (adversary-2a5e10d2.json A1/A2): the ONE rollback of a stall: the typed lines, the file and the bytes are rebuilt from the lines stamped at or before $Ts, and
    # $rolledTo keeps the earliest such tick (a later rollback never re-admits a line an earlier one dropped). Dot-sourced, so it sets the waiter's own variables.
    $rolledTo = $null
    # r17b (adversary-0d01f992.json A1, A7): READY was received through the pump past the start bound (a late READY: nothing after it counts at the start's rollback)
    $readyRcvLate = $false
    # r21 (sol r20 B1): READY's own stamp ($null until READY), handed to the rollback's cut
    $readyTs = $null
    $rollTo = {
        param([long]$Ts)
        if ($null -ne $rolledTo -and $rolledTo -le $Ts) { return }
        $rolledTo = $Ts
        $typed.Clear(); $lastFile = $first; $lastBytes = [int64]0
        # r17b (adversary-0d01f992.json A1, A7): a line read through the pump carries the tick it was RECEIVED ([3]) and the instant of the interval it closed ([4]).
        # Among the lines stamped at or after $Ts (the rolled-back interval's start), the cut is at the first one RECEIVED past that instant. A1: a line received in
        # time is kept even when the child's own 'HALT late' (its post-write stamp, taken after a pause) says otherwise. A7: a line received late is dropped even when
        # its stamp equals the interval's start. adversary-e5edd523.json A3: a line stamped BEFORE $Ts belongs to an earlier interval and is never cut here, even when
        # it was received late (the child's later lines confirmed it). Without the pump ([3] is $null), the first line stamped after $Ts, as before r17b.
        # r21 (sol r20 B1): the cut is Get-VenueRollbackKeep's (one implementation, on integers, pinned by its own sweep); READY's stamp ($readyTs) goes with it
        $keepN = Get-VenueRollbackKeep -Hist $hist -Ts $Ts -LaunchTs $launchTs -ReadyTs $(if ($null -ne $readyTs) { [long]$readyTs } else { [long]-1 }) -ReadyRcvLate $readyRcvLate
        for ($hi = 0; $hi -lt $keepN; $hi++) {
            $h = $hist[$hi]
            $hn = [long]0
            if ($h[1] -ceq 'FILE') { $lastFile = $h[2]; $lastBytes = [int64]0 }
            elseif ($h[1] -ceq 'READ' -and [long]::TryParse($h[2], [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$hn)) { $lastBytes += $hn }
            elseif ($h[1] -ceq 'LINE') { $typed.Add($h[2]) }
        }
    }
    # r13 (adversary-2a5e10d2.json A1/A2): the start of the FIRST interval this waiter's own counter read saw expire before the end, $null until one does: a line read by
    # a drain whose read (taken before it) was already past the interval that line extends may have been delivered after that interval's end, and the child then says so
    # with 'HALT late <s> <d>' right after it. Lines are still judged by their own ticks (a slow waiter never drops a timely line); this only decides how long the trailing
    # read below waits for that HALT: past the end too, when such an expiry was seen (the HALT may be written after the end, A2), else never past the end.
    $expiredFrom = $null
    # r16 (sol r15 B1): termination is requested at the decision (r15), so a correcting 'HALT late' the child had not yet written is never read. A line a drain reads after
    # its own read ($nowTs, taken before it) was already past the interval that line closes (and that interval's instant came before the end) is a CANDIDATE late
    # delivery, and it stays provisional until the child CONFIRMS it: after a late delivery the real child writes only its 'HALT late' (after a late READ, the one MISMATCH
    # line of that file first; from its catch, a FAIL first), so any other later line (a plain HALT included) shows the candidate was delivered in time, and so does an
    # output the child closed on its own (it exited first: nothing more was coming). $unconfFrom is the interval start of the earliest candidate still unconfirmed
    # ($unconfStart: the start interval, READY's), $prevKind the kind of the line before. A refusal decided with one unconfirmed and no valid HALT read is that interval's
    # stall, with only the lines stamped at or before its start: exactly what the HALT would have said (r14), so an unconfirmed line is never final evidence.
    # $haltRead: a valid 'HALT late' was read (in a drain or after the kill), which names the late delivery itself, so no candidate is resolved on top of it
    $unconfFrom = $null; $unconfStart = $false; $prevKind = ''; $haltRead = $false
    # r8 fix 1 (adversary-3652b5a4.json A1): the child's whole tree is killed and that is CONFIRMED before any verdict returns. With the job proof (the runner loaded it:
    # Initialize-VenueBoundedJobType) the child is created SUSPENDED in a job object and resumed only then (Start-DvGitInJob, the one implementation), so every process of its tree
    # is in the job, orphans included; the kill terminates the job and the tree is gone when the job reads no active process. Without it, Kill(entireProcessTree) is called
    # whether or not the root has exited (an exited root's live children are still found by its id: measured, probe-kill-exited.ps1 in the r8 run dir), and the tree is gone when
    # that kill did not throw and the root reads exited. Each kill confirms within 5 s; an unconfirmed kill turns any verdict into a refusal (the hash is never acted on).
    $job = [IntPtr]::Zero; $jobProof = $false
    # r8 fix 2 (adversary-d7dc2649.json A3): how far killConfirmed reaches, on every result: 'job' (the job read empty: every process the child's tree ever started, orphans
    # included), 'tree' (no job: the kill reached the child and every LIVE descendant on its parent chain; an orphan of an exited middle process is beyond it, which the
    # production child, which starts no process, never has), 'none' (nothing was started), 'unproven' (r9, A1/A2: a child was created outside the job and its start failed;
    # nothing proves it gone, so killConfirmed is $false)
    $proofName = 'none'
    # r9 fix iteration 1 (adversary-6c7f510e.json A4): the 5 s confirmation is counted from the moment the kill is DECIDED (its first call: the verdict), before Kill() is
    # called, so a Kill() that returns late spends the same 5 s and a proof read past them confirms nothing; and the kill runs ONCE: a later call (the catch, the finally)
    # repeats the kill and the job's terminate without any wait and returns the first result, so no exit path grants a second 5 s.
    $killState = @{ done = $false; result = $true; ts = $null }
    $kill = {
        if ($null -eq $proc) { return $true }
        if ($killState.done) {
            try { $proc.Kill($true) } catch { $null = $_ }
            if ($jobProof) { try { [void][MlvVenueBoundedJob]::Terminate($job) } catch { $null = $_ } }
            return $killState.result
        }
        $killState.done = $true
        # r9 fix iteration 2 (adversary-fe9f87bc.json A5): the clock the verdict started (below, right after the final verdict), else one started now (a throw's catch)
        # r13 (adversary-2a5e10d2.json A5): the 5 s are ONE target tick, the verdict's tick + 5 s (or this call's own first tick, in a throw's catch); the job proof's clock
        # and the final check read the same tick, so no pause between two reads can move the target earlier or later
        $kcTs = $(if ($null -ne $killState.ts) { [long]$killState.ts } else { [Diagnostics.Stopwatch]::GetTimestamp() })
        $killEndTs = $kcTs + [long][Math]::Floor(5.0 * $freq)
        # GetNewClosure copies only THIS scope's variables, so the frequency is copied here first
        $kcFreq = [double]$freq
        $kcMs = { [double]([Diagnostics.Stopwatch]::GetTimestamp() - $kcTs) * 1000.0 / $kcFreq }.GetNewClosure()
        $err = $false
        if ($script:VenueTestKillDelayMs -gt 0) { $stallMs = $script:VenueTestKillDelayMs; $script:VenueTestKillDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
        # r15 test seam (sol r14 B1): the counter tick at which termination is REQUESTED, beside the waiter's launch, last accepted tick, stall ticks and end (module memory, no file)
        if ($script:VenueTestKillLogOn) { $script:VenueTestKillLog = @([Diagnostics.Stopwatch]::GetTimestamp(), $launchTs, $lastTs, $stallTicks, $endTs) }
        try { $proc.Kill($true) } catch { $err = $true }
        if ($jobProof) {
            try { [void][MlvVenueBoundedJob]::Terminate($job) } catch { $null = $_ }
            $ok = [bool](Wait-VenueBoundedJobEmpty -Job $job -Clock $kcMs -BoundMs 5000.0)
        } else {
            # r12 (sol r11 B3): the exit is waited for toward the 5 s's end as a TICK, sized right before each grant ($waitTo), never from a remainder read before the call
            $exited = [bool](& $waitTo $proc $killEndTs 'kill')
            $ok = (-not $err) -and $exited
        }
        if ([Diagnostics.Stopwatch]::GetTimestamp() -gt $killEndTs) { $ok = $false }
        $killState.result = $ok
        return $ok
    }
    $gone = $true
    try {
        $lastTs = $launchTs
        # r9 fix iteration 1 (adversary-6c7f510e.json A1): the not-in-time check also comes BEFORE the job path's creation, so no child is created once under -MinSec is
        # left of the end; a pause between this check and CreateProcessW can still create one, but only suspended: -BeforeResume reads the same check, so it never runs
        if (-not (& $inTime)) { $v = 'notime' }
        elseif (Test-VenueBoundedJobReady) {
            try { $job = [MlvVenueBoundedJob]::Create() } catch { $job = [IntPtr]::Zero }
            if ($job -ne [IntPtr]::Zero) {
                # r9 fix iteration 2 (adversary-fe9f87bc.json A5): a start failure's 5 s of proof are counted from BEFORE the start (the failure, and the runner's own cleanup of
                # it, happen inside it), so time the runner spent cleaning up is never granted again below
                $startClock = [Diagnostics.Stopwatch]::StartNew()
                try { $started = & $script:VenueDvRunner { param($j, $s, $b) $n = Get-DvJobNative; if ($null -ne $n) { Start-DvGitInJob -Native $n -Job $j -Psi $s -BeforeResume $b } } $job $psi $inTime } catch { $started = $null }
                if ($null -ne $started -and $null -ne $started.Failure) {
                    # r9 (adversary-d0956e70.json A1/A2): a typed failure means a child WAS created, so it is a refusal, never a second start (A2), and its result says how far
                    # its kill is proved (A1: never 'none', which means nothing was created). Start-DvGitInJob already killed it and terminated the job:
                    # - in the job (the resume refused or failed, or the child ran and its streams failed): the job is terminated again and must read empty within 5 s ('job');
                    # - created but never in the job (DV_GIT_START_FAILED, DV_GIT_JOB_ASSIGN_FAILED): its pid is not handed back, so nothing proves it gone ('unproven', unconfirmed).
                    # A refused resume (the end too near) keeps its not-in-time wording; the child never ran an instruction.
                    $fail = [string]$started.Failure; $failDetail = [string]$started.Detail
                    # r12 (sol r11 B3/INV-4): the 5 s run from the tick the runner DECIDED the failure (FailedTs: its cleanup is inside them, a slow start before it is not);
                    # a result without that tick keeps the clock started before the start
                    $failTs = [long]0
                    $failClock = $(if ($null -ne $started.FailedTs -and [long]::TryParse([string]$started.FailedTs, [ref]$failTs) -and $failTs -gt 0) {
                            { [double]([Diagnostics.Stopwatch]::GetTimestamp() - $failTs) * 1000.0 / [Diagnostics.Stopwatch]::Frequency }.GetNewClosure()
                        } else { { $startClock.Elapsed.TotalMilliseconds }.GetNewClosure() })
                    $started = $null
                    $failGone = $false; $failProof = 'unproven'
                    if ($fail -ceq 'DV_GIT_RESUME_REFUSED' -or $fail -ceq 'DV_GIT_RESUME_FAILED' -or $fail -ceq 'DV_GIT_STREAM_FAILED') {
                        try { [void][MlvVenueBoundedJob]::Terminate($job) } catch { $null = $_ }
                        $failGone = [bool](Wait-VenueBoundedJobEmpty -Job $job -Clock $failClock -BoundMs 5000.0)
                        $failProof = 'job'
                    }
                    $failErr = $(if ($fail -ceq 'DV_GIT_RESUME_REFUSED') { "no time is left before the hash's end to start it (under $([Math]::Round($MinSec, 2)) s left; the child was created suspended and never resumed)" }
                        else { "the hash child's start failed after the child was created ($fail$(if ($failDetail) { ': ' + $failDetail })); nothing was started again" })
                    return [pscustomobject]@{ answered = $false; value = @(); stalled = $false; stalledOn = $null; partial = @(); childPid = $null; killConfirmed = $failGone; killProof = $failProof; error = $failErr }
                }
                if ($null -eq $started) { [MlvVenueBoundedJob]::Close($job); $job = [IntPtr]::Zero } else { $jobProof = $true }
            }
        }
        if ($null -eq $v -and -not $jobProof) {
            # r12 (sol r11 B3/INV-3): the Process object is built first, so the not-in-time check is the last statement before Start(); a child this path starts can still
            # run (no suspend without the job), but its own first check, before any lookup, HALTs it once the end has passed (r9 A5)
            $fresh = [Diagnostics.Process]::new()
            $fresh.StartInfo = $psi
            if (-not (& $inTime)) { $v = 'notime'; $fresh.Dispose() }
            else {
                $proc = $fresh
                [void]$proc.Start()
                try { $proc.StandardInput.Close() } catch { }
                $errTask = $proc.StandardError.ReadToEndAsync()
                $reader = $proc.StandardOutput
            }
        } elseif ($jobProof) {
            $proc = $started.Process
            $errTask = $started.Err.ReadToEndAsync()
            $reader = [IO.StreamReader]::new($started.Out, [Text.UTF8Encoding]::new($false), $false)
        }
        if ($v -ceq 'notime') {
            return [pscustomobject]@{ answered = $false; value = @(); stalled = $false; stalledOn = $null; partial = @(); childPid = $null; killConfirmed = $true; killProof = 'none'
                error = "no time is left before the hash's end to start it (under $([Math]::Round($MinSec, 2)) s left; nothing was started)" }
        }
        $childPid = $proc.Id
        $proofName = $(if ($jobProof) { 'job' } else { 'tree' })
        # r17 (sol r16 B1): the output is read by a pump (MlvVenueLinePump, compiled with the job type off the call path) that stamps each line when it is RECEIVED, so a
        # line is judged a late delivery by that tick, not by when this thread got round to it. Not compiled yet (or the job is off): read here, judged by $readTs (r16).
        $pump = $null
        $pumpType = 'MlvVenueLinePump' -as [type]
        if ($null -ne $pumpType) { try { $pump = $pumpType::new($reader) } catch { $pump = $null } }
        # r17 test seam (adversary-d9471d92.json A8): whether this call's output was read through the pump (module memory, read by the tests; nothing reads it in production)
        $script:VenueTestLastReadPumped = ($null -ne $pump)
        $pending = $(if ($null -ne $pump) { $pump.NextAsync() } else { $reader.ReadLineAsync() })
        if ($script:VenueTestPostBeginDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPostBeginDelayMs) }
        if ($script:VenueTestPreWaitDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPreWaitDelayMs) }
        # r24 (sol r23 B2): the one cut of every drain once the end has passed, $null until a drain's read finds it passed; set once, never moved
        $postEndCutTs = $null
        while ($null -eq $v) {
            # the waiter's own observation, read BEFORE the drain: it is judged only when that drain finds no new line
            # r11 (hosted heavy 3/23, run 47540902733): a counter tick, so it is named like $launchTs/$endTs/$seenTs; a bare $now here shared its name with this file's
            # wall anchor ($now = [DateTime]::UtcNow in the claim writer), and the mixed-clock lint read that pair as a Stopwatch frame on the wall clock
            $nowTs = [Diagnostics.Stopwatch]::GetTimestamp()
            if ($script:VenueTestWaiterJudgeDelayMs -gt 0) { $stallMs = $script:VenueTestWaiterJudgeDelayMs; $script:VenueTestWaiterJudgeDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
            $moved = $false
            # r9 (adversary-d0956e70.json A8): the output's END (EOF) or a faulted read is not a verdict by itself: no line follows it, so the last line judged is the last
            # line, and the waiter's read taken before this drain ($nowTs) judges the interval after it exactly as an empty drain's read does (below). An interval that expired
            # before the end is the stall, with the typed lines accepted before it; only otherwise is the EOF a partial result (or the fault a protocol refusal).
            $closed = $null
            $blind = [bool]$script:VenueTestDrainBlindOnce -or ([double]([Diagnostics.Stopwatch]::GetTimestamp() - $launchTs) * 1000.0 / $freq -lt [double]$script:VenueTestDrainBlindUntilMs)
            $script:VenueTestDrainBlindOnce = $false
            # r21 (sol r20 B2): set when the fixed end interrupted this drain ($drainCutTs: the counter read that found the end passed)
            $drainCut = $false; $drainCutTs = [long]0
            # r21 (sol r20 B2): a backlog of queued records (each judged by its own ticks, never by the clock) could hold the end's decision past the fixed end for as long
            # as the drain takes. Between records the counter is read: once it is past this drain's cut, no further record is taken and the drain is judged as one that
            # found nothing, by that read (below): the end (or an interval that expired before it), and termination starts. The cut is ONE grant ($script:VenueWaitGrantMs,
            # the overshoot every wait of this waiter is allowed) past the later of the end and this drain's start, so a waiter that resumes past the end still reads the few
            # lines already delivered (a HALT naming an earlier stall, r9 pass 20 A2's priority row).
            # r24 (sol r23 B2): that grant is opened ONCE. r21 computed it at every drain's start, and a drain that took one record and then found the next one pending
            # skipped the expiry below and got a new grant, so records completing one drain at a time held the decision for as long as they came. Now the first read that
            # finds the end passed (a drain's start, or a read between its records) fixes the cut ($postEndCutTs), and every later drain is held to it before EACH record,
            # its first included. Only the drain that opens the grant takes its first record unasked. The decision comes at most one grant and one record after that read,
            # and a running waiter makes that read at most one record after the end, however the records arrive.
            $drainCutAt = [Diagnostics.Stopwatch]::GetTimestamp()
            $cutFixed = ($null -ne $postEndCutTs)
            if ($cutFixed) { $drainCutAt = $postEndCutTs }
            else {
                $endSeen = ($drainCutAt -ge $endTs)
                if (-not $endSeen) { $drainCutAt = $endTs }
                $drainCutAt += [long][Math]::Ceiling([double]$script:VenueWaitGrantMs * $freq / 1000.0)
                if ($endSeen) { $postEndCutTs = $drainCutAt }
            }
            while ($null -eq $v -and $pending.IsCompleted -and -not $blind) {
                if ($moved -or $cutFixed) {
                    $drainCutTs = [Diagnostics.Stopwatch]::GetTimestamp()
                    if ($null -eq $postEndCutTs -and $drainCutTs -ge $endTs) { $postEndCutTs = $drainCutAt }
                    if ($drainCutTs -gt $drainCutAt) { $drainCut = $true; break }
                }
                if ($pending.Status -ne [Threading.Tasks.TaskStatus]::RanToCompletion) { $closed = 'protocol'; $detail = 'its output could not be read'; break }
                $line = $pending.Result
                # r17 (sol r16 B1): the pump's [line, received tick]
                $rcvTs = $null
                if ($null -ne $pump) { $rcvTs = [long]$line[1]; $line = $line[0] }
                if ($null -eq $line) { $closed = 'partial'; break }
                $pending = $(if ($null -ne $pump) { $pump.NextAsync() } else { $reader.ReadLineAsync() })
                $moved = $true
                if ($script:VenueTestPerRecordDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPerRecordDelayMs) }
                $parts = $line.Split(' ', 3)
                $ts = [long]0
                if ($parts.Count -lt 2 -or -not [long]::TryParse($parts[0], [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$ts) -or $ts -lt $lastTs) { $v = 'protocol'; $detail = $line; break }
                $kind = $parts[1]; $payload = $(if ($parts.Count -gt 2) { $parts[2] } else { '' })
                # r16 (sol r15 B1): this line confirms every candidate before it unless it is one the child writes after a late delivery ('HALT late', a FAIL, or a LINE
                # right after a READ)
                if ($null -ne $unconfFrom -and -not ($kind -ceq 'HALT' -and $payload) -and $kind -cne 'FAIL' -and -not ($kind -ceq 'LINE' -and $prevKind -ceq 'READ')) { $unconfFrom = $null; $unconfStart = $false }
                $prevKind = $kind
                # r13 (adversary-2a5e10d2.json A1/A2): this drain's read ($nowTs, taken before it) was already past the interval this line would extend, and that interval's
                # instant came before the end: the waiter SAW it expire, so the first such interval is kept ($expiredFrom) and nothing read from here on survives a stall
                # r16 fix iteration (adversary-1ef01cab.json A1 sibling): by a counter read taken after this line was read ($readTs), never by $nowTs, which a line delivered
                # between this drain's sample and its read would pass
                $readTs = [Diagnostics.Stopwatch]::GetTimestamp()
                if ($ready -and $null -eq $expiredFrom -and ($lastTs + $stallTicks) -lt $endTs -and $readTs -gt ($lastTs + $stallTicks)) { $expiredFrom = $lastTs }
                # r9 fix iteration 1 (adversary-6c7f510e.json A3): 'HALT late <s> <d>' is the child's stop on a line it DELIVERED at d past the interval that began at s. It is
                # the stall exactly when s is a stamp this waiter accepted, d > s + stallTicks, d is no later than the HALT's own tick, and that interval's instant
                # s + stallTicks came before the end (the same integers and the same form); anything else is no protocol line.
                # r9 fix iteration 2 (adversary-fe9f87bc.json A1/A2): it is judged FIRST, before this line's own tick is held against the later interval or the end (its interval
                # came earlier, so it wins over both), s may be the launch stamp (READY delivered past the start bound: the start refusal), and every line stamped after s was
                # delivered after that interval's end, so none of them counts: the typed lines, the file and the bytes are rebuilt from the lines stamped at or before s.
                # r12 (sol r11 B2, pass 22 A2): judged by $haltOf, so a valid HALT whose interval reaches the end is the END's refusal, never a protocol line
                if ($ready -and $kind -ceq 'HALT' -and $payload -cmatch '^late (\d+) (\d+)\z') {
                    $hv = . $haltOf $ts $payload
                    if ($null -ne $hv) { $v = $hv; $haltRead = $true } else { $v = 'protocol'; $detail = $line }
                    break
                }
                # the line's tick FIRST, before its content counts: the interval it closes, then the end
                $bound = $(if ($ready) { $lastTs + $stallTicks } else { $launchTs + $startTicks })
                if ($ts -gt $bound -and $bound -lt $endTs) { $v = $(if ($ready) { 'stall' } else { 'start' }); break }
                if ($ts -gt $endTs) { $v = 'late'; break }
                # r16 (sol r15 B1): a line whose content counts, READ past the interval it closes (before the end), is a candidate. r16 fix iteration (adversary-1ef01cab.json
                # A1): judged by $readTs, the counter read taken after the line was read (its delivery came at or before it), never by $nowTs, which this drain took
                # before it and which a line delivered between the two reads would pass
                # r17 (sol r16 B1): with the pump, by the tick the line was RECEIVED ($rcvTs, at or before $readTs): a line delivered inside its interval is no candidate
                # however late this thread read it, so a timely MISSING or MISMATCH stays evidence when the kill comes before the child's next line. A line received past
                # its interval is a candidate exactly as in r16.
                $deliveredTs = $(if ($null -ne $rcvTs -and $rcvTs -lt $readTs) { $rcvTs } else { $readTs })
                if ($null -eq $unconfFrom -and $bound -lt $endTs -and $deliveredTs -gt $bound) { $unconfFrom = $(if ($ready) { $lastTs } else { $launchTs }); $unconfStart = -not $ready }
                if (-not $ready) {
                    if ($kind -cne 'READY') { $v = 'protocol'; $detail = $line; break }
                    $ready = $true; $lastTs = $ts; [void]$accepted.Add($ts); $readyTs = $ts
                    $readyRcvLate = ($null -ne $rcvTs -and $deliveredTs -gt $bound)
                    continue
                }
                $n = [long]0
                if ($kind -ceq 'FILE' -and $payload) { $lastFile = $payload; $lastBytes = [int64]0 }
                elseif ($kind -ceq 'STEP') { }
                elseif ($kind -ceq 'READ' -and [long]::TryParse($payload, [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$n)) { $lastBytes += $n }
                elseif ($kind -ceq 'LINE' -and $payload) { $typed.Add($payload) }
                elseif ($kind -ceq 'FAIL') { $v = 'fail'; $detail = $payload; break }
                elseif ($kind -ceq 'END' -and [long]::TryParse($payload, [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$n) -and $n -eq $typed.Count) { $v = 'done'; break }
                # anything else (a HALT whose tick expired nothing: the child's own check and this one disagree; an END whose count is not the typed lines sent) is no protocol line
                else { $v = 'protocol'; $detail = $line; break }
                $lastTs = $ts
                [void]$accepted.Add($ts)
                # r17b (A1, A7): with the pump, the tick it was received and the instant of the interval it closed (the rollback cuts by them)
                $hist.Add(@($ts, $kind, $payload, $(if ($null -ne $rcvTs) { $deliveredTs } else { $null }), $bound))
                if ($kind -ceq 'LINE' -and $script:VenueTestPostLineDelayMs -gt 0) { $stallMs = $script:VenueTestPostLineDelayMs; $script:VenueTestPostLineDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
            }
            if ($null -ne $v) { break }
            # r21 (sol r20 B2): a drain the end interrupted is judged as an empty one, by the read that found the end passed (past the end: no settle, below)
            if ($drainCut) { $nowTs = $drainCutTs; $moved = $false }
            $bound = $(if ($ready) { $lastTs + $stallTicks } else { $launchTs + $startTicks })
            if (-not $moved -or $null -ne $closed) {
                # r12 (sol r11 B2, pass 22 A4): an EOF or a fault is judged by a counter read taken AFTER the drain that found it (the read before it may be stale by
                # however long that drain took), against BOTH instants: the interval's, when it came before the end, then the end's. Only a drain that found nothing is
                # judged by the read taken before it.
                if ($null -ne $closed) { $nowTs = [Diagnostics.Stopwatch]::GetTimestamp() }
                if ($nowTs -gt $bound -and $bound -lt $endTs) {
                    # r9 fix iteration 1 (adversary-6c7f510e.json A2): a child that has EXITED has written every line it ever will, and they may still sit behind a read
                    # that has not completed. Before an expiry is judged on a drain that found nothing, that read is waited for and the output drained again: its lines are
                    # judged by their own ticks, so a healthy finished hash is never refused for a line it had already sent.
                    # r9 fix iteration 2 (adversary-fe9f87bc.json A6): for as long as that takes, up to the end (in slices, each drain judged afresh), not one 1 s settle: a
                    # read completed later than that is still read. Past the end, the expiry is judged as before.
                    $exitedNow = $false
                    if ($null -eq $closed -and $nowTs -le $endTs) { try { $exitedNow = [bool]$proc.HasExited } catch { $exitedNow = $false } }
                    if ($exitedNow) {
                        # r12 (sol r11 B3): toward the end's tick, each grant sized at its dispatch ($waitTo); past it only a look
                        [void](& $waitTo $pending ($endTs + 1) 'settle')
                        continue
                    }
                    $v = $(if ($ready) { 'stall' } else { 'start' }); break
                }
                # r9 fix iteration 1 (adversary-6c7f510e.json A6): an EOF (or fault) is SEEN by a counter read after the drain that found it; seen past the end, the end
                # came first and is the refusal (when the child ended is unknown, so it is judged by when it was seen, as an exit is)
                if ($null -ne $closed) { $v = $(if ($nowTs -gt $endTs) { 'end' } else { $closed }); break }
                if ($nowTs -gt $endTs) { $v = 'end'; break }
            }
            # pace the next drain: until just past the earlier of the interval's and the end's instants, from a fresh read; at most one slice, at least 1 ms
            # r9 fix iteration 2 (adversary-fe9f87bc.json A7 sibling): the wait is sized from a read taken right before it is dispatched (the pause seam comes first), so a
            # pause before the wait cannot hand it a remainder read earlier
            if ($script:VenueTestPreSliceDelayMs -gt 0) { $stallMs = $script:VenueTestPreSliceDelayMs; $script:VenueTestPreSliceDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
            # r12 (sol r11 B3): toward that instant's tick, each grant sized at its dispatch and at most one grant ($waitTo); past it only a look, never a 1 ms minimum
            $target = $(if ($bound -lt $endTs) { $bound } else { $endTs })
            [void](& $waitTo $pending ($target + 1) 'pace')
        }
        $exitCode = {
            if ($jobProof) { & $script:VenueDvRunner { param($pp, $s) Get-DvExitCode -Proc $pp -Started $s -Native (Get-DvJobNative) } $proc $started }
            elseif ($proc.HasExited) { $proc.ExitCode } else { $null }
        }
        if ($v -ceq 'done') {
            # r8 fix 1 (adversary-3652b5a4.json A8): an END line answers only when the child then EXITS 0 on its own, before the end (at most 5 s): an END written without its line
            # end by a child that then failed (EOF completes the line) is a partial result, never an answer
            # r9 fix iteration 2 (adversary-fe9f87bc.json A7): the remainder is read right before the wait is dispatched (the pause seam comes first), so a pause cannot hand
            # the wait a remainder read before it: past the end, the wait only looks (0 ms) and the END is refused at once
            if ($script:VenueTestPreExitWaitDelayMs -gt 0) { $stallMs = $script:VenueTestPreExitWaitDelayMs; $script:VenueTestPreExitWaitDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
            # r12 (sol r11 B3, pass 22 A3/A10): the wait runs toward a TICK, the earlier of the end and 5 s from now, and each grant is sized right before its dispatch
            # ($waitTo): a pause between a grant's sizing and its dispatch overshoots by at most one grant, never by a remainder read before it
            $exitToTs = [Diagnostics.Stopwatch]::GetTimestamp() + [long](5.0 * $freq)
            if ($exitToTs -gt $endTs) { $exitToTs = $endTs }
            if ($script:VenueTestExitLeftMs -gt 0) { $exitToTs = [Diagnostics.Stopwatch]::GetTimestamp() + [long][Math]::Ceiling([double]$script:VenueTestExitLeftMs * $freq / 1000.0) }
            # r9 (adversary-d0956e70.json A7): ANY positive remainder is waited for, and none left still LOOKS (a zero wait): d0956e70 skipped the wait under 1 ms and turned
            # a sound END into 'partial'. When the exit is seen decides, below, never the wait's size.
            $exitedOk = [bool](& $waitTo $proc $exitToTs 'exit')
            # r8 fix 2 (adversary-d7dc2649.json A1): the exit is SEEN by a counter read taken after the wait returned, and an exit seen past the end is never acted on (the wait's
            # size was read before a pause that may have run past the end; when the child exited is unknown, so the answer is judged by when it was seen, the base's own rule)
            $seenTs = [Diagnostics.Stopwatch]::GetTimestamp()
            $code = $(if ($exitedOk) { & $exitCode } else { $null })
            # r9 (A7): an END whose child had not exited when the end came is 'late' (no answer by the end), and one whose child did not exit within its 5 s is 'noexit'; 'partial'
            # is kept for output that ended without an END line, as its words say
            # r13 (adversary-2a5e10d2.json A3): and an exit seen past its own 5 s target by more than the one grant $waitTo may overshoot it ($script:VenueWaitGrantMs; a
            # grant dispatched late can still return an exit) is 'noexit', judged by the same read: the END answers only with a zero exit SEEN within the 5 s target (plus
            # that one grant, so a sub-millisecond remainder's look still observes an exit already there, r9 A7) and by the end
            $exitSlackTs = [long][Math]::Ceiling([double]$script:VenueWaitGrantMs * $freq / 1000.0)
            if ($seenTs -gt $endTs) { $v = 'late' }
            elseif (-not $exitedOk -or $code -ne 0 -or $seenTs -gt $exitToTs + $exitSlackTs) { $v = 'noexit' }
        }
        # r12 (sol r11 B2, pass 22 A1): a terminal line that answers nothing (END not followed by a zero exit, a FAIL) may itself have been DELIVERED past its interval: the
        # child then says 'HALT late <s> <d>' after it and exits non-zero. That next line is read (toward the end's tick; past it, one look) and judged by $haltOf: a valid
        # one decides the stall it names (or the end, when the end came first), with the typed lines stamped at or before s, so a MISSING or MISMATCH accepted before the
        # stall is never lost to the terminal line's generic refusal. Any other next line, or none, leaves the verdict as it is.
        # The child writes that HALT right after its terminal line and exits.
        # r13 (adversary-2a5e10d2.json A1): a stall or end the waiter judged on its OWN read may still have a HALT pending (a line delivered past its interval is followed by
        # one): it is read the same way, so a line the HALT shows was delivered late never survives the stall. (A2): when the waiter itself saw an interval expire before
        # the end ($expiredFrom), that HALT may have been written after the end, so the read keeps its 2 s past the end too; it is a refusal either way and never answers.
        # r15 (sol r14 B1): that read runs AFTER termination is requested and confirmed (below), never before it: the verdict is decided here, so the kill's request
        # comes now and no pipe wait may push it past the stall or the end that decided it. The tree is then gone, so the read only takes what the child WROTE before the
        # kill (its pipe hands that back, then its end) and its 2 s are its own allowance after the kill's. A HALT the child had not written when it was killed is not
        # waited for; r16 (sol r15 B1): the lines it would have corrected are then resolved as unconfirmed ($unconfFrom), never kept as evidence.
        # r9 fix iteration 2 (adversary-fe9f87bc.json A5): the verdict is final HERE, so the kill's 5 s start now, before anything else runs (a pause before the kill spends them)
        # r13 (adversary-2a5e10d2.json A5): as ONE counter tick, so the kill's target is that tick + 5 s exactly, never a second read projected from a first
        $killState.ts = [Diagnostics.Stopwatch]::GetTimestamp()
        if ($script:VenueTestPreStopDelayMs -gt 0) { $stallMs = $script:VenueTestPreStopDelayMs; $script:VenueTestPreStopDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
        # r16 (sol r15 B1): a child that exited on its own before the kill had written everything it ever would, so a trailing read that finds the output's end confirms
        # every candidate (no HALT was coming); one the kill ended may have been stopped before its HALT
        $exitedFirst = $false
        try { $exitedFirst = [bool]$proc.HasExited } catch { $exitedFirst = $false }
        # the verdict is final: the child and its tree are killed now and that is confirmed, before any result is built
        $gone = & $kill
        if ($null -eq $code) { $code = & $exitCode }
        if (-not $gone) {
            return [pscustomobject]@{ answered = $false; value = @(); stalled = $false; stalledOn = $null; partial = @(); childPid = $childPid; killConfirmed = $false; killProof = $proofName
                error = "the hash child's process tree could not be confirmed gone within 5 s of its verdict ($v), so no result of it is acted on$(if ($jobProof) { ' (its job still reads an active process)' } else { ' (the tree kill threw or the child has not exited)' })" }
        }
        if ($v -ceq 'noexit' -or $v -ceq 'late' -or $v -ceq 'fail' -or $v -ceq 'stall' -or $v -ceq 'end') {
            $trailToTs = [Diagnostics.Stopwatch]::GetTimestamp() + [long](2.0 * $freq)
            if ($null -eq $expiredFrom -and $trailToTs -gt $endTs + 1) { $trailToTs = $endTs + 1 }
            $trailRead =[bool](& $waitTo $pending $trailToTs 'trail') -and $pending.Status -eq [Threading.Tasks.TaskStatus]::RanToCompletion
            # r17: the pump's result is [line, received tick]; its line is null at the output's end
            $tline = $null
            if ($trailRead) { $tline = $pending.Result; if ($null -ne $pump) { $tline = $tline[0] } }
            if ($trailRead -and $null -ne $tline) {
                $tparts = ([string]$tline).Split(' ', 3)
                $tts = [long]0
                $tok = ($tparts.Count -ge 2 -and [long]::TryParse($tparts[0], [Globalization.NumberStyles]::None, [Globalization.CultureInfo]::InvariantCulture, [ref]$tts) -and $tts -ge $lastTs)
                if ($tok -and $tparts.Count -eq 3 -and $tparts[1] -ceq 'HALT') {
                    $hv = . $haltOf $tts $tparts[2]
                    if ($null -ne $hv) { $v = $hv; $haltRead = $true }
                } elseif ($tok -and $tparts[1] -cne 'HALT' -and $tparts[1] -cne 'FAIL' -and -not ($tparts[1] -ceq 'LINE' -and $prevKind -ceq 'READ')) {
                    # r16 (sol r15 B1): a later line the child wrote before the kill confirms the candidates, as it would in the drain
                    $unconfFrom = $null
                } elseif ($tok -and $tparts[1] -ceq 'HALT' -and $tparts.Count -eq 2) { $unconfFrom = $null }
            } elseif ($trailRead -and $exitedFirst) {
                # r16 (sol r15 B1): the output's end, of a child that exited before the kill: nothing more was coming, so every candidate stands confirmed
                $unconfFrom = $null
            }
            # r16 (sol r15 B1): termination came with a candidate still unconfirmed and no valid HALT read: its interval's stall (or the start's), with only the lines
            # stamped at or before that interval's start; an unconfirmed line is never final evidence (r14 read the HALT here; r15 kills before it can be written)
            if (-not $haltRead -and $null -ne $unconfFrom) {
                $ulim = $(if ($unconfStart) { $startTicks } else { $stallTicks })
                if (($unconfFrom + $ulim) -ge $endTs) { $v = 'end' } else { . $rollTo $unconfFrom; $v = $(if ($unconfStart) { 'start' } else { 'stall' }) }
            }
        }
        $errText = ''
        # r12 (sol r11 B3, TB-01): the tree is gone, so its stderr is complete or about to be; it is read toward a TICK, the earlier of 1 s from now and the end (past the
        # end, one look), each grant sized at its dispatch, never a fixed 1 s after the verdict
        $errToTs = [Diagnostics.Stopwatch]::GetTimestamp() + [long]$freq
        if ($errToTs -gt $endTs) { $errToTs = $endTs }
        try { if ($null -ne $errTask -and [bool](& $waitTo $errTask $errToTs 'err') -and $errTask.Status -eq [Threading.Tasks.TaskStatus]::RanToCompletion) { $errText = ([string]$errTask.Result -replace '\s+', ' ').Trim() } } catch { }
        if ($errText.Length -gt 400) { $errText = $errText.Substring($errText.Length - 400) }
        $intoSec = [Math]::Round([double]([Diagnostics.Stopwatch]::GetTimestamp() - $launchTs) / $freq, 2)
        $endIn = [Math]::Round([double]($endTs - $launchTs) / $freq, 2)
        switch ($v) {
            'done' { return [pscustomobject]@{ answered = $true; value = @($typed); error = $null; stalled = $false; stalledOn = $null; partial = @(); childPid = $childPid; killConfirmed = $true; killProof = $proofName } }
            'stall' {
                return [pscustomobject]@{ answered = $false; value = @(); stalled = $true; stalledOn = $lastFile; partial = @($typed); childPid = $childPid; killConfirmed = $true; killProof = $proofName
                    error = "no progress in $([Math]::Round($StallSec, 2)) s on $lastFile after $lastBytes bytes of it ($intoSec s into the hash)" }
            }
        }
        $err = $(switch ($v) {
                'start' { "the hash child did not start in $([Math]::Round([double]$startTicks / $freq, 2)) s (no READY line)" }
                'end' { "no answer in $endIn s (the hash's end; its bound is $([Math]::Round($TimeoutSec, 2)) s)" }
                'late' { "no answer in $endIn s: the hash went on past its end, and an answer after the end is never acted on" }
                'fail' { $detail }
                'partial' { "the hash child ended without its END line (exit code $(if ($null -ne $code) { $code } else { 'unknown' }); $($typed.Count) typed lines$(if ($errText) { '; stderr: ' + $errText }))" }
                'noexit' { "the hash child wrote its END line but did not then exit 0 before its end (exit code $(if ($null -ne $code) { $code } else { 'none: still running after 5 s' }); $($typed.Count) typed lines$(if ($errText) { '; stderr: ' + $errText }))" }
                default { "the hash child wrote a line outside its protocol: '$(if ($detail.Length -gt 160) { $detail.Substring(0, 160) } else { $detail })'" }
            })
        [pscustomobject]@{ answered = $false; value = @(); error = $err; stalled = $false; stalledOn = $null; partial = @(); childPid = $childPid; killConfirmed = $true; killProof = $proofName }
    } catch {
        $gone = & $kill
        [pscustomobject]@{ answered = $false; value = @(); error = $_.Exception.Message; stalled = $false; stalledOn = $null; partial = @(); childPid = $childPid; killConfirmed = [bool]$gone; killProof = $proofName }
    } finally {
        # every exit path (a return above, a throw, a pipeline stop): the tree is killed again (idempotent), and the job, the start's handle and the request file released
        [void](& $kill)
        # r12 (sol r11 hardening, pass 22 A6): the parent's pipe readers are released here too, never left to the GC
        # r14 (CI run 47605847974): the loop variable is $pipeReader, never $rd (rd is the rmdir alias the owner-footage route census refuses as a delete primitive)
        foreach ($pipeReader in @($reader, $(if ($null -ne $started) { $started.Err }))) { if ($null -ne $pipeReader) { try { $pipeReader.Dispose() } catch { } } }
        if ($job -ne [IntPtr]::Zero) { try { [MlvVenueBoundedJob]::Close($job) } catch { } }
        if ($jobProof -and $null -ne $started) { try { $native = & $script:VenueDvRunner { Get-DvJobNative }; [void]$native::CloseHandle($started.Handle) } catch { } }
        if ($null -ne $proc) { try { $proc.Dispose() } catch { } }
    }
}

function Invoke-VenueBoundedRead {
    <#
    .SYNOPSIS
    Run one share read (-ScriptText, handed -Argument) on a worker runspace and give up on it after -TimeoutSec: .answered is $false and .error says so. A worker that does not
    answer is ABANDONED, never joined: BeginStop only asks it to stop, and it is never Dispose()d (Dispose() stops a running pipeline SYNCHRONOUSLY and waits for it, so one read
    stuck in the kernel on a dead UNC host would hold the caller for as long as the read lasts and break the bound). The leaked runspace dies with the process.
    .OUTPUTS
    [pscustomobject]@{ answered; value (the script's output as an array); error }
    #>
    # r7 (sol r6 B1): -TimeoutSec keeps its fraction (a caller's exact remainder), so no bound is rounded up past the caller's deadline or down under its minimum
    # r12 (adversary A1 on 7754d16e, sibling :836): -Clock/-EndSec, the caller's fixed end on its own clock. The wait is min(-TimeoutSec, EndSec - Clock), sampled right
    # before it (after the worker started), so time spent creating the worker is never added past the caller's end. No -Clock: -TimeoutSec from the wait, as before.
    # r16 (Grok G22 on #814): -EndIsBoundEnd says -EndSec is the end of -TimeoutSec ITSELF (measured from an earlier start on the caller's clock), not a cap the
    # caller set under it; a wait it shortens is then a plain timeout and the "cut ... short" clause is not printed. Absent: any shortening by -EndSec is named.
    # VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1 (sol r7 A1 on #906): -EndUtc is the caller's ABSOLUTE end. The wait blocks for min(the stopwatch's left, the UTC end's left), clamped at 0,
    # in slices of $script:VenueUtcWaitSliceSec, and re-reads BOTH on every wake: either one past its end ends the wait with no answer (the caller's typed unknown), and an answer seen
    # after either end is never acted on. A UTC left that is not one finite number reads as passed (Get-VenueUtcLeftSec, the clock the consumption guard reads too). Absent: unchanged.
    param([Parameter(Mandatory)][string]$ScriptText, [Parameter(Mandatory)]$Argument, [Parameter(Mandatory)][ValidateRange(1.0, 600.0)][double]$TimeoutSec,
        [Diagnostics.Stopwatch]$Clock = $null, [double]$EndSec = 0, [switch]$EndIsBoundEnd, [DateTime]$EndUtc)
    $hasUtc = $PSBoundParameters.ContainsKey('EndUtc')
    # r28 (sol r27 blocker VENUE-STAGE-NONFINITE-ENDPOINT-ERASES-CAP-1, catalogue B-03, sibling of Get-VenueStagedBuildManifest -CallBudgetEndSec): an -EndSec that is not a
    # finite number is REFUSED, typed, before the worker starts. NaN skipped both the clamp (NaN -lt x is false: the full -TimeoutSec wait) and the late-answer rejection
    # (Elapsed - NaN -gt 0 is false), so an answer past the caller's end was acted on.
    if (-not [double]::IsFinite($EndSec)) { throw "VENUE_BUDGET_ENDPOINT_NONFINITE -EndSec is $($EndSec.ToString([Globalization.CultureInfo]::InvariantCulture)); a budget endpoint that is not a finite number is refused, never read as a wait wider than the caller's end" }
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R3-MERGE-RESIDUE-1 r1 (adversary-55dcf49e.json A3): a caller whose budget is already spent starts NO read. The worker used to be launched first and the
    # clock looked at only afterwards, so a caller descheduled past its end still sent the worker to do the I/O (Test-Path, ReadAllBytes) and merely discarded the answer; the late-answer
    # check below protects the result, never the I/O. Every caller that hands over -Clock/-EndSec (Read-VenueFileBytesBounded, so Get-VenueLegHostLoad's second read, the chain's and the
    # batch's host-load reads, and the staged-manifest reads) gets this one check, so no per-site copy can miss it.
    if ($null -ne $Clock -and ($EndSec - $Clock.Elapsed.TotalSeconds) -le 0) {
        return [pscustomobject]@{ answered = $false; value = @(); error = "no time is left of the caller's budget to start the read (its end passed $([Math]::Round($Clock.Elapsed.TotalSeconds - $EndSec, 2)) s ago); nothing was started" }
    }
    if ($hasUtc -and (Get-VenueUtcLeftSec -DeadlineUtc $EndUtc) -le 0) {
        return [pscustomobject]@{ answered = $false; value = @(); error = "the caller's absolute end had already passed; nothing was started" }
    }
    $ps = [powershell]::Create()
    $abandoned = $false
    try {
        [void]$ps.AddScript($ScriptText)
        [void]$ps.AddArgument($Argument)
        # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R4-NARROW-1 r2 (adversary-6596e055.json A3): the budget is looked at AGAIN right before BeginInvoke. The check above runs before the worker is created and given
        # its script and argument; a caller descheduled during that setup used to resume past its end and still start the I/O. (Disposed unstarted by the finally below.)
        if ($script:VenueTestPreBeginDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPreBeginDelayMs) }
        if ($null -ne $Clock -and ($EndSec - $Clock.Elapsed.TotalSeconds) -le 0) {
            return [pscustomobject]@{ answered = $false; value = @(); error = "no time is left of the caller's budget to start the read (its end passed $([Math]::Round($Clock.Elapsed.TotalSeconds - $EndSec, 2)) s ago, during the worker's setup); nothing was started" }
        }
        if ($hasUtc -and (Get-VenueUtcLeftSec -DeadlineUtc $EndUtc) -le 0) {
            return [pscustomobject]@{ answered = $false; value = @(); error = "the caller's absolute end passed during the worker's setup; nothing was started" }
        }
        $async = $ps.BeginInvoke()
        # adversary-677afe0a.json A1: -TimeoutSec is measured on this clock, started before any sample, so no stall between a sample and the wait is ever granted again
        $waitClock = [Diagnostics.Stopwatch]::StartNew()
        if ($script:VenueTestPreWaitDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPreWaitDelayMs) }
        # r13 (Grok G20 on #814): $endCut = the caller's end, not -TimeoutSec, set the wait (as the nightly's capCut), so the message reports the wait actually given
        $waitSec = $TimeoutSec; $endCut = $false
        if ($null -ne $Clock) { $toEnd = $EndSec - $Clock.Elapsed.TotalSeconds; if ($toEnd -lt $waitSec) { $waitSec = [Math]::Max(0.0, $toEnd); $endCut = $true } }
        if ($script:VenueTestPostWaitSampleDelayMs -gt 0) { $stallMs = $script:VenueTestPostWaitSampleDelayMs; $script:VenueTestPostWaitSampleDelayMs = 0; [Threading.Thread]::Sleep($stallMs) }
        $done = $false; $utcCut = $false
        if (-not $hasUtc -and $null -eq $Clock) { $done = $async.AsyncWaitHandle.WaitOne([TimeSpan]::FromSeconds([Math]::Max(0.0, $TimeoutSec - $waitClock.Elapsed.TotalSeconds))) }
        else {
            # VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1: the wait ends at the earliest of -TimeoutSec (on $waitClock), the caller's end (-EndSec on ITS -Clock) and the UTC end, every one
            # re-read LIVE before every slice (adversary-677afe0a.json A1 and its sibling, the stopwatch-only wait: a remainder sampled once and waited for later was granted again in full
            # after a stall between the two), so a stall or a wall-clock step costs at most one slice
            while ($true) {
                $left = $TimeoutSec - $waitClock.Elapsed.TotalSeconds
                if ($null -ne $Clock) { $left = [Math]::Min($left, $EndSec - $Clock.Elapsed.TotalSeconds) }
                if ($hasUtc) {
                    $utcLeft = Get-VenueUtcLeftSec -DeadlineUtc $EndUtc
                    if ($utcLeft -le 0) { $utcCut = $true; $done = $async.AsyncWaitHandle.WaitOne(0); break }
                    $left = [Math]::Min($left, $utcLeft)
                }
                # an end already passed still looks once (WaitOne(0), as the single wait did): a worker that HAS answered is then judged by the late-answer checks below, and disposed
                if (-not ($left -gt 0)) { $done = $async.AsyncWaitHandle.WaitOne(0); break }
                if ($async.AsyncWaitHandle.WaitOne([TimeSpan]::FromSeconds([Math]::Min($left, $script:VenueUtcWaitSliceSec)))) { $done = $true; break }
            }
        }
        # VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r2 (adversary-48578eab.json A1, and pass-2 ADVISORY A2 on the no-clock path): when the answer was SEEN, on the read's own clock, sampled at the wake
        $seenSec = $waitClock.Elapsed.TotalSeconds
        if (-not $done) {
            $abandoned = $true
            $script:VenueAbandonedReads++
            try { [void]$ps.BeginStop($null, $null) } catch { }
            if ($utcCut) { return [pscustomobject]@{ answered = $false; value = @(); error = "no answer before the caller's absolute end ($([Math]::Round($waitClock.Elapsed.TotalSeconds, 2)) s into the wait)" } }
            return [pscustomobject]@{ answered = $false; value = @()
                error ="no answer in $([Math]::Round($waitSec, 2)) s$(if ($endCut -and -not $EndIsBoundEnd) { " (the call's end cut the $([Math]::Round($TimeoutSec, 2)) s bound short)" })" }
        }
        # r2 (adversary-48578eab.json A1): the read's OWN bound is an end like the caller's. After a stall the last look (WaitOne(0), or the no-clock wait's remainder clamped at 0) can find a
        # worker that finished after -TimeoutSec ran out on $waitClock; that answer is never acted on, on every path (with or without -Clock/-EndSec and -EndUtc). The worker finished, so it is disposed.
        if (($ownLate = $seenSec - $TimeoutSec) -gt 0) {
            return [pscustomobject]@{ answered = $false; value = @(); error = "an answer seen $([Math]::Round($ownLate, 2)) s after the read's own bound ($([Math]::Round($TimeoutSec, 2)) s) is never acted on" }
        }
        # r12 fix iteration (adversary A2 on 09421b77): a caller descheduled past its fixed end finds the worker done and WaitOne(0) true; an answer the caller
        # sees only after -EndSec is never acted on (the worker finished, so it is disposed as usual)
        if ($null -ne $Clock -and ($late = $Clock.Elapsed.TotalSeconds - $EndSec) -gt 0) {
            return [pscustomobject]@{ answered = $false; value = @(); error = "an answer seen $([Math]::Round($late, 2)) s after the call's end is never acted on" }
        }
        # VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1: and on the UTC end too, re-read on the wake that saw the answer. adversary-9bc903a3.json A1: an end the wait already SAW passed ($utcCut)
        # is final, so a later read that recovers (a clock stepped back, one read that threw or answered null) never turns an answer found by that last look into one acted on
        if ($utcCut -or ($hasUtc -and (Get-VenueUtcLeftSec -DeadlineUtc $EndUtc) -le 0)) {
            return [pscustomobject]@{ answered = $false; value = @(); error = "an answer seen after the caller's absolute end is never acted on" }
        }
        [pscustomobject]@{ answered = $true; value = @($ps.EndInvoke($async)); error = $null }
    } catch {
        [pscustomobject]@{ answered = $false; value = @(); error = $_.Exception.Message }
    } finally { if (-not $abandoned) { $ps.Dispose() } }
}

function Read-VenueFileBytesBounded {
    <#
    .SYNOPSIS
    VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-R3-ADV-RESIDUE-1 r2 (adversary-7efea617.json A4): one file's bytes, read on Invoke-VenueBoundedRead's worker and given up on after -TimeoutSec, so a
    path that stopped answering (a dead share, a stalled disk) costs the caller its bound and never an unbounded wait. Returns the byte array; $null when -MissingIsNull and the file
    does not exist. A read that fails or does not answer in time THROWS a message that names the leaf and the reason, so the caller's own catch types it.
    #>
    # pass 2 (adversary-b3d61554.json A1): -Clock / -EndSec are the CALLER's one budget across every read it makes (Get-VenueLegHostLoad starts one Stopwatch and gives both reads the
    # same end), so two reads never each get a fresh bound, the wait is cut to what is left of it, and an answer that arrives after the end is never acted on (Invoke-VenueBoundedRead's
    # own late-answer check). Without them -TimeoutSec alone bounds this one read.
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R4-NARROW-1 r2 (adversary-ac722a96.json A4): -EndUtc is the caller's ABSOLUTE end (Get-VenueLegHostLoad's -CallDeadlineUtc). The worker's own end is the EARLIER of that and
    # the one derived from the stopwatch budget (an instant computed from a remainder on a wall clock that was stepped since the caller sampled it would otherwise land past the caller's end), and a
    # read whose absolute end has already passed on the wall clock starts nothing.
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$TimeoutSec, [switch]$MissingIsNull, [Diagnostics.Stopwatch]$Clock = $null, [double]$EndSec = 0, [DateTime]$EndUtc)
    # (-VenueTestFileReadDelayMs is a test-only seam: the worker sleeps that long first, as a share that answers late does; production leaves it 0)
    # pass 2 (A11): $ErrorActionPreference Stop, so a failed read is a terminating error the bounded read reports (its message names the cause), never an empty answer read as "no file"
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R4-NARROW-1 r2 (adversary-6596e055.json A3): the worker is handed the ABSOLUTE UTC end of this read (the wait it is given: -TimeoutSec, cut to what is left of the caller's
    # -Clock/-EndSec) and refuses to touch the file once it has passed ($script:VenueFileReadWorkerText checks it before the probe and before ReadAllBytes)
    $boundSec = [Math]::Min(600.0, [Math]::Max(1.0, $TimeoutSec))
    # R2-NARROW-1 r2 (adversary-7c5bfe86.json A4, and adversary-baf2e69a.json A1): the monotonic end (the caller's stopwatch, or one started now) handed to the worker beside the UTC tick end is derived from
    # ONE sample of that clock taken here ($entrySec): a remainder measured at one sample and added to a later clock read lands past the real end by however long the caller was descheduled between them
    $workClock = $(if ($null -ne $Clock) { $Clock } else { [Diagnostics.Stopwatch]::StartNew() })
    $entrySec = $workClock.Elapsed.TotalSeconds
    if ($script:VenueTestReadSampleDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestReadSampleDelayMs) }
    $waitSec = $(if ($null -ne $Clock) { [Math]::Min([double]$boundSec, $EndSec - $entrySec) } else { $boundSec })
    $workEndSec = $entrySec + [Math]::Max(0.0, $waitSec)
    $endTicks = [DateTime]::UtcNow.AddSeconds([Math]::Max(0.0, $waitSec)).Ticks
    # VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1 (sol r7 A1 on #906): the absolute end is handed to the bounded read's WAIT too (-EndUtc), so a wall clock stepped past it while the worker is
    # blocked ends the wait at the UTC end, not at the stopwatch's; every read of that end goes through Get-VenueUtcLeftSec (fail closed)
    $utcArgs = @{}
    if ($PSBoundParameters.ContainsKey('EndUtc')) {
        $absoluteEnd = $EndUtc.ToUniversalTime()
        if ((Get-VenueUtcLeftSec -DeadlineUtc $absoluteEnd) -le 0) { throw "the read of '$([IO.Path]::GetFileName($Path))' did not finish: the caller's absolute end had already passed; nothing was started" }
        if ($absoluteEnd.Ticks -lt $endTicks) { $endTicks = $absoluteEnd.Ticks }
        $utcArgs['EndUtc'] = $absoluteEnd
    }
    $workerArg = @{ path = $Path; missingOk = [bool]$MissingIsNull; delayMs = $script:VenueTestFileReadDelayMs; endUtcTicks = $endTicks; clock = $workClock; clockEndSec = $workEndSec }
    if ($script:VenueTestCaptureWorkerArg) { $script:VenueTestLastFileWorkerArg = $workerArg }
    $r = $(if ($null -ne $Clock) { Invoke-VenueBoundedRead -ScriptText $script:VenueFileReadWorkerText -Argument $workerArg -TimeoutSec $boundSec -Clock $Clock -EndSec $EndSec -EndIsBoundEnd @utcArgs }
           else { Invoke-VenueBoundedRead -ScriptText $script:VenueFileReadWorkerText -Argument $workerArg -TimeoutSec $boundSec @utcArgs })
    if (-not $r.answered) { throw "the read of '$([IO.Path]::GetFileName($Path))' did not finish: $($r.error)" }
    # adversary-d10f5241.json A2: an answer is judged against the ABSOLUTE end when it is OBSERVED too, not only before the read starts: the late-answer check inside Invoke-VenueBoundedRead reads the
    # stopwatch alone, so a wall clock stepped (or a caller suspended) inside the read let bytes seen after the caller's UTC deadline be acted on and a leg be counted
    if ($PSBoundParameters.ContainsKey('EndUtc')) {
        if ($script:VenueTestPostReadDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPostReadDelayMs) }
        if ((Get-VenueUtcLeftSec -DeadlineUtc $EndUtc.ToUniversalTime()) -le 0) { throw "the read of '$([IO.Path]::GetFileName($Path))' did not finish: an answer seen after the caller's absolute end is never acted on" }
    }
    $got = @($r.value)
    if ($got.Count -eq 0) {
        if ($MissingIsNull) { return $null }
        throw "the read of '$([IO.Path]::GetFileName($Path))' returned nothing"
    }
    return ,([byte[]]$got[0])
}

function Get-VenueRemoteJobIds {
    <#
    .SYNOPSIS
    The remote job ids a (killed) client printed before it went silent: every `DVE_JOB_ID=<id>` line of its stdout, in order, distinct. A line whose id is not a plain file name
    (the id becomes a file name on the venue share) is kept as an EMPTY string, so the caller knows a job was named that it cannot look up. Nothing printed = no ids.
    #>
    param([string]$Text)
    $ids = [System.Collections.Generic.List[string]]::new()
    foreach ($m in [regex]::Matches([string]$Text, '(?m)^DVE_JOB_ID=([^\r\n]*?)[ \t]*\r?$')) {
        $id = $m.Groups[1].Value
        if ($id -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$') { $id = '' }
        if (-not $ids.Contains($id)) { $ids.Add($id) }
    }
    $ids.ToArray()
}

function Get-VenueRemoteJobState {
    <#
    .SYNOPSIS
    Has every remote job a killed client submitted landed its result on the venue? Read by NAME only (<AgentShare>\outbox\<jobId>.result.json, the file um-run.ps1 waits for;
    the share is never listed), on one bounded worker. A released local claim says nothing about the remote job: FINISHED needs every id's result present, and everything else is
    busy -- NOT_FINISHED (some result absent: queued, running or lost), UNKNOWN (no job id recoverable, an unusable id, or the share did not answer in -TimeoutSec). None of them is idle.
    .OUTPUTS
    [pscustomobject]@{ state (FINISHED | NOT_FINISHED | UNKNOWN); jobIds; pending; error }
    #>
    param([Parameter(Mandatory)][string]$AgentShare, [string[]]$JobId = @(), [ValidateRange(1, 600)][int]$TimeoutSec = 30)
    $ids = @($JobId)
    $out = { param($state, $pending, $err) [pscustomobject]@{ state = $state; jobIds = $ids; pending = @($pending); error = $err } }
    if ($ids.Count -eq 0) { return & $out 'UNKNOWN' @() 'no remote job id recoverable from what the client printed' }
    if (@($ids | Where-Object { $_ -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$' }).Count -gt 0) { return & $out 'UNKNOWN' @() 'a printed remote job id is not a usable file name' }
    $paths = @($ids | ForEach-Object { $AgentShare.TrimEnd('\') + '\outbox\' + $_ + '.result.json' })
    $r = Invoke-VenueBoundedRead -ScriptText '$o = foreach ($p in $args[0]) { Test-Path -LiteralPath $p -PathType Leaf }; $o' -Argument $paths -TimeoutSec $TimeoutSec
    if (-not $r.answered) { return & $out 'UNKNOWN' @() $r.error }
    $landed = @($r.value | ForEach-Object { [bool]$_ })
    if ($landed.Count -ne $ids.Count) { return & $out 'UNKNOWN' @() "the share answered $($landed.Count) of $($ids.Count) reads" }
    $pending = @(for ($i = 0; $i -lt $ids.Count; $i++) { if (-not $landed[$i]) { $ids[$i] } })
    if ($pending.Count -eq 0) { return & $out 'FINISHED' @() $null }
    & $out 'NOT_FINISHED' $pending $null
}

function Get-VenueJobResult {
    <#
    .SYNOPSIS
    One venue job's result.json, read by NAME (<AgentShare>\outbox\<JobId>.result.json; the share is never listed) on one bounded worker (BACHELOR-LEASE-BATCH-LEGS-1: the
    batch runner reads a leg's admission from it, to prove the leg ran on the batch's lease).
    .OUTPUTS
    [pscustomobject]@{ state (FOUND | ABSENT | UNKNOWN); result (the parsed result when FOUND); error }
    #>
    param([Parameter(Mandatory)][string]$AgentShare, [string]$JobId = '', [ValidateRange(1, 600)][int]$TimeoutSec = 30)
    if ($JobId -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$') { return [pscustomobject]@{ state = 'UNKNOWN'; result = $null; error = 'no usable job id' } }
    $path = $AgentShare.TrimEnd('\') + '\outbox\' + $JobId + '.result.json'
    $r = Invoke-VenueBoundedRead -ScriptText 'if (Test-Path -LiteralPath $args[0] -PathType Leaf) { [IO.File]::ReadAllText($args[0]) } else { "<ABSENT>" }' -Argument $path -TimeoutSec $TimeoutSec
    if (-not $r.answered) { return [pscustomobject]@{ state = 'UNKNOWN'; result = $null; error = $r.error } }
    $text = [string](@($r.value) -join "`n")
    if ($text -ceq '<ABSENT>') { return [pscustomobject]@{ state = 'ABSENT'; result = $null; error = $null } }
    try { return [pscustomobject]@{ state = 'FOUND'; result = (ConvertFrom-VenueJsonRawIdentity -Text $text); error = $null } }
    catch { return [pscustomobject]@{ state = 'UNKNOWN'; result = $null; error = "result.json does not parse: $($_.Exception.Message)" } }
}

function Request-VenueJobCancel {
    <#
    .SYNOPSIS
    Ask the venue agent to cancel one job (BACHELOR-LEASE-BATCH-LEGS-1 r3): <AgentShare>\cancel\<JobId>.cancel, the agent's cooperative cancel request (ultra-magnus-agent.ps1
    header). Created with FileMode.CreateNew, so it never replaces a file, on one bounded worker, then checked by name. The agent reads it at the top of every loop of its
    admission gate (before any lease request), again after admission and before launch, and every slice of a running job. The cancel folder is the agent's: it is never created here.
    .OUTPUTS
    [pscustomobject]@{ state (REQUESTED | UNKNOWN); path; error }
    #>
    param([Parameter(Mandatory)][string]$AgentShare, [string]$JobId = '', [ValidateRange(1, 600)][int]$TimeoutSec = 30)
    if ($JobId -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$') { return [pscustomobject]@{ state = 'UNKNOWN'; path = $null; error = 'no usable job id' } }
    $path = $AgentShare.TrimEnd('\') + '\cancel\' + $JobId + '.cancel'
    $write = @'
$p = $args[0]
if (-not (Test-Path -LiteralPath (Split-Path -Parent $p) -PathType Container)) { '<NO_CANCEL_DIR>'; return }
if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
    try { $fs = [IO.File]::Open($p, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None); try { $bytes = [Text.Encoding]::ASCII.GetBytes('cancel'); $fs.Write($bytes, 0, $bytes.Length) } finally { $fs.Dispose() } } catch [IO.IOException] { }
}
if (Test-Path -LiteralPath $p -PathType Leaf) { '<PRESENT>' } else { '<ABSENT>' }
'@
    $r = Invoke-VenueBoundedRead -ScriptText $write -Argument $path -TimeoutSec $TimeoutSec
    if (-not $r.answered) { return [pscustomobject]@{ state = 'UNKNOWN'; path = $path; error = $r.error } }
    $said = [string](@($r.value) -join '')
    if ($said -ceq '<PRESENT>') { return [pscustomobject]@{ state = 'REQUESTED'; path = $path; error = $null } }
    [pscustomobject]@{ state = 'UNKNOWN'; path = $path; error = $(if ($said -ceq '<NO_CANCEL_DIR>') { 'the agent share has no cancel folder' } else { 'the cancel file is not there after the write' }) }
}

# BACHELOR-LEASE-BATCH-LEGS-1 r5. KEEPERS: an in-process worker runspace that runs one step every -EverySec while its owner lives, so a renewal goes on while the
# owner's own thread is blocked (in um-run.ps1, a by-name wait, a leg). It dies with the owner's process, which is the point: what it renews then lapses.
$script:VenueKeeperLoop = @'
param($S, $Body, $A, $Module)
Import-Module $Module -DisableNameChecking
$step = [scriptblock]::Create($Body)
while (-not $S.stop -and -not $S.done) {
    $until = [DateTime]::UtcNow.AddSeconds($S.everySec)
    while (-not $S.stop -and [DateTime]::UtcNow -lt $until) { Start-Sleep -Milliseconds 100 }
    if ($S.stop) { break }
    try { $S.last = [string](& $step $A $S); $S.ok++ } catch { $S.errors++; $S.lastError = ($_.Exception.Message -replace '\s+', ' ') }
    $S.runs++
}
'@

function Start-VenueKeeper {
    # One keeper: runs -StepText (param($A, $S); this module is imported) every -EverySec, the first one -EverySec from now, until Stop-VenueKeeper or until a step
    # sets $S.done. $S is a synchronized
    # hashtable: runs, ok, errors, last, lastError, plus whatever the step keeps there.
    param([Parameter(Mandatory)][string]$StepText, $Argument = $null, [Parameter(Mandatory)][ValidateRange(1, 3600)][int]$EverySec, [hashtable]$State = @{})
    $s = [hashtable]::Synchronized(@{ stop = $false; done = $false; everySec = $EverySec; runs = 0; ok = 0; errors = 0; last = $null; lastError = $null })
    foreach ($k in $State.Keys) { $s[$k] = $State[$k] }
    $ps = [powershell]::Create()
    [void]$ps.AddScript($script:VenueKeeperLoop).AddArgument($s).AddArgument($StepText).AddArgument($Argument).AddArgument((Join-Path $PSScriptRoot 'VenueChain.psm1'))
    [pscustomobject]@{ ps = $ps; async = $ps.BeginInvoke(); state = $s }
}

function Stop-VenueKeeper {
    # Stops a keeper and waits up to -TimeoutSec for its step to finish. A step that does not finish (a share write stuck on a dead host) is ABANDONED as
    # Invoke-VenueBoundedRead abandons a read: never Dispose()d, counted, so Complete-VenueProcess ends the process. Returns $true when it stopped in time.
    param($Keeper, [ValidateRange(1, 600)][int]$TimeoutSec = 15)
    if ($null -eq $Keeper) { return $true }
    $Keeper.state.stop = $true
    if ($Keeper.async.AsyncWaitHandle.WaitOne([TimeSpan]::FromSeconds($TimeoutSec))) {
        try { [void]$Keeper.ps.EndInvoke($Keeper.async) } catch { }
        $Keeper.ps.Dispose()
        return $true
    }
    $script:VenueAbandonedReads++
    try { [void]$Keeper.ps.BeginStop($null, $null) } catch { }
    $false
}

function Start-VenueClaimKeeper {
    <#
    .SYNOPSIS
    r5 (dot 242171b3 B1): renew the venue claim (Update-VenueClaim) every -RenewSec while the owner lives, so a wait longer than -TtlSec (a foreign-refusal wait for the
    lease, a by-name wait, the legs) never lets Get-VenueClaimStaleReason call a live owner's claim expired. A claim found NOT_OURS or ABSENT is lost: renewing stops.
    #>
    param([Parameter(Mandatory)][string]$Venue, [Parameter(Mandatory)][string]$Nonce, [ValidateRange(60, 86400)][int]$TtlSec = 10800, [ValidateRange(1, 3600)][int]$RenewSec = 600, [string]$ClaimDir = '')
    $step = @'
param($A, $S)
$r = Update-VenueClaim -Venue $A.venue -Nonce $A.nonce -TtlSec $A.ttlSec -ClaimDir $A.claimDir
if ($r.state -ceq 'RENEWED') { $S.renews++; $S.expiresUtc = $r.expiresUtc }
elseif ($r.state -ceq 'NOT_OURS' -or $r.state -ceq 'ABSENT') { $S.lost = $r.state; $S.done = $true }
$r.state
'@
    Start-VenueKeeper -StepText $step -Argument ([pscustomobject]@{ venue = $Venue; nonce = $Nonce; ttlSec = $TtlSec; claimDir = $ClaimDir }) -EverySec $RenewSec -State @{ renews = 0; expiresUtc = $null; lost = $null; renewSec = $RenewSec; ttlSec = $TtlSec }
}

function Get-VenueClaimKeeperLoss {
    <#
    .SYNOPSIS
    r5b (Grok G1, 6389240991): is a claim held under Start-VenueClaimKeeper still the holder's? $null while it is. Lost when the keeper found it NOT_OURS or ABSENT, or
    when the last good expiry has passed (the keeper's last renewal, else -ClaimExpiresUtc, the expiry the claim was taken with; an unreadable one counts as passed):
    renewals that keep coming back BUSY or throwing leave the claim to expire. Returns @{ reason (NOT_OURS | ABSENT | EXPIRED); lastGoodExpiresUtc; detail }.
    #>
    param([Parameter(Mandatory)]$Keeper, $ClaimExpiresUtc = $null, $NowUtc = $null)
    $s = $Keeper.state
    $exp = ConvertTo-VenueUtc $(if ($s.expiresUtc) { $s.expiresUtc } else { $ClaimExpiresUtc })
    $why = $(if ($s.lost) { [string]$s.lost } elseif ($null -eq $exp -or (Resolve-VenueNow $NowUtc) -ge $exp) { 'EXPIRED' } else { $null })
    if ($null -eq $why) { return $null }
    $expText = $(if ($null -ne $exp) { $exp.ToString('o') } else { 'UNKNOWN' })
    [pscustomobject]@{ reason = $why; lastGoodExpiresUtc = $(if ($null -ne $exp) { $expText }); detail = "claim=$why lastGoodExpiresUtc=$expText renews=$($s.renews) errors=$($s.errors) lastRenew=$($s.last)$(if ($s.lastError) { " lastError=$($s.lastError)" })" }
}

# r5 (sol B1, the runner side of LEASE-BATCH-OPEN-RUNNER-LIVENESS-1 #663): the open's runner-liveness sidecar, <AgentShare>\notafter\<jobId>.json, in exactly the shape
# the agent's Read-JobNotAfterSidecar / Get-JobNotAfterVerdict read (schema mlv-app/job-notafter-sidecar/v1, an object root, UTF-8, under 4096 bytes). Written to a tmp
# name beside it and moved over it in one replacing rename (the agent reads with FileShare ReadWrite|Delete, so the rename never waits on a read). The notafter folder
# is the agent's: it is never created here.
$script:LivenessWriteText = @'
param($A)
$dir = Split-Path -Parent $A.path
if (-not (Test-Path -LiteralPath $dir -PathType Container)) { '<NO_NOTAFTER_DIR>'; return }
$tmp = $A.path + '.' + [guid]::NewGuid().ToString('N') + '.tmp'
# r5b: '<WRITTEN>' only after both calls returned. A .NET exception is statement-terminating, so try/finally alone ran on past a denied write and said WRITTEN.
try {
    [IO.File]::WriteAllText($tmp, $A.json, [Text.UTF8Encoding]::new($false))
    [IO.File]::Move($tmp, $A.path, $true)
    '<WRITTEN>'
} catch { '<WRITE_FAILED> ' + ($_.Exception.Message -replace '\s+', ' ') } finally { if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue } }
'@

function New-VenueJobLivenessWrite {
    # The argument for one sidecar write: path and JSON text for -JobId alive until -AliveUntilUtc, write number -Seq.
    param([Parameter(Mandatory)][string]$AgentShare, [Parameter(Mandatory)][string]$JobId, [Parameter(Mandatory)][DateTime]$AliveUntilUtc, [long]$Seq = 1)
    $json = [ordered]@{ schema = 'mlv-app/job-notafter-sidecar/v1'; jobId = $JobId; aliveUntilUtc = $AliveUntilUtc.ToUniversalTime().ToString('o'); writtenUtc = [DateTime]::UtcNow.ToString('o')
        seq = $Seq; writerPid = $PID; writerHost = [string]$env:COMPUTERNAME } | ConvertTo-Json -Compress
    [pscustomobject]@{ path = ($AgentShare.TrimEnd('\') + '\notafter\' + $JobId + '.json'); json = $json }
}

function Write-VenueJobLiveness {
    <#
    .SYNOPSIS
    One sidecar write on a bounded worker (the owner's thread is never held by a dead share). Returns @{ state (WRITTEN | NO_NOTAFTER_DIR | UNKNOWN); path; aliveUntilUtc; error }.
    #>
    param([Parameter(Mandatory)][string]$AgentShare, [string]$JobId = '', [Parameter(Mandatory)][DateTime]$AliveUntilUtc, [long]$Seq = 1, [ValidateRange(1, 600)][int]$TimeoutSec = 30)
    if ($JobId -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$') { return [pscustomobject]@{ state = 'UNKNOWN'; path = $null; aliveUntilUtc = $null; error = 'no usable job id' } }
    $w = New-VenueJobLivenessWrite -AgentShare $AgentShare -JobId $JobId -AliveUntilUtc $AliveUntilUtc -Seq $Seq
    $r = Invoke-VenueBoundedRead -ScriptText $script:LivenessWriteText -Argument $w -TimeoutSec $TimeoutSec
    $said = [string](@($r.value) -join '')
    $state = $(if (-not $r.answered) { 'UNKNOWN' } elseif ($said -ceq '<WRITTEN>') { 'WRITTEN' } elseif ($said -ceq '<NO_NOTAFTER_DIR>') { 'NO_NOTAFTER_DIR' } else { 'UNKNOWN' })
    [pscustomobject]@{ state = $state; path = $w.path; aliveUntilUtc = $AliveUntilUtc.ToUniversalTime().ToString('o'); error = $(if ($state -ceq 'NO_NOTAFTER_DIR') { 'the agent share has no notafter folder' } elseif ($said -clike '<WRITE_FAILED>*') { $said.Substring(15) } else { $r.error }) }
}

# r6 (LEASE-BATCH-SIDECAR-READBACK-1, Grok G2 on #633): WRITTEN only says the write call returned. The sidecar is read back with the AGENT's own reader and verdict
# (Read-JobNotAfterSidecar + Get-JobNotAfterVerdict, lifted by AST from ultra-magnus-agent.ps1, never a second parser), so a file the agent would read as absent,
# unreadable, not an object, the wrong schema or job, without a parseable aliveUntilUtc, or already lapsed is caught before the open is submitted.
$script:LivenessReadbackText = @'
param($A)
foreach ($t in $A.functions) { . ([scriptblock]::Create($t)) }
$notAfterDir = $A.dir
$v = Get-JobNotAfterVerdict -Metadata ([pscustomobject]@{ notAfterUtc = $A.notAfterUtc }) -Sidecar (Read-JobNotAfterSidecar -JobId $A.jobId)
[ordered]@{ state = $v.state; livenessState = $v.livenessState; livenessUntilUtc = $v.livenessUntilUtc; why = $v.why } | ConvertTo-Json -Compress
'@

function Test-VenueJobLivenessReadback {
    <#
    .SYNOPSIS
    Read the job's sidecar back from the agent share on a bounded worker and judge it with the agent's own functions. Returns @{ live; state; livenessState; livenessUntilUtc; why; error; agentScriptSha256 }.
    live is true only when the agent's verdict calls the sidecar live and the job still open (or unbounded); anything else, including a worker that does not answer or an
    agent script whose functions cannot be lifted, is not live (fail closed). A live sidecar with state 'passed' means the job's own notAfterUtc has passed (the deadline
    crossed): the caller types that DEADLINE, not a liveness failure.
    #>
    param([Parameter(Mandatory)][string]$AgentShare, [Parameter(Mandatory)][string]$JobId, [string]$NotAfterUtc = '', [string]$AgentScript = '', [ValidateRange(1, 600)][int]$TimeoutSec = 30)
    # r2: agentScriptSha256 is the hash of the checkout's agent script the parser was lifted from, so a later drift between the checkout and the deployed agent shows in the receipt.
    $sha = $null
    $no = { param($why) [pscustomobject]@{ live = $false; state = 'UNKNOWN'; livenessState = 'UNKNOWN'; livenessUntilUtc = $null; why = $why; error = $why; agentScriptSha256 = $sha } }
    # r3 (Dot B1 on 46768a21): a hash or read that throws after Test-Path succeeded (the script locked or vanished) is a not-live answer like any other. It never
    # reaches the runner as an exception, which the runner's cleanup would read as a sent open.
    try {
        if (-not $AgentScript) { $AgentScript = Join-Path $PSScriptRoot '..\bachelor\ultra-magnus-agent.ps1' }
        if (-not (Test-Path -LiteralPath $AgentScript -PathType Leaf)) { return & $no "the agent script is not at $AgentScript" }
        $sha = (Get-FileHash -LiteralPath $AgentScript -Algorithm SHA256).Hash.ToLowerInvariant()
        $ast = [System.Management.Automation.Language.Parser]::ParseFile($AgentScript, [ref]$null, [ref]$null)
        $fns = @(foreach ($n in 'Get-JobNotAfterVerdict', 'Read-JobNotAfterSidecar') {
            $f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq $n }, $true)
            if ($null -ne $f) { $f.Extent.Text }
        })
        if ($fns.Count -ne 2) { return & $no 'the agent script does not define both Get-JobNotAfterVerdict and Read-JobNotAfterSidecar' }
        $arg = [pscustomobject]@{ functions = $fns; dir = ($AgentShare.TrimEnd('\') + '\notafter'); jobId = $JobId; notAfterUtc = $NotAfterUtc }
        $r = Invoke-VenueBoundedRead -ScriptText $script:LivenessReadbackText -Argument $arg -TimeoutSec $TimeoutSec
        if (-not $r.answered) { return & $no "read-back: $($r.error)" }
        $v = try { [string](@($r.value) -join '') | ConvertFrom-Json -ErrorAction Stop } catch { $null }
        if ($null -eq $v -or $null -eq $v.livenessState) { return & $no "read-back gave no verdict: $([string](@($r.value) -join ''))" }
        [pscustomobject]@{ live = ([string]$v.livenessState -ceq 'live' -and [string]$v.state -cin @('open', 'none')); state = [string]$v.state; livenessState = [string]$v.livenessState; livenessUntilUtc = $v.livenessUntilUtc; why = [string]$v.why; error = $null; agentScriptSha256 = $sha }
    } catch { return & $no "read-back threw: $($_.Exception.Message -replace '\s+', ' ')" }
}

function Start-VenueJobLiveness {
    <#
    .SYNOPSIS
    r5: while the caller owns a submitted job, keep its runner-liveness sidecar -WindowSec ahead: one write now (bounded), then a keeper rewrites it every -RenewSec
    (seq 2, 3, ...). The keeper dies with the caller's process, so a runner killed early stops renewing and the agent ends the job's gate wait, and releases a pending
    or just-active lease, once aliveUntilUtc passes (#663). Stop it with Stop-VenueJobLiveness.
    #>
    param([Parameter(Mandatory)][string]$AgentShare, [Parameter(Mandatory)][string]$JobId, [ValidateRange(5, 1800)][int]$WindowSec = 120, [ValidateRange(1, 600)][int]$RenewSec = 30)
    $first = Write-VenueJobLiveness -AgentShare $AgentShare -JobId $JobId -AliveUntilUtc ([DateTime]::UtcNow.AddSeconds($WindowSec)) -Seq 1
    $step = @'
param($A, $S)
$S.seq++
$until = [DateTime]::UtcNow.AddSeconds($A.windowSec)
$w = New-VenueJobLivenessWrite -AgentShare $A.share -JobId $A.jobId -AliveUntilUtc $until -Seq $S.seq
$said = [string](@(& ([scriptblock]::Create($A.writeText)) $w) -join '')
if ($said -ceq '<WRITTEN>') { $S.writes++; $S.aliveUntilUtc = $until.ToString('o') } else { $S.writeFailures++ }
$said
'@
    $arg = [pscustomobject]@{ share = $AgentShare; jobId = $JobId; windowSec = $WindowSec; writeText = $script:LivenessWriteText }
    $k = Start-VenueKeeper -StepText $step -Argument $arg -EverySec $RenewSec -State @{ seq = 1; writes = $(if ($first.state -ceq 'WRITTEN') { 1 } else { 0 }); writeFailures = $(if ($first.state -ceq 'WRITTEN') { 0 } else { 1 })
        aliveUntilUtc = $(if ($first.state -ceq 'WRITTEN') { $first.aliveUntilUtc } else { $null }); windowSec = $WindowSec; renewSec = $RenewSec }
    $k | Add-Member -NotePropertyName first -NotePropertyValue $first -PassThru | Add-Member -NotePropertyName jobId -NotePropertyValue $JobId -PassThru | Add-Member -NotePropertyName share -NotePropertyValue $AgentShare -PassThru
}

function Stop-VenueJobLiveness {
    <#
    .SYNOPSIS
    r5: the caller no longer owns the job, so the sidecar stops being renewed. -Remove deletes it (the job's result is in hand: the agent will not read it again);
    otherwise it is rewritten lapsed (aliveUntilUtc = now), so an agent still holding the job ends it at its next check, and left for the agent to read (it never
    deletes one). Idempotent. Returns @{ end (REMOVED | ABSENT | LAPSED | UNKNOWN | NONE); writes; writeFailures; lastSeq; lastAliveUntilUtc; stoppedInTime; error }.
    #>
    param($Liveness, [switch]$Remove)
    if ($null -eq $Liveness) { return [pscustomobject]@{ end = 'NONE'; writes = 0; writeFailures = 0; lastSeq = $null; lastAliveUntilUtc = $null; stoppedInTime = $true; error = $null } }
    if ($null -ne $Liveness.PSObject.Properties['stopped']) { return $Liveness.stopped }
    $inTime = Stop-VenueKeeper -Keeper $Liveness
    $s = $Liveness.state
    $end = 'UNKNOWN'; $err = $null
    if ($Remove) {
        $path = $Liveness.share.TrimEnd('\') + '\notafter\' + $Liveness.jobId + '.json'
        $r = Invoke-VenueBoundedRead -ScriptText 'if (Test-Path -LiteralPath $args[0] -PathType Leaf) { Remove-Item -LiteralPath $args[0] -Force; if (Test-Path -LiteralPath $args[0]) { "<PRESENT>" } else { "<REMOVED>" } } else { "<ABSENT>" }' -Argument $path -TimeoutSec 30
        $said = [string](@($r.value) -join '')
        $end = $(if ($said -ceq '<REMOVED>') { 'REMOVED' } elseif ($said -ceq '<ABSENT>') { 'ABSENT' } else { 'UNKNOWN' }); $err = $r.error
    } else {
        $w = Write-VenueJobLiveness -AgentShare $Liveness.share -JobId $Liveness.jobId -AliveUntilUtc ([DateTime]::UtcNow) -Seq ([long]$s.seq + 1)
        $end = $(if ($w.state -ceq 'WRITTEN') { 'LAPSED' } else { 'UNKNOWN' }); $err = $w.error
    }
    $out = [pscustomobject]@{ end = $end; writes = $s.writes; writeFailures = $s.writeFailures; lastSeq = $s.seq; lastAliveUntilUtc = $s.aliveUntilUtc; stoppedInTime = $inTime; error = $err }
    $Liveness | Add-Member -NotePropertyName stopped -NotePropertyValue $out -Force
    $out
}

function Read-VenueJsonObjectLine([string]$Line) {
    # LEASE-BATCH-IDLE-END-UNSEEN-1 r7 (adversary-065db820.json A2): one JSONL line as ONE JSON object, or $null. A line that is an array ([null,{..}]) reached the readers below
    # as a collection, and member enumeration answered .token/.leaseId/.endReason from the object inside it; ConvertFrom-Json also unrolls [{..}] and [[{..}]] to that object,
    # so the TEXT must open with '{' and the parse must be one PSCustomObject.
    if ([string]::IsNullOrWhiteSpace($Line) -or -not $Line.TrimStart().StartsWith('{')) { return $null }
    $o = try { ConvertFrom-VenueJsonRawIdentity -Text $Line } catch { $null }
    if ($o -is [System.Management.Automation.PSCustomObject]) { return $o }
    $null
}

function Read-VenueLeaseBatchReceipt {
    <#
    .SYNOPSIS
    The venue agent's own receipt for one batch lease (ultra-magnus-agent.ps1 lease-batch item 5): the line of <AgentShare>\logs\lease-batch-<Token>.jsonl whose token is
    -Token AND whose leaseId is -LeaseId (both scalar strings, ordinal), read by NAME on one bounded worker. A line with a missing, non-string or other token is never this batch's.
    .OUTPUTS
    [pscustomobject]@{ state (FOUND | ABSENT | UNKNOWN); record; error }
    #>
    param([Parameter(Mandatory)][string]$AgentShare, [Parameter(Mandatory)][ValidatePattern('^[0-9a-f]{12}$')][string]$Token, [string]$LeaseId = '', [ValidateRange(1, 600)][int]$TimeoutSec = 30)
    $path = $AgentShare.TrimEnd('\') + '\logs\lease-batch-' + $Token + '.jsonl'
    $r = Invoke-VenueBoundedRead -ScriptText 'if (Test-Path -LiteralPath $args[0] -PathType Leaf) { [IO.File]::ReadAllLines($args[0]) } else { "<ABSENT>" }' -Argument $path -TimeoutSec $TimeoutSec
    if (-not $r.answered) { return [pscustomobject]@{ state = 'UNKNOWN'; record = $null; error = $r.error } }
    $lines = @($r.value | ForEach-Object { [string]$_ } | Where-Object { $_ })
    if ($lines.Count -eq 1 -and $lines[0] -ceq '<ABSENT>') { return [pscustomobject]@{ state = 'ABSENT'; record = $null; error = $null } }
    foreach ($line in $lines) {
        $rec = Read-VenueJsonObjectLine $line
        # r12 (adversary r11 A2): ordinal on the exact lease id (-ceq is culture-aware); an empty or whitespace-only -LeaseId names no lease, so it matches no line
        # r2 (sol key r1 BLOCKER, PR 817): the line must also be THIS token's, a scalar string compared ordinally, so a foreign or token-less line neither answers nor hides the agent's own
        if ($null -ne $rec -and -not [string]::IsNullOrWhiteSpace($LeaseId) -and $rec.token -is [string] -and [string]::Equals($rec.token, $Token, [StringComparison]::Ordinal) -and
            $rec.leaseId -is [string] -and [string]::Equals($rec.leaseId, $LeaseId, [StringComparison]::Ordinal)) { return [pscustomobject]@{ state = 'FOUND'; record = $rec; error = $null } }
    }
    [pscustomobject]@{ state = 'ABSENT'; record = $null; error = "no line for lease $LeaseId among $($lines.Count)" }
}

function Get-VenueInterleavedLegPlan {
    <#
    .SYNOPSIS
    LEASE-BATCH-MULTI-BUILD-1: a lease-batch leg plan with its arms INTERLEAVED (A B A B ...) instead of run in blocks, so lease position and venue heat fall on
    every arm alike. Arms are taken in order of first appearance, one leg each per round, each arm's legs keeping their own order; an arm with more legs than the
    others runs its remainder at the end (A A A B -> A B A A). Every item is returned once; nothing is added or dropped.
    .OUTPUTS
    The -Items objects, reordered.
    #>
    param([Parameter(Mandatory)][AllowEmptyCollection()][object[]]$Items)
    # An arm label is case-sensitive (the plan validates it with -cnotmatch, so A and a are two labels): an [ordered]@{} would key them case-insensitively and merge them.
    $queues = [System.Collections.Generic.Dictionary[string, System.Collections.Generic.Queue[object]]]::new([StringComparer]::Ordinal)
    $armOrder = [System.Collections.Generic.List[string]]::new()
    foreach ($it in $Items) {
        $arm = [string]$it.arm
        if (-not $queues.ContainsKey($arm)) { $queues[$arm] = [System.Collections.Generic.Queue[object]]::new(); $armOrder.Add($arm) }
        $queues[$arm].Enqueue($it)
    }
    $left = $Items.Count
    while ($left -gt 0) {
        # the comma keeps an array-valued item ONE output object (a bare Dequeue() result would be enumerated into its elements)
        foreach ($arm in $armOrder) { $q = $queues[$arm]; if ($q.Count -gt 0) { , $q.Dequeue(); $left-- } }
    }
}

function Get-VenueLegPreLoadSample {
    <#
    .SYNOPSIS
    The leg's own pre-load sample, read ONCE from the run's summary.json, never from the receipt file. Invoke-VenueLeg writes the receipt as
    <root>\<card>\<legId>\<venue>\<receiptId>.json and the run evidence to <parent of root>\evidence\<receiptId>. Returns { mean; countableWithoutVerdict }:
    mean is cpuQuiescence.timeMeanPercent ($null when absent; the same value Get-VenueLegPreLoadMean has always returned), and countableWithoutVerdict says whether
    a leg classed by that mean may be counted with an outcome that is no verdict (Test-VenueLegTerminalSampleCountable). BACHELOR-QUIET-PRELOAD-UNKNOWN-1 r2
    (adversary A1/A2/A4 on 682bf7e7): both come from the same bytes, so nothing re-reads the file after the class is formed -- a summary replaced, moved, truncated
    or stalled after this read changes neither. countableWithoutVerdict is $true only for a single JSON object whose result is absent or a string that is not
    PRESENTMON_UNAVAILABLE; a root that is no object (an array at any depth), a result that is not a plain string, an empty, missing or unreadable summary is $false
    (fail closed).
    r2 fix 1 (adversary A1/A2 on 0e2657ae): the summary is judged only as the bytes the leg's receipt bound. -ExpectReceiptSha256 is the sha256 the leg child
    published for its receipt (DVE_RECEIPT_SHA256, the same value Get-VenueLegHostLoad binds); when it is given, the receipt read here must be those bytes ('' or
    another hash: $false). A receipt that repeats a member or is no JSON object is $false. A receipt that carries evidence.summaryJsonSha256 (every real receipt
    does: DualVenueRunner.psm1 builds the member, the dual-venue leg runner fills it) binds the summary: its value must be 64 hex digits equal to the sha256 of the summary
    bytes read here, or $false (a summary changed after publication, or a binding that is null). A summary that repeats a member anywhere is $false
    (ConvertFrom-Json keeps the last of two). The mean is unchanged by all of this (its callers' values stay what they were).
    r2 fix 2 (adversary A1/A2/A3 on 5bd81413): the job's own RESULT token (evidence\um-run.json, bound by evidence.umRunJsonSha256) must not be
    PRESENTMON_UNAVAILABLE either; a summary provably not the bytes its receipt bound has NO mean (A3: a FAIL leg's mean edited after publication); the receipt and
    um-run.json reads share one budget, min(-ReadTimeoutSec, seconds to -CallDeadlineUtc), and under 1 s are not started (the sample may then not count without a
    verdict). The details are Test-VenueLegSummaryBoundByReceipt's.
    #>
    param([string]$ReceiptPath, [AllowNull()][AllowEmptyString()][string]$ExpectReceiptSha256, [double]$ReadTimeoutSec = 20.0, [DateTime]$CallDeadlineUtc)
    $mean = $null; $countable = $false; $unverifiedQuiet = $false
    try {
        if ($ReceiptPath) {
            $root = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $ReceiptPath)))
            $evidence = Join-Path (Join-Path (Split-Path -Parent $root) 'evidence') ([IO.Path]::GetFileNameWithoutExtension($ReceiptPath))
            # A playback leg publishes <evidence>\<receiptId>\summary.json; an export leg publishes <evidence>\<receiptId>\export\summary.json (EXPORT-VENUE-LEG-1 r3: the
            # first venue proof read UNKNOWN because only the first was looked at). The first that exists is read.
            $summary = $null
            foreach ($candidate in @((Join-Path $evidence 'summary.json'), (Join-Path (Join-Path $evidence 'export') 'summary.json'))) {
                if (Test-Path -LiteralPath $candidate -PathType Leaf) { $summary = $candidate; break }
            }
            if ($null -ne $summary) {
                $bytes = [IO.File]::ReadAllBytes($summary)
                # decoded as File.ReadAllText decodes (BOM detection, UTF-8 otherwise), so the mean is read from the same text as before
                $text = [IO.StreamReader]::new([IO.MemoryStream]::new($bytes), [Text.Encoding]::UTF8, $true).ReadToEnd()
                try {
                    # the mean exactly as it was always read (the enumerating parse and member access), so no other caller's value changes
                    $q = ($text | ConvertFrom-Json).cpuQuiescence
                    if ($null -ne $q -and $null -ne $q.timeMeanPercent) { $mean = [double]$q.timeMeanPercent }
                } catch { $mean = $null }
                $rawMean = $mean
                try {
                    $bindArgs = @{ ReceiptPath = $ReceiptPath; SummaryBytes = $bytes; ExpectReceiptSha256 = $ExpectReceiptSha256; CheckReceiptSha = $PSBoundParameters.ContainsKey('ExpectReceiptSha256'); ReadTimeoutSec = $ReadTimeoutSec }
                    if ($PSBoundParameters.ContainsKey('CallDeadlineUtc')) { $bindArgs['CallDeadlineUtc'] = $CallDeadlineUtc }
                    $binding = Test-VenueLegSummaryBoundByReceipt @bindArgs
                    # r2 fix 2 (adversary A3 on 5bd81413): a summary that is provably not the bytes its receipt bound has no mean at all (UNKNOWN), whatever the outcome.
                    # r2 fix 3 (adversary A1 on 8c2d9440): with a published receipt sha to verify against, the mean is kept ONLY when the receipt was read and verified
                    # (a read that failed, timed out or had no budget is no verification); with no published sha the mean stays as it always was (the host-load read
                    # refuses such a leg anyway).
                    $verifyRequired = $PSBoundParameters.ContainsKey('ExpectReceiptSha256') -and -not [string]::IsNullOrEmpty($ExpectReceiptSha256)
                    if ($binding.summaryTampered -or ($verifyRequired -and -not $binding.summaryVerified)) {
                        $unverifiedQuiet = ($null -ne $rawMean -and $rawMean -le 30.0)
                        $mean = $null
                    }
                    if ($binding.countableOk -and -not (Find-VenueJsonDuplicateMember -Text $text -All)) {
                        # the shape from the SAME text, its root not unwrapped (-NoEnumerate): exactly one object, and its result absent or one plain string
                        $doc = ConvertFrom-Json -InputObject $text -NoEnumerate
                        if ($doc -is [System.Management.Automation.PSCustomObject]) {
                            $r = $doc.PSObject.Properties['result']
                            if ($null -eq $r) { $countable = $true }
                            elseif ($r.Value -is [string]) { $countable = -not [string]::Equals($r.Value.Trim(), 'PRESENTMON_UNAVAILABLE', [StringComparison]::OrdinalIgnoreCase) }
                        }
                    }
                } catch { $countable = $false }
            }
        }
    } catch { $mean = $null; $countable = $false; $unverifiedQuiet = $false }
    [pscustomobject]@{ mean = $mean; countableWithoutVerdict = [bool]$countable; unverifiedQuiet = [bool]$unverifiedQuiet }
}

function Test-VenueLegSummaryBoundByReceipt {
    # BACHELOR-QUIET-PRELOAD-UNKNOWN-1 r2 (adversary A1/A2 on 0e2657ae; A1/A2/A3 on 5bd81413): are these summary bytes the ones the leg's receipt bound, and may a
    # sample from them count without a verdict? Returns { countableOk; summaryTampered }.
    # countableOk: the receipt is the published bytes (when -CheckReceiptSha: '' or another hash is no), one duplicate-free JSON object; when it carries
    # evidence.summaryJsonSha256 that is 64 hex digits equal to these bytes' sha256; when it carries evidence.umRunJsonSha256 (the job's own exit code and RESULT
    # token, Invoke-VenueLeg.ps1) evidence\um-run.json is exactly those bytes, one duplicate-free object, and its resultToken is a string that is not
    # PRESENTMON_UNAVAILABLE (the job's own token decides beside summary.result, so a summary edited before collection cannot pass for another terminal).
    # summaryTampered: the receipt is provably not the published bytes, or it binds the summary to other bytes (or to no hex): the summary's mean is then unusable.
    # The reads (the receipt, um-run.json) share ONE budget, as Get-VenueLegHostLoad's do: min(-ReadTimeoutSec, seconds to -CallDeadlineUtc); under 1 s nothing is read,
    # and an answer arriving past the end is not acted on (countableOk $false). Any error is countableOk $false.
    # r2 fix 3 (adversary A1/A2 on 8c2d9440): summaryVerified says the receipt was READ and verified (its bytes the published ones when -CheckReceiptSha, one
    # duplicate-free object, binding these summary bytes or no summary at all); a failed, timed-out or unbudgeted read is never verified. The 1 s floor is applied
    # before EACH read ($readFloor: the budget left on the shared stopwatch and the seconds left to -CallDeadlineUtc), not only on entry.
    param([string]$ReceiptPath, [byte[]]$SummaryBytes, [AllowNull()][AllowEmptyString()][string]$ExpectReceiptSha256, [bool]$CheckReceiptSha = $false,
        [double]$ReadTimeoutSec = 20.0, [DateTime]$CallDeadlineUtc)
    $no = [pscustomobject]@{ countableOk = $false; summaryTampered = $false; summaryVerified = $false }
    try {
        if (-not ($ReadTimeoutSec -ge 1.0)) { return $no }
        $clock = [Diagnostics.Stopwatch]::StartNew()
        $budgetSec = $ReadTimeoutSec
        $endArgs = @{}
        $absEnd = $null
        if ($PSBoundParameters.ContainsKey('CallDeadlineUtc')) {
            $absEnd = $CallDeadlineUtc.ToUniversalTime()
            $sampleSec = $clock.Elapsed.TotalSeconds
            $toDeadline = Get-VenueUtcLeftSec -DeadlineUtc $absEnd
            if (-not ($toDeadline -ge 1.0)) { return $no }
            if (($sampleSec + $toDeadline) -lt $budgetSec) { $budgetSec = $sampleSec + $toDeadline }
            $endArgs['EndUtc'] = $absEnd
        }
        $simElapsedSec = 0.0
        $pastEnd = { ($null -ne $absEnd -and ((Get-VenueUtcLeftSec -DeadlineUtc $absEnd) - $simElapsedSec) -le 0) -or ($clock.Elapsed.TotalSeconds + $simElapsedSec) -gt $budgetSec }
        # $true when under 1 s is left of the shared budget or before the absolute end: the next read is then not started
        $readFloor = { (($budgetSec - ($clock.Elapsed.TotalSeconds + $simElapsedSec)) -lt 1.0) -or ($null -ne $absEnd -and -not (((Get-VenueUtcLeftSec -DeadlineUtc $absEnd) - $simElapsedSec) -ge 1.0)) }
        if ($script:VenueTestBindPreRead1ElapsedSec -gt 0) { $simElapsedSec += $script:VenueTestBindPreRead1ElapsedSec }
        if (& $readFloor) { return $no }
        $rcBytes = Read-VenueFileBytesBounded -Path $ReceiptPath -TimeoutSec $budgetSec -Clock $clock -EndSec $budgetSec @endArgs
        if ($CheckReceiptSha) {
            if ([string]::IsNullOrEmpty($ExpectReceiptSha256)) { return $no }
            $rcGot = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($rcBytes))
            if (-not [string]::Equals($rcGot, $ExpectReceiptSha256, [StringComparison]::OrdinalIgnoreCase)) { return [pscustomobject]@{ countableOk = $false; summaryTampered = $true; summaryVerified = $false } }
        }
        $rcText = ConvertFrom-VenueBomBytes $rcBytes
        if ($rcText.Length -gt 0 -and $rcText[0] -eq [char]0xFEFF) { $rcText = $rcText.Substring(1) }
        if (Find-VenueJsonDuplicateMember -Text $rcText -All) { return $no }
        $rc = ConvertFrom-Json -InputObject $rcText -NoEnumerate
        if (-not (Test-VenueHlObject $rc)) { return $no }
        $ev = Get-VenueHlMember $rc 'evidence'
        if ($null -ne $ev -and -not (Test-VenueHlObject $ev)) { return $no }
        if ($null -ne $ev -and (Test-VenueHlHasMember $ev 'summaryJsonSha256')) {
            $want = Get-VenueHlMember $ev 'summaryJsonSha256'
            $got = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($SummaryBytes))
            if (-not ($want -is [string] -and [regex]::IsMatch($want, '\A[0-9a-fA-F]{64}\z') -and [string]::Equals($got, $want, [StringComparison]::OrdinalIgnoreCase))) {
                return [pscustomobject]@{ countableOk = $false; summaryTampered = $true; summaryVerified = $false }
            }
        }
        # the receipt is read and verified, and it binds these summary bytes (or binds no summary): the mean is usable from here on, whatever else refuses the count
        $no = [pscustomobject]@{ countableOk = $false; summaryTampered = $false; summaryVerified = $true }
        if ($null -ne $ev -and (Test-VenueHlHasMember $ev 'umRunJsonSha256')) {
            $umWant = Get-VenueHlMember $ev 'umRunJsonSha256'
            if (-not ($umWant -is [string] -and [regex]::IsMatch($umWant, '\A[0-9a-fA-F]{64}\z'))) { return $no }
            $umPath = Join-Path (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $ReceiptPath))))) (Join-Path 'evidence' (Join-Path ([IO.Path]::GetFileNameWithoutExtension($ReceiptPath)) 'um-run.json'))
            if ($script:VenueTestBindAfterRead1ElapsedSec -gt 0) { $simElapsedSec += $script:VenueTestBindAfterRead1ElapsedSec }
            if (& $readFloor) { return $no }
            $umBytes = Read-VenueFileBytesBounded -Path $umPath -TimeoutSec $budgetSec -MissingIsNull -Clock $clock -EndSec $budgetSec @endArgs
            if ($null -eq $umBytes) { return $no }
            if (-not [string]::Equals([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($umBytes)), $umWant, [StringComparison]::OrdinalIgnoreCase)) { return $no }
            $umText = ConvertFrom-VenueBomBytes $umBytes
            if ($umText.Length -gt 0 -and $umText[0] -eq [char]0xFEFF) { $umText = $umText.Substring(1) }
            if (Find-VenueJsonDuplicateMember -Text $umText -All) { return $no }
            $um = ConvertFrom-Json -InputObject $umText -NoEnumerate
            if (-not (Test-VenueHlObject $um)) { return $no }
            $token = Get-VenueHlMember $um 'resultToken'
            if (-not ($token -is [string]) -or [string]::Equals($token.Trim(), 'PRESENTMON_UNAVAILABLE', [StringComparison]::OrdinalIgnoreCase)) { return $no }
        }
        if (& $pastEnd) { return $no }
        [pscustomobject]@{ countableOk = $true; summaryTampered = $false; summaryVerified = $true }
    } catch { $no }
}

function Get-VenueLegPreLoadMean {
    <#
    .SYNOPSIS
    The leg's own pre-load mean (cpuQuiescence.timeMeanPercent of the run's summary.json, never the receipt file): the mean of Get-VenueLegPreLoadSample's one read,
    so the two never drift. $null when absent. (Same rule as Invoke-VenueChain's own.)
    #>
    param([string]$ReceiptPath)
    (Get-VenueLegPreLoadSample -ReceiptPath $ReceiptPath).mean
}

function Test-VenueLegTerminalSampleCountable {
    <#
    .SYNOPSIS
    BACHELOR-QUIET-PRELOAD-UNKNOWN-1 (adversary A1 on c42da8ac and on 047211cd; r2: A1/A2/A4/A8 on 682bf7e7): may a leg whose pre-load reads quiet be COUNTED,
    given its receipt outcome? The playback job publishes its pre-load sample on a PRESENTMON_UNAVAILABLE terminal too, so such a leg is classed by that sample; it
    is counted only when its receipt is a verdict (PASS or FAIL, compared ordinally: no culture-aware match). The receipt can still be downgraded after the job
    (INVALID: no derivable backend, a missing toggle metric, ...; UNRESOLVED: a run log that will not read), and a terminal that is no verdict is no counted leg.
    It judges the SAME sample the class was formed from (Get-VenueLegPreLoadSample) and does no I/O of its own: no path, no read, nothing that can run late after the
    caller's deadline check. $true for PASS or FAIL; otherwise the sample's countableWithoutVerdict ($false for a missing sample).
    #>
    param([object]$Sample, [string]$Outcome)
    if ([string]::Equals($Outcome, 'PASS', [StringComparison]::Ordinal) -or [string]::Equals($Outcome, 'FAIL', [StringComparison]::Ordinal)) { return $true }
    if ($null -eq $Sample -or $null -eq $Sample.PSObject.Properties['countableWithoutVerdict']) { return $false }
    return ($Sample.countableWithoutVerdict -is [bool] -and $Sample.countableWithoutVerdict)
}

function Test-VenueHlObject([object]$O) {
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: an object or a dictionary to read members from; never a scalar, a string or a list (adversary-8c2884e9.json A1).
    if ($null -eq $O -or $O -is [string] -or $O -is [ValueType]) { return $false }
    if ($O -is [System.Collections.IDictionary]) { return $true }
    -not ($O -is [Array] -or $O -is [System.Collections.IList])
}

function Test-VenueOrdinalIn {
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-R3-ADV-RESIDUE-1 r1 (adversary-fd0141e8.json A2): membership by ORDINAL, case-sensitive comparison of printable ASCII only.
    # PowerShell's -ceq / -cin / -cnotin compare by the current culture, which ignores a soft hyphen (U+00AD) and other ignorable characters, so 'PA<U+00AD>SS' -cin
    # @('PASS') is true. A token or a member name with any character outside 0x20-0x7E is never in the set, whatever it would collate to.
    param([object]$Value, [string[]]$Set)
    if ($Value -isnot [string]) { return $false }
    foreach ($ch in $Value.ToCharArray()) { if ([int]$ch -lt 0x20 -or [int]$ch -gt 0x7E) { return $false } }
    foreach ($member in $Set) { if ([string]::Equals($Value, $member, [StringComparison]::Ordinal)) { return $true } }
    return $false
}

function Get-VenueHlMember([object]$O, [string]$N) {
    # The member's value as it is (the unary comma stops the pipeline unrolling a one-element array); a dictionary is read by key (adversary-b0c05520.json A8).
    if (-not (Test-VenueHlObject $O)) { return $null }
    if ($O -is [System.Collections.IDictionary]) { if ($O.Contains($N)) { return , $O[$N] }; return $null }
    $p = $O.PSObject.Properties[$N]
    if ($null -eq $p) { return $null }
    , $p.Value
}

function Test-VenueHlHasMember([object]$O, [string]$N) {
    # adversary-90151822.json A1: whether the member is there at all, so a member present with a null value is told apart from an absent one.
    if (-not (Test-VenueHlObject $O)) { return $false }
    if ($O -is [System.Collections.IDictionary]) { return [bool]$O.Contains($N) }
    $null -ne $O.PSObject.Properties[$N]
}

function ConvertFrom-VenueBomBytes([byte[]]$Bytes) {
    # adversary-ac6205bd.json A5: file bytes decoded by their byte-order mark (UTF-8, UTF-16 LE/BE, UTF-32), as Get-Content and ReadAllText do; no BOM reads
    # UTF-8. A forced UTF-8 decode turned a UTF-16 smoke result, receipt or spec into replacement characters and NULs (unknown, never its real standing).
    if ($null -eq $Bytes -or $Bytes.Length -eq 0) { return '' }
    $reader = [IO.StreamReader]::new([IO.MemoryStream]::new($Bytes), [Text.UTF8Encoding]::new($false), $true)
    try { $reader.ReadToEnd() } finally { $reader.Dispose() }
}

function Find-VenueJsonDuplicateMember {
    # adversary-b0c05520.json A2: ConvertFrom-Json keeps the LAST of two same-named members, so a duplicate could pick a clean value. The first duplicated member
    # name (case-insensitive, as PowerShell property lookup is) at the root or anywhere under a root hostLoad member, or $null when there is none.
    # adversary-90151822.json A2: -All walks the whole document (the receipt: a repeated export or evidence member must not pick the export branch or the hash).
    param([Parameter(Mandatory)][string]$Text, [switch]$All)
    # R2-NARROW-1 r2 (adversary-7c5bfe86.json A6, adversary-baf2e69a.json A4): JsonDocument.Parse defaults to a depth limit of 64, while the readers' own parsers accept far more (ConvertFrom-Json -Depth 100
    # for the figure readers, its default 1024 for the venue readers); a valid, duplicate-free document nested 65.. deep threw here and read unknown. The scan accepts the deepest the default reader does (1024);
    # a document a stricter figure parser refuses is judged unknown by its caller (compare-release-gui-smoke-ab.ps1 records the refusal), and one deeper than any parser accepts is refused by the parsers.
    $docOptions = [System.Text.Json.JsonDocumentOptions]::new()
    $docOptions.MaxDepth = 1024
    $doc = [System.Text.Json.JsonDocument]::Parse($Text, $docOptions)
    try {
        $walk = $null
        $walk = {
            param($E, [string]$Path, [bool]$Deep)
            if ($E.ValueKind -eq [System.Text.Json.JsonValueKind]::Object) {
                $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
                foreach ($m in $E.EnumerateObject()) {
                    if (-not $seen.Add($m.Name)) { return "$Path.$($m.Name)" }
                    if ($Deep -or [string]::Equals($m.Name, 'hostLoad', [StringComparison]::OrdinalIgnoreCase)) { $d = & $walk $m.Value "$Path.$($m.Name)" $true; if ($d) { return $d } }
                }
            } elseif ($Deep -and $E.ValueKind -eq [System.Text.Json.JsonValueKind]::Array) {
                $i = 0
                foreach ($x in $E.EnumerateArray()) { $d = & $walk $x "$Path[$i]" $true; if ($d) { return $d }; $i++ }
            }
            $null
        }
        & $walk $doc.RootElement '$' ([bool]$All)
    } finally { $doc.Dispose() }
}

function ConvertFrom-VenueSmokeHostLoad {
    <#
    .SYNOPSIS
    VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: a leg's standing from its smoke result's hostLoad block (the release GUI smoke writes it: state, provisional, before/after
    snapshots with collected=). The canonical predicate of PLAYBACK-MEASURE-HOST-LOAD-GATE-1 (compare-release-gui-smoke-ab.ps1 Get-HostLoadComparisonEvidence):
    clean iff state is exactly 'quiet' AND provisional is the boolean false; every other combination is provisional. Added here: a before or after snapshot
    whose collected is not the boolean true (2026-11-21 leg a134532e: "collection failed: CimException") reads state 'unknown', never 'quiet' and never blank,
    and a missing block reads 'unknown'. Returns { state; provisional; collected; reason }. Pure: no file access.
    #>
    # r1 (adversary-8c2884e9.json A1): a property value is returned as it is (the comma stops the pipeline unrolling a one-element array, so [false] or [true]
    # is never read as the boolean inside it), and an array is never an object to read a property from. A2: the state is kept only when it is a plain ASCII
    # lower-case token (no padding, control or format character); anything else reads 'unknown', and only the exact ordinal 'quiet' is clean.
    # r1 (adversary-b0c05520.json A3): every interior (during) sample must be collected too; a during that is not a list, or an element that is not a collected
    # snapshot, is not collected. A8: a dictionary block (ConvertFrom-Json -AsHashtable) is read by its keys.
    param([AllowNull()][object]$HostLoad)
    if (-not (Test-VenueHlObject $HostLoad)) {
        return [pscustomobject]@{ state = 'unknown'; provisional = $true; collected = $false; reason = 'no hostLoad block in the smoke result' }
    }
    $errors = @()
    $collected = $true
    foreach ($side in 'before', 'after') {
        $snap = Get-VenueHlMember $HostLoad $side
        $c = Get-VenueHlMember $snap 'collected'
        if (-not ($c -is [bool] -and $c)) {
            $collected = $false
            $err = Get-VenueHlMember $snap 'error'
            $errors += "$side not collected$(if ($err) { " ($([string]$err))" })"
        }
    }
    # adversary-90151822.json A1: a during member that is present is judged even when its value is null (the smoke always writes a list, so null is malformed);
    # only an absent member (older smoke results) is skipped.
    if (Test-VenueHlHasMember $HostLoad 'during') {
        $during = Get-VenueHlMember $HostLoad 'during'
        if ($null -eq $during -or $during -is [string] -or -not ($during -is [System.Collections.IList])) { $collected = $false; $errors += 'during is not a list of snapshots' }
        else {
            $bad = 0
            foreach ($el in $during) { $c = Get-VenueHlMember $el 'collected'; if (-not ($c -is [bool] -and $c)) { $bad++ } }
            if ($bad -gt 0) { $collected = $false; $errors += "$bad during sample(s) not collected" }
        }
    }
    $stateRaw = Get-VenueHlMember $HostLoad 'state'
    $state = $(if ($stateRaw -is [string] -and [regex]::IsMatch($stateRaw, '\A[a-z][a-z_-]{0,31}\z')) { $stateRaw } else { 'unknown' })
    if (-not $collected) { $state = 'unknown' }
    $prov = Get-VenueHlMember $HostLoad 'provisional'
    $provisional = (-not ($prov -is [bool] -and -not $prov)) -or (-not [string]::Equals($state, 'quiet', [StringComparison]::Ordinal))
    $why = Get-VenueHlMember $HostLoad 'reason'
    $reason = @(@($errors) + @($(if ($why) { [string]$why }))) -join '; '
    [pscustomobject]@{ state = $state; provisional = [bool]$provisional; collected = [bool]$collected; reason = $reason }
}

function ConvertFrom-VenueSmokeResultText {
    <#
    .SYNOPSIS
    VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r6 (adversary-de8e3799.json A1): a smoke result.json's host-load standing from its TEXT, read the way Get-VenueLegHostLoad
    reads it: a leading BOM is dropped; a repeated member at the root or under hostLoad reads 'unknown' (ConvertFrom-Json keeps the last one); the document is
    parsed with -NoEnumerate, so a root or hostLoad singleton array is never unrolled into a clean object; a root that is not one object reads 'unknown'.
    The block is then judged by ConvertFrom-VenueSmokeHostLoad. Pure.
    #>
    param([AllowNull()][AllowEmptyString()][string]$Text)
    $unknown = [pscustomobject]@{ state = 'unknown'; provisional = $true; collected = $false; reason = 'the smoke result could not be read' }
    try {
        if ([string]::IsNullOrEmpty($Text)) { return $unknown }
        if ($Text[0] -eq [char]0xFEFF) { $Text = $Text.Substring(1) }
        $dup = Find-VenueJsonDuplicateMember -Text $Text
        if ($dup) { $unknown.reason = "the smoke result repeats the member $dup"; return $unknown }
        $doc = ConvertFrom-Json -InputObject $Text -NoEnumerate
        if (-not (Test-VenueHlObject $doc)) { $unknown.reason = 'the smoke result is not one JSON object'; return $unknown }
        ConvertFrom-VenueSmokeHostLoad -HostLoad (Get-VenueHlMember $doc 'hostLoad')
    } catch {
        $unknown.reason = "the smoke result could not be read ($($_.Exception.Message -replace '\s+', ' '))"
        $unknown
    }
}

# VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A4): the typed receipt outcomes, the same list as DualVenueRunner.psm1
# $script:OutcomeEnum (this module does not import the runner); HostLoadReceiptOutcomeEnumParityTests pins the two lists equal.
$script:VenueReceiptOutcomeEnum = @('PASS', 'FAIL', 'VENUE_UNHEALTHY', 'VENUE_NOT_QUIESCENT', 'VENUE_HOST_MISMATCH', 'DEVICE_UNAVAILABLE', 'UNRESOLVED', 'RETRACTED', 'INVALID', 'VENUE_TOOLING', 'SCALE_NOT_HONOURED')

function Test-VenueReceiptIsExportLeg([object]$Rc) {
    # r3 (sol r2 B2): any object-valued export member exempted a playback receipt (export:{} on a playback receipt, or a leg SPEC passed as the receipt). An export
    # leg is now only a receipt shaped as the shipped writer writes one (Invoke-VenueLeg.ps1 `if ($isExport)`): the receipt schema (New-DvReceipt), scale and display
    # nulled (a playback receipt always carries both objects), and an export block that names its format and carries real export evidence: the export spec
    # binding (receiptSha256, 64 hex) or an export verdict (a non-empty string). Anything else is a playback receipt and must bind its smoke result.
    # r3 adversary-01a12498.json A1: scale:[] / display:[] (not objects) or absent members, any token-shaped format and any non-blank verdict passed. Now scale and
    # display must be PRESENT and exactly null, the format one the runner ships (DualVenueRunner.psm1 $script:ExportFormats), the spec binding a 64-hex receiptSha256,
    # the verdict null or an outcome token, and the receipt must bind NO playback evidence (evidence.resultJsonSha256 and logSha256 null or absent: the writer's
    # export branch never sets them). A receipt that binds a smoke result is a playback leg and its own bound smoke result decides.
    if (-not (Test-VenueHlObject $Rc)) { return $false }
    $schema = Get-VenueHlMember $Rc 'schema'
    if (-not ($schema -is [string] -and [string]::Equals($schema, 'mlv-app/dual-venue-receipt/v1', [StringComparison]::Ordinal))) { return $false }
    foreach ($n in 'scale', 'display') { if (-not (Test-VenueHlHasMember $Rc $n) -or $null -ne (Get-VenueHlMember $Rc $n)) { return $false } }
    $evd = Get-VenueHlMember $Rc 'evidence'
    if ($null -ne $evd -and -not (Test-VenueHlObject $evd)) { return $false }
    foreach ($n in 'resultJsonSha256', 'logSha256') { if ($null -ne (Get-VenueHlMember $evd $n)) { return $false } }
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r1 (adversary-ac6205bd.json A6): NO playback evidence of any kind: a playback block (presentedFps) or a contact-frames
    # binding is a playback receipt's, never the export writer's, so a receipt carrying either is not an export leg whatever its export block says
    if ($null -ne (Get-VenueHlMember $Rc 'playback')) { return $false }
    if ($null -ne (Get-VenueHlMember $evd 'contactFramesJsonSha256')) { return $false }
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A4): the visual capture block and the smoke stdout/stderr bindings are playback
    # evidence too (Invoke-VenueLeg.ps1 sets receipt.visual only when Get-DvVisualCaptureRequest applies, never for an export leg, and the export branch
    # completes its receipt before the smoke streams are collected), so a receipt carrying any of them is not an export leg.
    if ($null -ne (Get-VenueHlMember $Rc 'visual')) { return $false }
    foreach ($n in 'smokeStderrSha256', 'smokeStdoutSha256') { if ($null -ne (Get-VenueHlMember $evd $n)) { return $false } }
    # adversary-c2bbe5f8.json A7: an ALLOW-list, not a deny-list. The export branch of Invoke-VenueLeg.ps1 sets only umRunJsonSha256, localEvidenceDir and
    # summaryJsonSha256 (and umRunOutcome at the run); every other evidence member (evidenceManifestSha256, artifactIndexPath, any name not listed, any case
    # variant) is a playback binding, so a receipt where one is non-null is not an export leg.
    if ($null -ne $evd) {
        $evdNames = $(if ($evd -is [System.Collections.IDictionary]) { @($evd.Keys | ForEach-Object { [string]$_ }) } else { @($evd.PSObject.Properties | ForEach-Object { $_.Name }) })
        # adversary-fd0141e8.json A2: the allow-list is matched ORDINALLY (a name with a soft hyphen is not 'summaryJsonSha256')
        foreach ($n in $evdNames) { if (-not (Test-VenueOrdinalIn $n @('summaryJsonSha256', 'umRunJsonSha256', 'localEvidenceDir', 'umRunOutcome')) -and $null -ne (Get-VenueHlMember $evd $n)) { return $false } }
    }
    $ex = Get-VenueHlMember $Rc 'export'
    if (-not (Test-VenueHlObject $ex)) { return $false }
    $fmt = Get-VenueHlMember $ex 'format'
    if (-not ($fmt -is [string] -and ([string]::Equals($fmt, 'prores', [StringComparison]::Ordinal) -or [string]::Equals($fmt, 'cdng-lossless', [StringComparison]::Ordinal)))) { return $false }
    $bind = Get-VenueHlMember $ex 'receiptSha256'
    if (-not ($bind -is [string] -and [regex]::IsMatch($bind, '\A[0-9a-f]{64}\z'))) { return $false }
    if (-not (Test-VenueHlHasMember $ex 'verdict')) { return $false }
    $verdict = Get-VenueHlMember $ex 'verdict'
    # adversary-ac6205bd.json A6: a non-null verdict is the receipt's own outcome (Invoke-VenueLeg.ps1 writes export.verdict = the export outcome), so an
    # invented token ('NONEXISTENT' beside outcome PASS) is not an export verdict
    # (Complete-Receipt may downgrade a PASS/FAIL outcome to INVALID or UNRESOLVED after the verdict is written, so that pair is the writer's too.)
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A4): the outcome and a non-null verdict must be typed receipt outcomes (the
    # writer's enum, DualVenueRunner.psm1 $script:OutcomeEnum; Write-DvReceipt refuses anything else), never any upper-case token. A null verdict is the
    # writer's only before the export ran, and that receipt's outcome is never PASS or FAIL (the export branch sets the verdict before it completes a
    # PASS/FAIL), so a PASS or FAIL beside a null verdict is not the writer's.
    $outcome = Get-VenueHlMember $Rc 'outcome'
    # adversary-fd0141e8.json A2: every token comparison here is ORDINAL ASCII (Test-VenueOrdinalIn / String.Equals), never the culture-aware -cin / -ceq
    if (-not (Test-VenueOrdinalIn $outcome $script:VenueReceiptOutcomeEnum)) { return $false }
    if ($null -eq $verdict) { return -not (Test-VenueOrdinalIn $outcome @('PASS', 'FAIL')) }
    if (-not (Test-VenueOrdinalIn $verdict $script:VenueReceiptOutcomeEnum)) { return $false }
    [string]::Equals($verdict, $outcome, [StringComparison]::Ordinal) -or ((Test-VenueOrdinalIn $outcome @('INVALID', 'UNRESOLVED')) -and (Test-VenueOrdinalIn $verdict @('PASS', 'FAIL')))
}

function Get-VenuePlannedLegType {
    <#
    .SYNOPSIS
    VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r6 (sol r5 B2): the PLANNED leg type of a leg, read from the leg spec the driver planned it from (never from its receipt):
    'export' only when the spec is one JSON object, repeats no member, and its legType is exactly the string 'export'; 'playback' for any other readable spec;
    'unknown' when the spec path is empty, unreadable or not one JSON object, or (with -ExpectSpecSha256) its bytes are not the planned bytes. Only 'export'
    grants Get-VenueLegHostLoad's export exemption, so an unreadable plan is never exempt.
    #>
    # adversary-fa329743.json A3/A4: -SpecText judges the spec text the caller ALREADY read for its plan (its legId, its budget), so no second read can see
    # other bytes and no extra (unbounded) file read happens; -SpecPath reads the file itself.
    param([AllowNull()][AllowEmptyString()][string]$SpecPath, [AllowNull()][AllowEmptyString()][string]$ExpectSpecSha256, [AllowNull()][string]$SpecText)
    try {
        if ($PSBoundParameters.ContainsKey('SpecText')) {
            if ([string]::IsNullOrEmpty($SpecText)) { return 'unknown' }
            $text = $SpecText
        } else {
        if ([string]::IsNullOrWhiteSpace($SpecPath) -or -not (Test-Path -LiteralPath $SpecPath -PathType Leaf)) { return 'unknown' }
        $bytes = [IO.File]::ReadAllBytes($SpecPath)
        if (-not [string]::IsNullOrEmpty($ExpectSpecSha256)) {
            $got = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes))
            if (-not [string]::Equals($got, $ExpectSpecSha256, [StringComparison]::OrdinalIgnoreCase)) { return 'unknown' }
        }
        $text = ConvertFrom-VenueBomBytes $bytes
        }
        if ($text.Length -gt 0 -and $text[0] -eq [char]0xFEFF) { $text = $text.Substring(1) }
        if (Find-VenueJsonDuplicateMember -Text $text -All) { return 'unknown' }
        $spec = ConvertFrom-Json -InputObject $text -NoEnumerate
        if (-not (Test-VenueHlObject $spec)) { return 'unknown' }
        $lt = Get-VenueHlMember $spec 'legType'
        if ($lt -is [string] -and [string]::Equals($lt, 'export', [StringComparison]::Ordinal)) { return 'export' }
        'playback'
    } catch { 'unknown' }
}

function Get-VenueLegHostLoad {
    <#
    .SYNOPSIS
    VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: the leg's host-load standing, read from the run's own smoke result (<evidence>\<receiptId>\result.json, which Invoke-VenueLeg
    copies beside summary.json; the same evidence folder Get-VenueLegPreLoadMean reads), never from the receipt file. A playback leg (summary.json at the evidence
    root) with no result.json, an unreadable one or no hostLoad block is 'unknown' and provisional. An export leg (export\summary.json only) runs no GUI smoke:
    state 'not-applicable', provisional false, applies false, so its counting is unchanged. Returns ConvertFrom-VenueSmokeHostLoad's object plus applies.
    #>
    # r1 (adversary-b0c05520.json A1): the receipt decides, never the folder layout. A receipt whose export block is an object is an export leg; any other
    # receipt is a playback leg, and its result.json counts only when its bytes hash to the receipt's evidence.resultJsonSha256 (Invoke-VenueLeg.ps1 binds it):
    # no binding, a mismatch (bytes replaced after publication) or an unreadable receipt is 'unknown'. A2: a duplicated member is 'unknown'.
    # r3 adversary-01a12498.json A2: a caller that read the receipt's figures earlier passes -ExpectResultJsonSha256 (the evidence.resultJsonSha256 of the receipt
    # it took the figures from; '' when that receipt bound none). The receipt read here must bind the same value, so a receipt (and its result.json) replaced
    # between the two reads is 'unknown', never the other receipt's quiet standing. A receiptId that is not the file name is 'unknown' too.
    # r6 (sol r5 B2): the export exemption is granted ONLY from the PLANNED leg type (-PlannedLegType, from the leg spec the driver planned: Get-VenuePlannedLegType),
    # never inferred from receipt fields. A receipt shaped like an export receipt in a leg planned as playback (or whose planned type is unreadable or not given)
    # is read as a playback leg: it must bind its smoke result, or it is 'unknown' and provisional. The receipt shape check still applies on top of the plan.
    # r6 (adversary-de8e3799.json A4): -ExpectReceiptSha256 is the sha256 of the receipt BYTES the caller took its figures from; the receipt read here must be
    # those same bytes (so a receipt replaced between the two reads, or a duplicate-bearing receipt the figure read accepted, is 'unknown').
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-R3-ADV-RESIDUE-1 r2 (adversary-7efea617.json A4): each of the two file reads (the receipt, result.json) is given up on after -ReadTimeoutSec
    # (Read-VenueFileBytesBounded, on Invoke-VenueBoundedRead's worker), so a deadline stop is bounded by what the caller says is left. A caller near a deadline passes what remains;
    # under 1 s the read is not started and the standing is 'unknown' (uncounted, the safe side). A read not answered in time is 'unknown' with that reason, never a hang.
    param([string]$ReceiptPath, [AllowNull()][AllowEmptyString()][string]$ExpectResultJsonSha256, [AllowNull()][AllowEmptyString()][string]$PlannedLegType,
        [AllowNull()][AllowEmptyString()][string]$ExpectReceiptSha256, [double]$ReadTimeoutSec = 20.0, [DateTime]$CallDeadlineUtc)
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R4-NARROW-1 r2 (adversary-6596e055.json A4): -CallDeadlineUtc is the caller's ABSOLUTE end (the chain's and the batch's -DeadlineUtc). The caller used to sample "what is left"
    # as a number and hand that over, so a caller paused between the sample and this call's own stopwatch read after its deadline. The end is judged HERE, at this call's start, on the wall clock: the
    # shared budget of the two reads is min(-ReadTimeoutSec, the seconds to that end), and under 1 s to it nothing is started (unknown, provisional, uncounted: the safe side). Absent: -ReadTimeoutSec alone.
    $unknown = [pscustomobject]@{ state = 'unknown'; provisional = $true; collected = $false; reason = 'no smoke result.json for the leg'; applies = $true }
    try {
        if (-not $ReceiptPath) { return $unknown }
        if (-not ($ReadTimeoutSec -ge 1.0)) { $unknown.reason = 'no time was left to read the leg''s receipt and smoke result'; return $unknown }
        # pass 2 (adversary-b3d61554.json A1): ONE budget for both reads (this Stopwatch and the same end), never a fresh bound per read, and an answer past the end is not acted on
        $readClock = [Diagnostics.Stopwatch]::StartNew()
        if ($script:VenueTestPreDeadlineSampleDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPreDeadlineSampleDelayMs) }
        # $budgetSec is an ENDPOINT on $readClock (both reads pass it as -EndSec), never a duration: the earlier of -ReadTimeoutSec (measured from the stopwatch's start) and the stopwatch reading at
        # which the absolute deadline falls
        $budgetSec = $ReadTimeoutSec
        if ($PSBoundParameters.ContainsKey('CallDeadlineUtc')) {
            # R2-NARROW-1 r7 (adversary-aab90f89.json A1, introduced): the stopwatch is sampled BEFORE the wall clock, so the endpoint is that reading plus the seconds still left to the deadline. It used to
            # take the seconds left as the endpoint itself, which charged the time already on the stopwatch twice: a caller descheduled 7 s after the stopwatch started, with 12 s to its deadline,
            # got endpoint 5 on a stopwatch at 7 and refused a readable quiet standing with 5 s still left. Sampling the stopwatch first can only land the endpoint at or before the real end (the safe side).
            $sampleSec = $readClock.Elapsed.TotalSeconds
            $toDeadline = Get-VenueUtcLeftSec -DeadlineUtc $CallDeadlineUtc.ToUniversalTime()
            if (-not ($toDeadline -ge 1.0)) { $unknown.reason = 'no time was left before the caller''s deadline to read the leg''s receipt and smoke result'; return $unknown }
            if (($sampleSec + $toDeadline) -lt $budgetSec) { $budgetSec = $sampleSec + $toDeadline }
        }
        $endArgs = @{}
        if ($PSBoundParameters.ContainsKey('CallDeadlineUtc')) { $endArgs['EndUtc'] = $CallDeadlineUtc.ToUniversalTime() }
        # R2-RESIDUE-1 r1 (adversary-3be19c39.json A2): the read's own end check runs before its bytes are handed back, so a caller suspended after it reached the classification (and the export exemption) past
        # the absolute end and returned a quiet or exempt answer the caller then counted. $pastEnd is asked again right before either of those two answers is returned.
        $absEnd = $(if ($PSBoundParameters.ContainsKey('CallDeadlineUtc')) { $CallDeadlineUtc.ToUniversalTime() } else { $null })
        # R2-RESIDUE-1 r2 (adversary-f1221390.json A2): the end is the absolute deadline when one was given AND the shared read budget ($budgetSec on $readClock) always: a call with no -CallDeadlineUtc (the
        # baseline, the leg's own read) that was suspended after its last read past -ReadTimeoutSec classified and returned quiet or exempt just the same
        $pastEnd = { ($null -ne $absEnd -and (Get-VenueUtcLeftSec -DeadlineUtc $absEnd) -le 0) -or $readClock.Elapsed.TotalSeconds -gt $budgetSec }
        $lateReason = 'an answer classified after the caller''s absolute end or its read budget is never acted on'
        $rcBytes = Read-VenueFileBytesBounded -Path $ReceiptPath -TimeoutSec $budgetSec -Clock $readClock -EndSec $budgetSec @endArgs
        if ($script:VenueTestPostReceiptBytesDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPostReceiptBytesDelayMs) }
        if ($PSBoundParameters.ContainsKey('ExpectReceiptSha256')) {
            $rcGot = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($rcBytes))
            if ([string]::IsNullOrEmpty($ExpectReceiptSha256) -or -not [string]::Equals($rcGot, $ExpectReceiptSha256, [StringComparison]::OrdinalIgnoreCase)) { $unknown.reason = 'the receipt is not the bytes the figures were read from'; return $unknown }
        }
        $rcText = ConvertFrom-VenueBomBytes $rcBytes
        if ($rcText.Length -gt 0 -and $rcText[0] -eq [char]0xFEFF) { $rcText = $rcText.Substring(1) }
        # adversary-90151822.json A2: a receipt that repeats a member anywhere is 'unknown' before its export or evidence member is read (the last one would win)
        $rcDup = Find-VenueJsonDuplicateMember -Text $rcText -All
        if ($rcDup) { $unknown.reason = "the receipt repeats the member $rcDup"; return $unknown }
        $rc = ConvertFrom-Json -InputObject $rcText -NoEnumerate
        if (-not (Test-VenueHlObject $rc)) { $unknown.reason = 'the receipt is not a JSON object'; return $unknown }
        if (Test-VenueHlHasMember $rc 'receiptId') {
            $rid = Get-VenueHlMember $rc 'receiptId'
            if (-not ($rid -is [string] -and [string]::Equals($rid, [IO.Path]::GetFileNameWithoutExtension($ReceiptPath), [StringComparison]::Ordinal))) { $unknown.reason = 'the receipt''s receiptId is not its file name'; return $unknown }
        }
        if ($PSBoundParameters.ContainsKey('ExpectResultJsonSha256')) {
            $boundNow = Get-VenueHlMember (Get-VenueHlMember $rc 'evidence') 'resultJsonSha256'
            $boundText = $(if ($null -eq $boundNow) { '' } elseif ($boundNow -is [string]) { $boundNow } else { $null })
            $expectText = $(if ($null -eq $ExpectResultJsonSha256) { '' } else { $ExpectResultJsonSha256 })
            if ($null -eq $boundText -or -not [string]::Equals($boundText, $expectText, [StringComparison]::OrdinalIgnoreCase)) { $unknown.reason = 'the receipt is not the one the figures were read from (evidence.resultJsonSha256 changed between reads)'; return $unknown }
        }
        $plannedExport = ($PlannedLegType -is [string]) -and [string]::Equals($PlannedLegType, 'export', [StringComparison]::Ordinal)
        if ($plannedExport -and (Test-VenueReceiptIsExportLeg $rc)) {
            if (& $pastEnd) { $unknown.reason = $lateReason; return $unknown }
            return [pscustomobject]@{ state = 'not-applicable'; provisional = $false; collected = $false; reason = 'export leg: no GUI smoke'; applies = $false } }
        $want = Get-VenueHlMember (Get-VenueHlMember $rc 'evidence') 'resultJsonSha256'
        if (-not ($want -is [string] -and [regex]::IsMatch($want, '\A[0-9a-fA-F]{64}\z'))) { $unknown.reason = 'the receipt binds no evidence.resultJsonSha256'; return $unknown }
        $root = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $ReceiptPath)))
        $evidence = Join-Path (Join-Path (Split-Path -Parent $root) 'evidence') ([IO.Path]::GetFileNameWithoutExtension($ReceiptPath))
        $result = Join-Path $evidence 'result.json'
        $bytes = Read-VenueFileBytesBounded -Path $result -TimeoutSec $budgetSec -MissingIsNull -Clock $readClock -EndSec $budgetSec @endArgs
        if ($script:VenueTestPostBytesDelayMs -gt 0) { [Threading.Thread]::Sleep($script:VenueTestPostBytesDelayMs) }
        if ($null -eq $bytes) { return $unknown }
        $got =[Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes))
        if (-not [string]::Equals($got, $want, [StringComparison]::OrdinalIgnoreCase)) { $unknown.reason = "result.json does not match the receipt's evidence.resultJsonSha256"; return $unknown }
        $text = ConvertFrom-VenueBomBytes $bytes
        if ($text.Length -gt 0 -and $text[0] -eq [char]0xFEFF) { $text = $text.Substring(1) }
        $dup = Find-VenueJsonDuplicateMember -Text $text
        if ($dup) { $unknown.reason = "result.json repeats the member $dup"; return $unknown }
        # r1 (adversary-8c2884e9.json A1): -NoEnumerate and no $( ) around the value, so a one-element array (the root or the hostLoad block) is never unrolled
        $doc = ConvertFrom-Json -InputObject $text -NoEnumerate
        $hl = $null
        if (Test-VenueHlObject $doc) { $hl = Get-VenueHlMember $doc 'hostLoad' }
        $s = ConvertFrom-VenueSmokeHostLoad -HostLoad $hl
        if (& $pastEnd) { $unknown.reason = $lateReason; return $unknown }
        $s | Add-Member -NotePropertyName applies -NotePropertyValue $true
        $s
    } catch {
        $unknown.reason = "the smoke result.json could not be read ($($_.Exception.Message -replace '\s+', ' '))"
        $unknown
    }
}

function Get-VenueUtcLeftSec {
    # VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1 (sol r7 A1 on #906): the seconds left before an absolute UTC end, the ONE wall-clock read of a host-load deadline. Limit-VenueHostLoadToDeadline
    # (the shared consumption guard), Get-VenueLegHostLoad's entry and late checks, Read-VenueFileBytesBounded and Invoke-VenueBoundedRead's wait all read the end through it, so the wait
    # and the guard can never disagree about whether the end has passed. A wall clock that cannot be read (it throws, or answers anything but one DateTime) or a left that is not one
    # finite number reads as 0: the end has passed (fail closed, never a wait or a standing past an end nobody could see). Honours the test seams VenueTestUtcNowScript / VenueTestUtcStepSec.
    param([Parameter(Mandatory)][DateTime]$DeadlineUtc)
    $left = try {
        $now = $(if ($null -ne $script:VenueTestUtcNowScript) { & $script:VenueTestUtcNowScript } else { [DateTime]::UtcNow })
        # the end is compared as handed over (each caller converts it as it always did: the reads pass .ToUniversalTime(), the guard its -DeadlineUtc as is)
        if ($now -is [DateTime]) { ($DeadlineUtc - $now).TotalSeconds - [double]$script:VenueTestUtcStepSec } else { [double]::NaN }
    } catch { [double]::NaN }
    if (-not ($left -is [double]) -or -not [double]::IsFinite($left)) { return 0.0 }
    $left
}

function Limit-VenueHostLoadToDeadline {
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R2-NARROW-1 r7 (sol r7 A3): the ONE guard every caller of Get-VenueLegHostLoad applies where it CONSUMES the standing (the chain, the lease batch and
    # the baseline; it was an inline copy in the first two). A standing a caller sees after its own absolute end is never acted on, whatever the reader returned: the caller can be
    # suspended after the reader's last check (a standing that passed at 899.9 s of a 900 s cap and is consumed at 901 s must not become a counted row). Past the end it reads
    # unknown, provisional and uncollected; before it, the standing comes back unchanged.
    # VENUE-HOSTLOAD-WAIT-UTC-DEADLINE-1 r1: the end is read through Get-VenueUtcLeftSec, the SAME UTC clock the host-load read's wait reads (one clock, fail closed: an unreadable
    # wall clock is past the end)
    param([AllowNull()][object]$Standing, [Parameter(Mandatory)][DateTime]$DeadlineUtc)
    if ((Get-VenueUtcLeftSec -DeadlineUtc $DeadlineUtc) -le 0) { return [pscustomobject]@{ state = 'unknown'; provisional = $true; collected = $false; reason = 'the standing was seen after the absolute end (-DeadlineUtc) and is never acted on'; applies = $true } }
    $Standing
}

function Get-VenueReferenceHostLoadRefusal {
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: the typed line for a leg that must not be counted as a control/reference arm, or $null when it may be.
    # REFERENCE_PROVISIONAL leg=<id> reason=hostload-<state> (hostload-provisional when the state reads quiet but the leg is provisional).
    # r1 (adversary-8c2884e9.json A3): nothing is coerced. Only applies that is the boolean false (Get-VenueLegHostLoad's export leg) skips the rule; a leg is
    # clean only when provisional is the boolean false, collected the boolean true and state the exact ordinal 'quiet' (A2), so a standing that says
    # provisional=false beside an unknown state or an uncollected snapshot is still refused.
    param([AllowEmptyString()][AllowNull()][string]$LegId, [AllowNull()][object]$Standing)
    $applies = Get-VenueHlMember $Standing 'applies'
    if ($applies -is [bool] -and -not $applies) { return $null }
    $prov = Get-VenueHlMember $Standing 'provisional'; $coll = Get-VenueHlMember $Standing 'collected'; $st = Get-VenueHlMember $Standing 'state'
    $state = $(if ($st -is [string] -and [regex]::IsMatch($st, '\A[a-z][a-z_-]{0,31}\z')) { $st } else { 'unknown' })
    $isQuiet = [string]::Equals($state, 'quiet', [StringComparison]::Ordinal)
    if ($prov -is [bool] -and -not $prov -and $coll -is [bool] -and $coll -and $isQuiet) { return $null }
    $why = $(if ($isQuiet) { 'provisional' } else { $state })
    $id = $(if ([string]::IsNullOrWhiteSpace($LegId)) { 'UNKNOWN' } else { $LegId -replace '\s', '_' })
    "REFERENCE_PROVISIONAL leg=$id reason=hostload-$why"
}

function Get-VenueReferenceArmVerdict {
    <#
    .SYNOPSIS
    VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: the control/reference arm of a comparison, legs given as { legId; hostLoad } (hostLoad = the smoke result's raw hostLoad
    block). A leg whose host load is provisional or unknown is never COUNTED as the arm: it is listed with its typed REFERENCE_PROVISIONAL line, and the verdict
    is INCONCLUSIVE (never a pass, never a regression). Every leg stays in legs, a null one included (A4: it is an unknown leg). COUNTED only when every leg is
    clean and there is at least one. r1 (adversary-8c2884e9.json A3): the block is always judged by ConvertFrom-VenueSmokeHostLoad; a caller-supplied
    standing (applies / collected fields) is never trusted. Pure.
    #>
    param([AllowNull()][AllowEmptyCollection()][object[]]$Legs)
    $all = [System.Collections.Generic.List[object]]::new(); $counted = [System.Collections.Generic.List[object]]::new(); $refusals = [System.Collections.Generic.List[string]]::new()
    foreach ($leg in @($Legs)) {
        # r1 (adversary-b0c05520.json A8): a hashtable leg is read by its keys, as an object leg by its properties
        $lidV = Get-VenueHlMember $leg 'legId'
        $lid = $(if ($lidV -is [string]) { $lidV } else { '' })
        $raw = Get-VenueHlMember $leg 'hostLoad'
        $s = ConvertFrom-VenueSmokeHostLoad -HostLoad $raw
        $line = Get-VenueReferenceHostLoadRefusal -LegId $lid -Standing $s
        $row = [pscustomobject]@{ legId = $lid; hostLoadState = [string]$s.state; hostLoadProvisional = [bool]$s.provisional; counted = ($null -eq $line) }
        $all.Add($row)
        if ($null -eq $line) { $counted.Add($row) } else { $refusals.Add($line) }
    }
    [pscustomobject]@{
        verdict = $(if ($refusals.Count -eq 0 -and $all.Count -gt 0) { 'COUNTED' } else { 'INCONCLUSIVE' })
        refusals = [string[]]$refusals.ToArray(); counted = [object[]]$counted.ToArray(); legs = [object[]]$all.ToArray()
    }
}

function Get-VenueLeaseLedgerPath {
    # BACHELOR-LEASE-BATCH-LEGS-1 r2: <ClaimDir>\<venue>.lease-ledger.jsonl, one line per quiet lease a lease-batch run took (any run on this host), beside the claim.
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '')
    Join-Path (Split-Path -Parent (Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir)) "$Venue.lease-ledger.jsonl"
}

function Read-VenueLeaseLedger {
    # The ledger's leases that end after -SinceUtc, as @{ startUtc; endUtc; leaseId } (UTC DateTime). A line that does not parse is skipped. Written only under the
    # venue claim, so one writer at a time.
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', $SinceUtc = $null)
    $path = Get-VenueLeaseLedgerPath -Venue $Venue -ClaimDir $ClaimDir
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return @() }
    $since = $(if ($null -ne $SinceUtc) { ConvertTo-VenueUtc $SinceUtc } else { [DateTime]::MinValue })
    @(foreach ($line in [IO.File]::ReadAllLines($path)) {
            $r = Read-VenueJsonObjectLine $line
            if ($null -eq $r) { continue }
            $s = ConvertTo-VenueUtc $r.startUtc; $e = ConvertTo-VenueUtc $r.endUtc
            if ($null -ne $s -and $null -ne $e -and $e -gt $s -and $e -gt $since) { [pscustomobject]@{ startUtc = $s; endUtc = $e; leaseId = [string]$r.leaseId } }
        })
}

function Add-VenueLeaseLedger {
    # Appends one lease to the ledger (the caller holds the venue claim).
    param([Parameter(Mandatory)][string]$Venue, [string]$ClaimDir = '', [Parameter(Mandatory)]$Row)
    $path = Get-VenueLeaseLedgerPath -Venue $Venue -ClaimDir $ClaimDir
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $path) | Out-Null
    [IO.File]::AppendAllText($path, (($Row | ConvertTo-Json -Compress -Depth 4) + "`n"), [Text.UTF8Encoding]::new($false))
}

function Get-VenueLeaseBudgetWait {
    <#
    .SYNOPSIS
    How long to wait before asking Bachelor's heavy-slot.py for the next quiet lease (BACHELOR-LEASE-BATCH-LEGS-1 r2; its caps, CAPS-ADDENDUM 2026-10-23: a lease is at
    most -CapSec (45 min), none starts within -CooldownSec (30 min) of the last one's end, and leased time is at most -BudgetSec (90 min) in any -WindowSec (3 h)).
    The open time is the first moment, on a -StepSec grid, that is past the cooldown and whose WORST window (the one ending when a full-length lease opened then would
    end) holds at most BudgetSec - CapSec of the -Leases already taken. Pure: -Leases are @{ startUtc; endUtc }, -NowUtc is passed in.
    .OUTPUTS
    [pscustomobject]@{ reason (NONE | COOLDOWN | BUDGET); waitSec; openUtc; usedSec (in that window at openUtc); budgetRoomSec (at most CapSec); lastEndUtc }
    #>
    param([object[]]$Leases = @(), [Parameter(Mandatory)]$NowUtc, [int]$CapSec = 2700, [int]$CooldownSec = 1800, [int]$WindowSec = 10800, [int]$BudgetSec = 5400,
        [ValidateRange(1, 600)][int]$StepSec = 30)
    $now = ConvertTo-VenueUtc $NowUtc
    $rows = @(foreach ($l in @($Leases)) {
            if ($null -eq $l) { continue }
            $s = ConvertTo-VenueUtc $l.startUtc; $e = ConvertTo-VenueUtc $l.endUtc
            if ($null -ne $s -and $null -ne $e -and $e -gt $s) { [pscustomobject]@{ s = $s; e = $e } }
        })
    $used = {
        param([DateTime]$T)
        $from = $T.AddSeconds($CapSec - $WindowSec)
        $sum = 0.0
        foreach ($r in $rows) {
            $a = $(if ($r.s -gt $from) { $r.s } else { $from }); $z = $(if ($r.e -lt $T) { $r.e } else { $T })
            if ($z -gt $a) { $sum += ($z - $a).TotalSeconds }
        }
        $sum
    }
    $lastEnd = $(if ($rows.Count -gt 0) { ($rows | Sort-Object e | Select-Object -Last 1).e } else { $null })
    $t = $now; $reason = 'NONE'
    if ($null -ne $lastEnd -and $lastEnd.AddSeconds($CooldownSec) -gt $t) { $t = $lastEnd.AddSeconds($CooldownSec); $reason = 'COOLDOWN' }
    $limit = $t.AddSeconds($WindowSec)
    while ((& $used $t) + $CapSec -gt $BudgetSec -and $t -lt $limit) { $t = $t.AddSeconds($StepSec); $reason = 'BUDGET' }
    $u = [int][Math]::Round((& $used $t))
    [pscustomobject]@{ reason = $reason; waitSec = [int][Math]::Ceiling(($t - $now).TotalSeconds); openUtc = $t; usedSec = $u; budgetRoomSec = [int][Math]::Min($CapSec, $BudgetSec - $u); lastEndUtc = $lastEnd }
}

function ConvertTo-VenueStartCapTime {
    <#
    .SYNOPSIS
    BENCH-START-CAP-FROM-LEG-COUNT-1 r2 (adversary A2/A3): THE one time parser of the start cap, shared by Get-VenueRunStartCap and Get-VenueStartCap.ps1. It is ConvertTo-VenueUtc
    (a DateTime, a DateTimeOffset or text), with one rule: a time WITHOUT a zone is UTC, on every host (a text with an offset keeps it). Text that is not a time is a typed refusal,
    START_CAP_BAD_TIME name=<which input>, never a silent $null that would skip a safety bound.
    #>
    param($Value, [string]$Name = 'time')
    $u = ConvertTo-VenueUtc $Value
    if ($null -eq $u) { throw "START_CAP_BAD_TIME name=$Name value='$("$Value" -replace '\s+', ' ')' (not a date and time; a time without a zone is read as UTC)" }
    $u
}

# BENCH-START-CAP-FROM-LEG-COUNT-1: the two measured constants behind a venue run's start cap. Evidence (Bachelor, PLAYBACK-PRESENT-TAIL-TIMING-1 r1b batch-01..03 and
# PLAYBACK-CUDA-FULLSCREEN-BLUR-UPLOAD-STALL-POST-502-1 r3 B01, legs of playSeconds 25): consecutive LEG RAN lines are 225-236 s apart (median ~232 s; r3 228 s per leg over
# an 8-leg batch), so a leg costs its playSeconds plus ~207 s of quiet probe, preload, launch and receipt: 210 s. A lease open or close costs ~35-40 s (batch-01 opens
# 35 s after BATCH_START and ends 5 s after the last leg).
$script:VenueLegOverheadSec = 210
$script:VenueBatchOpenCloseSec = 40

function Get-VenueRunStartCap {
    <#
    .SYNOPSIS
    BENCH-START-CAP-FROM-LEG-COUNT-1: the START CAP of a venue run (the instant after which the driver starts no further batch), sized from the PLANNED LEG COUNT and
    the per-leg duration instead of a hand-typed window (the 38 min / 29 min windows that cut BLUR r3 after one batch and PRESENT-TAIL #720 at 8 of 12 cells).
    cap = the projected end of the last planned leg + a margin (-MarginPct of the span, at least -MinMarginSec). The projection replays the lease rules the batch runner
    lives by with the pure Get-VenueLeaseBudgetWait: a lease is at most -CapSec, a leg starts only while the lease has its leg budget + -LeaseMarginSec of room, the next
    lease waits out the cooldown and the 3 h budget (so the budget waits are inside the projection, not a surprise at the cap).
    A leg costs -PlaySeconds + -LegOverheadSec (the leg spec's seconds plus the measured per-leg overhead, $script:VenueLegOverheadSec by default) + -LegCooldownSec (the runner's
    own -CooldownSec, slept inside the lease after every completed leg while work remains). The leg budget the start test uses is the larger of -LegBudgetSec and one leg's cost.
    A lease that cannot hold even one leg (a cap or budget room too small) is not forced to make progress: the function throws START_CAP_UNSIZABLE with the numbers, and so
    does arithmetic that leaves the DateTime range. A caller that passed -ExplicitCapUtc is not stopped by that: its cap is kept and the line says projection=UNSIZABLE.
    -LegPlaySeconds (r2, adversary A1): the PER-LEG play seconds in plan order (one per leg, each 1..36000, in double before any integer cast). With it each leg strides by ITS OWN
    seconds + overhead + cooldown, so a plan of long legs then short ones is not spread at its mean (the mean strode long legs too tightly and projected fewer batches than the
    runner's admission needs). Without it every leg is -PlaySeconds. The start test keeps the static budget of the LONGEST leg (>= the runner's, which grows to it), so the
    projected batch count is never below the runner's. A bad value or a count that is not -LegCount is START_CAP_BAD_LEG / START_CAP_USAGE.
    Times (-NowUtc, -HardBoundUtc, -ExplicitCapUtc) all go through ConvertTo-VenueStartCapTime: a zoneless time is UTC, an unparseable one is START_CAP_BAD_TIME (r2, A2/A3).
    -ExplicitCapUtc: the caller's own cap is kept exactly (source explicit); the computed value is reported beside it and never replaces it.
    -HardBoundUtc: an existing safety bound (the run's hard end, a lease notAfterUtc). The computed cap never extends past it: it is clamped and the typed line
    START_CAP_CLAMPED_TO_HARD_BOUND says so (projectedPastBound=1 when the last planned leg would START after the bound).
    Pure: -NowUtc and -Leases (earlier leases, @{ startUtc; endUtc }) are passed in.
    .OUTPUTS
    [pscustomobject]@{ capUtc; source (computed | clamped | explicit); computedCapUtc ($null when unsizable under an explicit cap); projectedEndUtc; spanSec; batches; legWallSec; waitSec; marginSec; clamped; projectedPastBound; lines (typed log lines); line (the START_CAP line) }
    #>
    param([Parameter(Mandatory)]$NowUtc, [Parameter(Mandatory)][ValidateRange(1, 10000)][int]$LegCount,
        [ValidateRange(1, 36000)][int]$PlaySeconds = 25, [ValidateRange(0, 36000)][int]$LegOverheadSec = $script:VenueLegOverheadSec,
        [ValidateRange(0, 3600)][int]$LegCooldownSec = 0, [ValidateRange(0, 36000)][int]$MaxPlaySeconds = 0,
        [ValidateRange(0, 3600)][int]$BatchOpenCloseSec = $script:VenueBatchOpenCloseSec,
        [object[]]$Leases = @(), [int]$CapSec = 2700, [int]$CooldownSec = 1800, [int]$WindowSec = 10800, [int]$BudgetSec = 5400,
        [ValidateRange(60, 2700)][int]$LegBudgetSec = 360, [ValidateRange(0, 900)][int]$LeaseMarginSec = 120,
        [ValidateRange(0, 500)][int]$MarginPct = 20, [ValidateRange(0, 86400)][int]$MinMarginSec = 600,
        $HardBoundUtc = $null, $ExplicitCapUtc = $null, [object[]]$LegPlaySeconds = @())
    $now = ConvertTo-VenueStartCapTime $NowUtc 'NowUtc'
    # whole seconds read as yyyy-MM-ddTHH:mm:ssZ; an instant with sub-second ticks (a caller's explicit cap) keeps them, so the line never moves it
    $fmt = { param($d) $u = $d.ToUniversalTime(); $u.ToString($(if (($u.Ticks % 10000000) -ne 0) { "yyyy-MM-dd'T'HH:mm:ss.FFFFFFF'Z'" } else { "yyyy-MM-dd'T'HH:mm:ss'Z'" }), [Globalization.CultureInfo]::InvariantCulture) }
    [long]$legWall = [long]$PlaySeconds + $LegOverheadSec + $LegCooldownSec
    # a bound or cap that is not a time is a typed refusal (A2): never a $null that silently skips the clamp, and refused even when a valid explicit cap would stand
    $hard = $(if ($null -ne $HardBoundUtc -and "$HardBoundUtc" -ne '') { ConvertTo-VenueStartCapTime $HardBoundUtc 'HardBoundUtc' } else { $null })
    $hasExplicit = ($null -ne $ExplicitCapUtc -and "$ExplicitCapUtc" -ne '')
    $explicit = $(if ($hasExplicit) { ConvertTo-VenueStartCapTime $ExplicitCapUtc 'ExplicitCapUtc' } else { $null })
    # the per-leg seconds (A1/A4): each is range-checked in [double] before it is rounded into a whole second the way the runner's [int] cast rounds it (r3, adversary pass 2 A3: the runner
    # reads 2450.1 as 2450, and a rounded-UP 2451 s refused a leg the runner holds in a 2700 s lease). A null list is no list (advisory A5: it passed the count check and left legWallSec 210).
    [long[]]$legSecs = @()
    if ($null -ne $LegPlaySeconds -and @($LegPlaySeconds).Count -gt 0) {
        if (@($LegPlaySeconds).Count -ne $LegCount) { throw "START_CAP_USAGE -LegPlaySeconds names $(@($LegPlaySeconds).Count) legs but -LegCount is $LegCount" }
        $legSecs = @(foreach ($x in $LegPlaySeconds) {
                $d = [double]::NaN
                try { $d = [double]$x } catch { $d = [double]::NaN }
                if (-not ($d -ge 1 -and $d -le 36000)) { throw "START_CAP_BAD_LEG a leg's play seconds '$x' is not a number from 1 to 36000" }
                [long][Math]::Round($d, [MidpointRounding]::ToEven)
            })
        [long]$legWall = [long][Math]::Ceiling(($legSecs | Measure-Object -Average).Average) + $LegOverheadSec + $LegCooldownSec
    }
    $t = $now; $batches = 0; [long]$waitTotal = 0; $span = [long]0; $margin = [long]0; $computed = $null; $lastLegStart = $now; $projErr = $null
    try {
        # each leg's own run time (its play seconds + the measured overhead), in plan order: the per-leg list when the caller has one (A1), else every leg is -PlaySeconds
        [long[]]$runs = $(if ($legSecs.Count -gt 0) { @($legSecs | ForEach-Object { [long]$_ + $LegOverheadSec }) } else { @(1..$LegCount | ForEach-Object { [long]$PlaySeconds + $LegOverheadSec }) })
        # a leg starts only with its leg budget + the lease margin still ahead of it. The runner's leg budget grows to the LONGEST leg seen (Invoke-VenueLeaseBatch.ps1, up to 2700 s),
        # so the start test uses the longest planned leg (a static budget, never below the runner's), not the mean
        [long]$longestRun = [Math]::Max(([long[]]$runs | Measure-Object -Maximum).Maximum, $(if ($MaxPlaySeconds -gt 0) { [long]$MaxPlaySeconds + $LegOverheadSec } else { 0 }))
        [long]$legBudget = [Math]::Min(2700, [Math]::Max([long]$LegBudgetSec, $longestRun))
        if ($longestRun -gt 2700) { throw "the longest planned leg needs $longestRun s (playSeconds $([long]$longestRun - $LegOverheadSec) + overhead $LegOverheadSec), more than the 2700 s a lease can hold" }
        # The projection is replayed under TWO leg-budget models and the LATER end wins (adversary r2 A1: a rolling-budget plan ends hours later when the leases are cut differently):
        #   static   - the budget is the longest planned leg from the first lease on (never below the runner's, so the batch count is never below the runner's admission count);
        #   adaptive - the runner's own rule: it starts at -LegBudgetSec and grows to a completed leg's seconds (min 2700), so early leases admit more legs and later ones fewer.
        # The adaptive replay takes a leg's seconds as its run time (play + overhead), the same timing the lease ledger rows use.
        $simulate = {
            param([bool]$Adaptive)
            $rows = [System.Collections.Generic.List[object]]::new(); foreach ($l in @($Leases)) { if ($null -ne $l) { $rows.Add($l) } }
            [long]$lb = $(if ($Adaptive) { [Math]::Min(2700, [long]$LegBudgetSec) } else { $legBudget })
            $tt = $now; $nb = 0; [long]$wt = 0; $lastStart = $now; [int]$next = 0
            while ($next -lt $LegCount) {
                $w = Get-VenueLeaseBudgetWait -Leases @($rows) -NowUtc $tt -CapSec $CapSec -CooldownSec $CooldownSec -WindowSec $WindowSec -BudgetSec $BudgetSec
                [long]$room = [Math]::Min([long]$CapSec, [long]$w.budgetRoomSec)
                [long]$need = $LeaseMarginSec + $lb + $BatchOpenCloseSec
                if ($room -lt $need) { throw "a lease holds at most roomSec=$room (capSec=$CapSec, budgetRoomSec=$($w.budgetRoomSec)) and one leg needs $need s (leaseMarginSec=$LeaseMarginSec + legBudgetSec=$lb + openCloseSec=$BatchOpenCloseSec): no leg fits a lease" }
                # leg k of a lease starts at open + OpenClose + the walls (run + the runner's sleep) of the legs before it, and is admitted while that start is within room - margin - leg budget
                [long]$lastStartOff = $BatchOpenCloseSec; [long]$off = $BatchOpenCloseSec; $first = $true; $expired = $false
                while ($next -lt $LegCount -and ($first -or $off -le ($room - $LeaseMarginSec - $lb))) {
                    # r3 (adversary A1, pass 1): a leg that cannot END inside the lease's room never completes there. As the first leg of a lease it can complete in no lease at all
                    # (the same room every time), so the plan is unsizable. As a later leg the runner still starts it (the start test only looks at the leg budget it knows so far),
                    # the lease expires under it (the lease is clamped, the child is bounded to the expiry: LEASE_EXPIRED, outcome INVALID, uncounted, NEVER re-run: Invoke-VenueLeaseBatch.ps1
                    # removes it from the pending list and ends the batch). So the leg is consumed, the lease ends at its room, the leg budget does not grow (the leg did not complete), and
                    # the next lease starts with the following leg (adversary pass 2 A2: a retry of the expired leg was an invented batch).
                    if (($off + $runs[$next]) -gt $room) {
                        if ($first) { throw "a lease holds at most roomSec=$room (capSec=$CapSec, budgetRoomSec=$($w.budgetRoomSec)) and the next leg needs $($BatchOpenCloseSec + $runs[$next]) s (openCloseSec=$BatchOpenCloseSec + the leg's run $($runs[$next]) s = playSeconds + overhead $LegOverheadSec): no leg fits a lease" }
                        $lastStartOff = $off; $expired = $true; $next++; break
                    }
                    $lastStartOff = $off; $off += $runs[$next] + $LegCooldownSec
                    if ($Adaptive) { $lb = [Math]::Min(2700, [Math]::Max($lb, $runs[$next])) }
                    $next++; $first = $false
                }
                $lastStart = $w.openUtc.AddSeconds($lastStartOff)
                # the lease ends after its last leg (the runner's own sleep follows a leg only while work remains, and the lease never outlasts its room); a leg cut by the expiry ends it at its room
                [long]$inLease = $(if ($expired) { $room } else { $lastStartOff + $runs[$next - 1] + $(if ($next -lt $LegCount) { $LegCooldownSec } else { 0 }) })
                # the runner's sleep after a leg is not cut short by the lease and it records the close it made after the sleep, so the ledger row (what the cooldown and the budget count)
                # and the time cursor both run to the end of the whole in-lease time, even past the lease's room
                $rows.Add([pscustomobject]@{ startUtc = $w.openUtc; endUtc = $w.openUtc.AddSeconds($inLease) })
                $wt += $w.waitSec; $nb++; $tt = $w.openUtc.AddSeconds($inLease)
            }
            [pscustomobject]@{ t = $tt; batches = $nb; wait = $wt; lastLegStart = $lastStart }
        }
        # r3 (adversary A1): the ADAPTIVE replay is the runner's own admission, so it alone decides whether the plan is sizable (its refusal is the one reported). The static replay is the
        # conservative second model: its budget is the longest leg from the first lease on, which the runner only reaches after that leg ran, so "no leg fits" there is dropped, not thrown,
        # and the adaptive end stands. When both succeed the later end still wins.
        $simAdaptive = & $simulate $true
        $simStatic = $null
        try { $simStatic = & $simulate $false } catch { $simStatic = $null }
        $pick = $(if ($null -ne $simStatic -and $simStatic.t -ge $simAdaptive.t) { $simStatic } else { $simAdaptive })
        $t = $pick.t; $batches = $(if ($null -ne $simStatic) { [Math]::Max($simStatic.batches, $simAdaptive.batches) } else { $simAdaptive.batches }); $waitTotal = $pick.wait; $lastLegStart = $pick.lastLegStart
        $span = [long][Math]::Ceiling(($t - $now).TotalSeconds)
        $margin = [Math]::Max([long]$MinMarginSec, [long][Math]::Ceiling($span * $MarginPct / 100.0))
        $computed = $t.AddSeconds($margin)
    } catch { $projErr = $_.Exception.Message }
    if ($null -ne $projErr -and -not $hasExplicit) { throw "START_CAP_UNSIZABLE legs=$LegCount legWallSec=$legWall $projErr" }
    $cap = $computed; $source = 'computed'; $clamped = $false; $lines = [System.Collections.Generic.List[string]]::new()
    $pastBound = $false
    if ($null -ne $computed -and $null -ne $hard -and $computed -gt $hard) {
        $cap = $hard; $source = 'clamped'; $clamped = $true; $pastBound = ($lastLegStart -gt $hard)
        $lines.Add("START_CAP_CLAMPED_TO_HARD_BOUND computedCapUtc=$(& $fmt $computed) hardBoundUtc=$(& $fmt $hard) projectedEndUtc=$(& $fmt $t) lastLegStartUtc=$(& $fmt $lastLegStart) projectedPastBound=$([int]$pastBound) (the existing bound wins; the cap is not extended past it)")
    }
    if ($hasExplicit) { $cap = $explicit; $source = 'explicit' }
    $proj = $(if ($null -ne $projErr) { " projection=UNSIZABLE reason=$($projErr -replace '\s+', ' ')" } else { " projectedEndUtc=$(& $fmt $t) spanSec=$span marginSec=$margin computedCapUtc=$(& $fmt $computed)" })
    $line = "START_CAP source=$source capUtc=$(& $fmt $cap) legs=$LegCount playSec=$PlaySeconds legOverheadSec=$LegOverheadSec legCooldownSec=$LegCooldownSec legWallSec=$legWall batches=$batches waitSec=$waitTotal$proj$(if ($null -ne $hard) { " hardBoundUtc=$(& $fmt $hard)" })"
    $lines.Insert(0, $line)
    [pscustomobject]@{ capUtc = $cap; capText = (& $fmt $cap); source = $source; computedCapUtc = $computed; projectedEndUtc = $t; spanSec = $span; batches = $batches; legWallSec = $legWall; waitSec = $waitTotal; marginSec = $margin
        clamped = $clamped; projectedPastBound = $pastBound; lines = @($lines); line = $line }
}

function Get-VenueLegPlaySeconds {
    <#
    .SYNOPSIS
    The playSeconds of a dual-venue leg spec (the leg spec's own seconds, the first input of the start cap), read the way the runner reads it: Invoke-VenueLeg and the plan
    preflight cast it with [int], so a JSON number or a numeric string both count. $null when the file is missing, not JSON, or has no positive value up to 36000.
    #>
    param([string]$SpecPath)
    try {
        if (-not $SpecPath -or -not (Test-Path -LiteralPath $SpecPath -PathType Leaf)) { return $null }
        # -NoEnumerate, as the runner's preflight reads a spec: a one-element array root stays an array and is not a leg spec
        try { $j = Get-Content -LiteralPath $SpecPath -Raw -ErrorAction Stop | ConvertFrom-Json -NoEnumerate -ErrorAction Stop } catch { return $null }
        if ($null -eq $j -or $j -isnot [System.Management.Automation.PSCustomObject] -or -not $j.PSObject.Properties['playSeconds']) { return $null }
        $v = $j.playSeconds
        if ($null -eq $v -or $v -is [bool]) { return $null }
        # r2 (adversary A4): the value is read as a [double] and range-checked BEFORE any integer cast, so 2147483647.1 (an Int32 cast that works, a Ceiling that does not) is
        # unreadable, not an exception. A number is that double; a string is parsed as a double (so "1,200" is 1200), and only text that is no decimal number ("0x4b0") falls back
        # to the runner's own [int] cast (Invoke-VenueLeg, the plan preflight), whose result is range-checked as well. A number is rounded to a whole second the way that cast rounds it (to nearest, ties to even; r3 A3).
        $d = [double]::NaN
        if ($v -is [double] -or $v -is [decimal] -or $v -is [int] -or $v -is [long] -or $v -is [single] -or $v -is [System.Numerics.BigInteger]) { $d = [double]$v }
        elseif ($v -is [string]) {
            $parsed = [double]::NaN
            if ([double]::TryParse($v, [Globalization.NumberStyles]'Float, AllowThousands', [Globalization.CultureInfo]::InvariantCulture, [ref]$parsed)) { $d = $parsed }
            else { try { $d = [double][int]$v } catch { return $null } }
        }
        else { return $null }
        if (-not ($d -gt 0 -and $d -le 36000)) { return $null }
        # r3 (adversary pass 2 A3): rounded the way the runner's [int] cast rounds it (to nearest, ties to even), not up: 2450.1 is the 2450 s the runner plays
        $secs = [int][Math]::Round($d, [MidpointRounding]::ToEven)
        if ($secs -lt 1) { return $null }
        $secs
    } catch { return $null }
}

function Get-VenuePlanPlaySeconds {
    <#
    .SYNOPSIS
    The per-leg play seconds of a whole plan for the start cap: the mean (rounded up) of the legs whose spec could be read. A leg whose spec cannot be read is counted at the
    LONGEST readable leg (never at the default, which would shorten the cap); when no leg can be read the default (25) stands. Every unreadable spec is said, not hidden.
    .OUTPUTS
    [pscustomobject]@{ playSeconds; unknown (count of specs not read); known; line ($null, or the typed START_CAP_PLAYSECONDS_UNKNOWN line) }
    #>
    param([string[]]$SpecPaths = @(), [int]$Default = 25)
    $vals = @(foreach ($p in @($SpecPaths)) { Get-VenueLegPlaySeconds -SpecPath $p })
    $known = @($vals | Where-Object { $null -ne $_ })
    $unknown = @($SpecPaths).Count - $known.Count
    if ($known.Count -eq 0) {
        $line = $(if (@($SpecPaths).Count -gt 0) { "START_CAP_PLAYSECONDS_UNKNOWN unknown=$unknown known=0 usedSec=$Default (no leg spec could be read: the default stands)" } else { $null })
        return [pscustomobject]@{ playSeconds = $Default; maxPlaySeconds = $Default; unknown = $unknown; known = 0; line = $line; legSeconds = @() }
    }
    $max = [int](($known | Measure-Object -Maximum).Maximum)
    $sum = [double](($known | Measure-Object -Sum).Sum) + [double]$unknown * $max
    $mean = [int][Math]::Ceiling($sum / [double]@($SpecPaths).Count)
    $line = $(if ($unknown -gt 0) { "START_CAP_PLAYSECONDS_UNKNOWN unknown=$unknown known=$($known.Count) usedForUnknownSec=$max (an unreadable spec counts at the longest readable leg)" } else { $null })
    # r2 (A1): the per-leg seconds in plan order, an unreadable leg at the longest readable one; the start cap strides each leg by its own, not by the mean
    $legSeconds = @(foreach ($x in $vals) { if ($null -ne $x) { [int]$x } else { $max } })
    [pscustomobject]@{ playSeconds = $mean; maxPlaySeconds = $max; unknown = $unknown; known = $known.Count; line = $line; legSeconds = $legSeconds }
}

function Get-VenueLeaseCaps {
    <#
    .SYNOPSIS
    BACHELOR-DEDICATED-CAPS-RUNNER-1: Bachelor's heavy-slot.py lease caps, read from the text of its heavy-slot.lease.json (printed by the runner's exempt probe job) with
    the rules heavy-slot.py applies: enabled is true; max_minutes, pending_max_minutes, cooldown_minutes, max_fraction_per_3h and renew_stale_s are numbers >= 0;
    max_minutes > 0. Anything else (empty, missing file, not JSON, invalid) is the FALLBACK: the old mirrored constants, which are the tightest the owner ever set, so
    an unreadable file never loosens a cap. cooldown = cooldown_minutes*60, budget = max_fraction_per_3h*10800 (at most 10800), cap = min(MaxCapSec, max_minutes*60).
    r2 (CoS/Dot B1 on affa0d1a): the budget basis is ALWAYS the fixed 3 h window heavy-slot.py uses (10800 s), never the caller's -WindowSec, so a caller can never loosen
    it: a longer -WindowSec leaves the budget alone (Get-VenueLeaseBudgetWait then counts more of the earlier leases against it, which only tightens), and a shorter one
    can only shrink it (fraction * that window, never above the 3 h figure).
    r2 (B1b): a cooldown is never silently shortened. cooldown_minutes*60 is kept exactly (2880 min = 172800 s); only a value no int of seconds can hold is
    unrepresentable, and that is the FALLBACK (reason cooldown_minutes-unrepresentable), the old constants, logged as capsFallbackReason.
    .OUTPUTS
    [pscustomobject]@{ source (live | fallback); reason ($null when live); cooldownSec; budgetSec; capSec }
    #>
    param([AllowEmptyString()][AllowNull()][string]$Text = '', [int]$WindowSec = 10800, [int]$FallbackCooldownSec = 1800, [int]$FallbackBudgetSec = 5400, [int]$MaxCapSec = 2700,
        [int]$BudgetBasisSec = 10800)
    $fallback = { param([string]$Why) [pscustomobject]@{ source = 'fallback'; reason = $Why; cooldownSec = $FallbackCooldownSec; budgetSec = $FallbackBudgetSec; capSec = $MaxCapSec } }
    if ([string]::IsNullOrWhiteSpace($Text)) { return (& $fallback 'probe-printed-nothing') }
    $j = try { $Text | ConvertFrom-Json -ErrorAction Stop } catch { $null }
    if ($null -eq $j -or $j -isnot [pscustomobject]) { return (& $fallback 'not-a-json-object') }
    if ($j.enabled -isnot [bool] -or -not $j.enabled) { return (& $fallback 'enabled-is-not-true') }
    $v = @{}
    foreach ($k in 'max_minutes', 'pending_max_minutes', 'cooldown_minutes', 'max_fraction_per_3h', 'renew_stale_s') {
        $x = $j.$k
        $num = ($x -is [int] -or $x -is [long] -or $x -is [double] -or $x -is [decimal])
        if (-not $num -or $x -lt 0) { return (& $fallback "$k-is-not-a-number-at-least-0") }
        $v[$k] = [double]$x
    }
    if ($v['max_minutes'] -le 0) { return (& $fallback 'max_minutes-is-not-above-0') }
    $cooldownSec = [Math]::Ceiling($v['cooldown_minutes'] * 60)
    if ($cooldownSec -gt [int]::MaxValue) { return (& $fallback 'cooldown_minutes-unrepresentable') }
    $f = $v['max_fraction_per_3h']
    $fixedBudget = [Math]::Min($BudgetBasisSec, $f * $BudgetBasisSec)
    $windowBudget = [Math]::Min($WindowSec, $f * $WindowSec)
    [pscustomobject]@{ source = 'live'; reason = $null
        cooldownSec = [int]$cooldownSec
        budgetSec = [int][Math]::Floor([Math]::Min($fixedBudget, $windowBudget))
        capSec = [int][Math]::Floor([Math]::Min($MaxCapSec, $v['max_minutes'] * 60)) }
}

function New-VenueCapsProbeId {
    <#
    .SYNOPSIS
    The job id of the run's one caps probe: venue-quiet-probe-caps-<UTC stamp>-<12 hex of a fresh GUID>. The stamp alone is one-second resolution, so two runs that start in
    the same second would submit the same id (UmRunDrop refuses a job id already in use, and the run would read the fallback caps). Still matches the agent's
    GateExemptJobPattern ^(venue-quiet-probe|agent-swap)- and UmRunDrop's job id rule ^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$.
    #>
    'venue-quiet-probe-caps-' + [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssZ') + '-' + [Guid]::NewGuid().ToString('N').Substring(0, 12)
}

function Resolve-VenueLeaseCaps {
    <#
    .SYNOPSIS
    The caps a run uses: the live ones (Get-VenueLeaseCaps), unless the caller passed one explicitly. A caller may only TIGHTEN: a cooldown shorter than the live one, or a
    budget above it, is LEASE_CAP_RELAXED, except with -AllowRelax (an offline stub um-run, the old shortening rule). The lease cap is the smaller of -CapSec and the live one.
    .OUTPUTS
    [pscustomobject]@{ ok; error; cooldownSec; budgetSec; capSec }
    #>
    param([Parameter(Mandatory)]$Caps, [int]$CooldownSec, [bool]$CooldownExplicit = $false, [int]$BudgetSec, [bool]$BudgetExplicit = $false, [int]$CapSec = 2700, [bool]$AllowRelax = $false)
    $bad = { param([string]$Msg) [pscustomobject]@{ ok = $false; error = "LEASE_CAP_RELAXED $Msg"; cooldownSec = $null; budgetSec = $null; capSec = $null } }
    $cd = $Caps.cooldownSec; $bud = $Caps.budgetSec
    if ($CooldownExplicit) {
        if ($CooldownSec -lt $Caps.cooldownSec -and -not $AllowRelax) { return (& $bad "-LeaseCooldownSec $CooldownSec is shorter than Bachelor's cooldown ($($Caps.cooldownSec) s, source=$($Caps.source))") }
        $cd = $CooldownSec
    }
    if ($BudgetExplicit) {
        if ($BudgetSec -gt $Caps.budgetSec -and -not $AllowRelax) { return (& $bad "-LeaseBudgetSec $BudgetSec is above Bachelor's budget ($($Caps.budgetSec) s per window, source=$($Caps.source))") }
        $bud = $BudgetSec
    }
    [pscustomobject]@{ ok = $true; error = $null; cooldownSec = [int]$cd; budgetSec = [int]$bud; capSec = [int][Math]::Min($CapSec, $Caps.capSec) }
}

$script:VenueProcessTreeModulePath = Join-Path $PSScriptRoot '..\bachelor\AttrCudaArtifacts.psm1'
function Get-VenueProcessTreeHelperSource {
    # EXPORT-KILL-DESCENDANT-CONFIRM-1: the verbatim text of Get-AttrCudaProcessTreeSnapshot and Wait-AttrCudaProcessTreeGone, extracted from AttrCudaArtifacts.psm1 by the same
    # column-0 contract as Get-VenueClaimShapeSource (read as text, never imported: this module imports nothing from the bachelor tree). It is read before a bounded child
    # starts (r7, sol r6d B2); a file that will not read or a missing function throws, and the caller then counts the tree as unknown (an unconfirmed kill on timeout).
    param([string]$Path = $script:VenueProcessTreeModulePath)
    $src = [IO.File]::ReadAllText($Path)
    @(foreach ($name in 'Get-AttrCudaProcessTreeSnapshot', 'Wait-AttrCudaProcessTreeGone') {
        $mm = [regex]::Match($src, '(?ms)^function\s+' + [regex]::Escape($name) + '\s*\{.*?^\}')
        if (-not $mm.Success) { throw "VENUE_PROCESS_TREE_HELPER_MISSING AttrCudaArtifacts.psm1 defines no extractable $name" }
        $mm.Value
    }) -join "`n`n"
}
# r7b (adversary A2 on 1413e30f): the two helpers are read and defined ONCE, when this module loads, so no Invoke-VenueBoundedProcess call pays a file read: not before
# its child starts (that delayed a start its caller timed against an absolute deadline) and not after the timeout (that spent the cleanup allowance before the kill,
# sol r6d B2). They stay module-private (Export-ModuleMember names neither). A source that will not load leaves every timed-out tree unknown: an unconfirmed kill.
$script:VenueProcessTreeHelpersLoaded = $false
$script:VenueBaseline = $null
$script:VenueBaselineClock = $null
try { . ([scriptblock]::Create((Get-VenueProcessTreeHelperSource))); $script:VenueProcessTreeHelpersLoaded = $true } catch { $script:VenueProcessTreeHelpersLoaded = $false }

# R2-RESIDUE-2 r1 (test seams, module-private, never exported): the ONE clock of an Invoke-VenueBoundedProcess call and its timed wait for the root's exit. A test replaces either in the
# module's own scope to place a clock read or an exit on either side of the bound without a real sleep; production behavior is the Stopwatch and Process.WaitForExit.
function New-VenueBoundedClock { [Diagnostics.Stopwatch]::StartNew() }
# R2-RESIDUE-3 r2 (adversary A1 on 3853fb75): the wait takes the caller's clock and the ABSOLUTE bound on it, and reads the clock ONCE here, at the dispatch, so a caller suspended between its own
# earlier read and this call hands the wait nothing stale: the grant is the whole milliseconds left NOW, rounded up (nothing left grants no wait).
function Wait-VenueBoundedExit { param([Parameter(Mandatory)]$Process, [Parameter(Mandatory)][scriptblock]$Clock, [Parameter(Mandatory)][double]$BoundMs) $leftMs = $BoundMs - [double](& $Clock); if ($leftMs -le 0.0) { return $false }; [bool]$Process.WaitForExit([int][Math]::Ceiling($leftMs)) }

# VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1: the kill of a timed-out child is confirmed from a Windows JOB OBJECT the root is in before it runs. Every process a member starts is
# in the job (no breakaway limit is set, so none can leave it), so "the job has no active process" proves the whole tree gone, orphans included, with no ancestry guess. The process-listing
# proof (Wait-AttrCudaProcessTreeGone) could not tell an orphaned descendant from an unrelated process started on the host after its listing (a grandchild of a new process is unproven), so
# on a busy host every healthy kill read UNCONFIRMED after spending the whole cleanup budget (measured: survivors were other lanes' cmd->pwsh->pwsh and node->codex chains). The type is
# compiled once per process on a background runspace (r1 fix 1, below), and only a call granted 5 s or more (the census's own gate) uses it; a compile, a CreateJobObject or a suspended start that fails
# leaves the job unused and the call falls back to the listing proof, exactly as before. Nothing changes for a child that exits inside its bound.
# r2 (adversary A1 on 5feffadf): r1 put the root in the job right AFTER Process.Start, and checked only the root's direct children: a grandchild started in that window whose parent then
# exited (root -> cmd `start /b ping`, cmd exits) was outside the job and named no live parent, so the job read empty while it ran and the kill was "confirmed". The root is now created
# SUSPENDED, assigned, and only then resumed (DualVenueRunner.psm1 Start-DvGitInJob, the one implementation of that start), so no process of its tree can predate the assignment. The r1
# direct-children check and its held console host are gone with the window: the root's conhost.exe is started by the root itself as it initializes, so after the resume it is in the job
# too (measured: 8 of 8 starts, the first one cold, read root + conhost + cmd + ping active in the job and 0 after the terminate; r2 run dir measure\probe-suspended-conhost.txt).
# r1 fix 1 (adversary A2 on 5feffadf): the compile is NEVER on a call's path. Add-Type is synchronous and has no bound (cold, it can outlast a whole -TimeoutSec), so it runs on a background
# runspace of this process, started by Initialize-VenueBoundedJobType (the runner starts it once when it loads, long before its first leg); a call only asks whether the type is loaded
# NOW and, until it is, uses the listing proof as before (r2: the same holds for the DualVenueRunner module, Test-VenueBoundedJobReady). $script:VenueBoundedJobType = $false turns the
# job off for this process (a start that threw; tests pin the listing path with it).
$script:VenueBoundedJobType = $null
$script:VenueBoundedJobCompile = $null
$script:VenueBoundedJobSource = @'
using System; using System.Runtime.InteropServices;
public static class MlvVenueBoundedJob {
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr CreateJobObjectW(IntPtr attributes, IntPtr name);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool TerminateJobObject(IntPtr job, uint exitCode);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool QueryInformationJobObject(IntPtr job, int infoClass, out Accounting info, int length, IntPtr returned);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr handle);
    [StructLayout(LayoutKind.Sequential)] struct Accounting { public long TotalUserTime, TotalKernelTime, ThisPeriodTotalUserTime, ThisPeriodTotalKernelTime; public uint TotalPageFaultCount, TotalProcesses, ActiveProcesses, TotalTerminatedProcesses; }
    public static IntPtr Create() { return CreateJobObjectW(IntPtr.Zero, IntPtr.Zero); }
    public static bool Terminate(IntPtr job) { return TerminateJobObject(job, 1); }
    // the processes of the job still running; -1 when the job cannot be read (the caller then confirms nothing)
    public static long Active(IntPtr job) { Accounting a; if (!QueryInformationJobObject(job, 1, out a, Marshal.SizeOf(typeof(Accounting)), IntPtr.Zero)) { return -1; } return a.ActiveProcesses; }
    public static void Close(IntPtr job) { if (job != IntPtr.Zero) { CloseHandle(job); } }
}
'@
# r17 fix iteration (adversary-0d01f992.json A4): the pump is its OWN source and its own Add-Type, so a host that already holds an older MlvVenueBoundedJob (compiled before
# this module was reloaded) still compiles it; the background compile below adds whichever of the two types is missing
$script:VenueLinePumpSource = @'
using System;
// VENUE-PLAN-CHECK-HASH-TIMEOUT-1 r17 (sol r16 B1): the hash child's output read as it ARRIVES, on a thread-pool read of its own, each line with the counter tick at which it was
// received. The waiter's own thread may be away (descheduled) when a line arrives; the line is then still known to have been DELIVERED by that tick, so a timely line the
// waiter reads late is never taken for a late delivery. NextAsync: the next [line, receivedTick] in order (line null at the output's end); faulted when the read failed.
public sealed class MlvVenueLinePump {
    readonly System.Collections.Concurrent.ConcurrentQueue<object[]> lines = new System.Collections.Concurrent.ConcurrentQueue<object[]>();
    readonly System.Threading.SemaphoreSlim count = new System.Threading.SemaphoreSlim(0);
    volatile Exception fault;
    public MlvVenueLinePump(System.IO.TextReader reader) {
        System.Threading.Tasks.Task.Run(async () => {
            try {
                while (true) {
                    string line = await reader.ReadLineAsync().ConfigureAwait(false);
                    lines.Enqueue(new object[] { line, System.Diagnostics.Stopwatch.GetTimestamp() });
                    count.Release();
                    if (line == null) { return; }
                }
            } catch (Exception e) { fault = e; count.Release(); }
        });
    }
    public System.Threading.Tasks.Task<object[]> NextAsync() {
        System.Threading.Tasks.Task wait = count.WaitAsync();
        if (wait.IsCompleted) { return Take(); }
        return System.Threading.Tasks.TaskExtensions.Unwrap(wait.ContinueWith(t => Take(), System.Threading.CancellationToken.None, System.Threading.Tasks.TaskContinuationOptions.ExecuteSynchronously, System.Threading.Tasks.TaskScheduler.Default));
    }
    System.Threading.Tasks.Task<object[]> Take() {
        object[] got;
        if (lines.TryDequeue(out got)) { return System.Threading.Tasks.Task.FromResult(got); }
        return System.Threading.Tasks.Task.FromException<object[]>(new System.IO.IOException("the hash child's output could not be read", fault));
    }
}
'@
# the background body: compile, then warm the methods once (JIT)
# r17 (adversary-0d01f992.json A4): then the line pump, when it is missing (its own Add-Type). A job type this script did not compile is not warmed, as before r17 (it was
# never touched once loaded: a test's hooked build of it must see no extra call)
$script:VenueBoundedJobCompileScript = 'param($Source, $PumpSource) if (-not (''MlvVenueBoundedJob'' -as [type])) { Add-Type -ErrorAction Stop -TypeDefinition $Source; $w = [MlvVenueBoundedJob]::Create(); [void][MlvVenueBoundedJob]::Active($w); [MlvVenueBoundedJob]::Close($w) }; if (-not (''MlvVenueLinePump'' -as [type])) { Add-Type -ErrorAction Stop -TypeDefinition $PumpSource }'
# r2: the DualVenueRunner module whose Start-DvGitInJob creates the root suspended in its job. Taken by Initialize-VenueBoundedJobType only (never on a call's path); $null until then,
# and a call with none uses the listing proof.
$script:VenueDvRunner = $null
function Start-VenueBoundedJobCompile {
    # Non-blocking and idempotent: starts the background compile once per process (a start that throws turns the job off), and returns whether the type is loaded NOW.
    if ($script:VenueBoundedJobType -eq $false) { return $false }
    # r17 (adversary-0d01f992.json A4): only both types loaded skip the compile; a job type alone (an older build of it) still starts the pump's
    if (('MlvVenueBoundedJob' -as [type]) -and ('MlvVenueLinePump' -as [type])) { return $true }
    if ($null -eq $script:VenueBoundedJobCompile) {
        try { $ps = [PowerShell]::Create(); [void]$ps.AddScript($script:VenueBoundedJobCompileScript).AddArgument($script:VenueBoundedJobSource).AddArgument($script:VenueLinePumpSource); $script:VenueBoundedJobCompile = [pscustomobject]@{ ps = $ps; async = $ps.BeginInvoke() } }
        catch { $script:VenueBoundedJobType = $false; return $false }
    }
    return [bool]('MlvVenueBoundedJob' -as [type])
}
function Initialize-VenueBoundedJobType {
    # The warm-up a caller runs once when it loads, never on a call's path (the runner after its DualVenueRunner import, Invoke-VenueChain.ps1 after its VenueChain import): takes hold of
    # the sibling DualVenueRunner.psm1 (the one already imported from that path, or imports it: about 0.4 s cold) and starts the compile. Idempotent; returns whether the job proof is
    # usable NOW. A runner module that cannot be had turns the job off for this process (the listing proof decides, as before).
    if ($script:VenueBoundedJobType -eq $false) { return $false }
    if ($null -eq $script:VenueDvRunner) {
        $path = Join-Path $PSScriptRoot 'DualVenueRunner.psm1'
        try {
            $held = @(Get-Module -Name DualVenueRunner | Where-Object { $_.Path -ieq $path }) | Select-Object -First 1
            if ($null -eq $held) { $held = Import-Module -Name $path -PassThru -DisableNameChecking -ErrorAction Stop }
            $script:VenueDvRunner = $held
        } catch { $script:VenueBoundedJobType = $false; return $false }
    }
    Start-VenueBoundedJobCompile
}
# On a call's path: never imports and never waits; starts the compile if nothing has (a later call can use it), and is true only when the type is loaded and the runner module is held.
function Test-VenueBoundedJobReady { (Start-VenueBoundedJobCompile) -and ($null -ne $script:VenueDvRunner) }
# Test seam (module-private, never exported): the job's confirmation. A test replaces it in the module's scope to make a job read as never empty (an injected unconfirmed kill).
# Production: poll the job's active count every 25 ms until the job is empty, never past -BoundMs on -Clock (the call's one cleanup budget); $true only for such a read inside the bound.
function Wait-VenueBoundedJobEmpty {
    param([Parameter(Mandatory)][IntPtr]$Job, [Parameter(Mandatory)][scriptblock]$Clock, [Parameter(Mandatory)][double]$BoundMs)
    # r3 (adversary A1 on 2670eaa9): the clock is read before EVERY query, so no query is made past -BoundMs, and the wait ends once less than 1 ms is left (Start-Sleep's smallest wait):
    # 2670eaa9 slept Max(1, Floor(left)) = 1 ms with 0.5 ms left and then queried the job past the bound.
    while ($true) {
        if ([double](& $Clock) -gt $BoundMs) { return $false }
        $active = [MlvVenueBoundedJob]::Active($Job)
        if ($active -eq 0) { return ([double](& $Clock) -le $BoundMs) }
        if ($active -lt 0) { return $false }
        $leftMs = $BoundMs - [double](& $Clock)
        if ($leftMs -lt 1.0) { return $false }
        Start-Sleep -Milliseconds ([int][Math]::Min(25.0, [Math]::Floor($leftMs)))
    }
}

function Invoke-VenueBoundedProcess {
    <#
    .SYNOPSIS
    Run one child process and give up on it after -TimeoutSec (the child and its tree are killed). .exit is $null when it timed out.
    .OUTPUTS
    [pscustomobject]@{ exit; timedOut; started; killConfirmed; stdout; stderr }. started is $false only when the process listing before the launch used the whole allowance: nothing was launched, timedOut is
    $true (the typed refusal) and killConfirmed is $false (no kill happened; a caller words it as not started). killConfirmed (EXPORT-VENUE-LEG-1 r11) is $true when the child exited on its own, or was killed and HasExited read true after the 15 s wait and every descendant recorded before the kill was seen gone (EXPORT-KILL-DESCENDANT-CONFIRM-1); a caller that
    must not leave a child behind reads it. VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1: when the root was started suspended in its job object (r2; after Initialize-VenueBoundedJobType), "every descendant gone" is
    the job reading no active process inside the same cleanup budget (the job is also terminated after Kill($true), which reaches orphans the tree kill cannot).
    #>
    param([Parameter(Mandatory)][string]$FilePath, [Parameter(Mandatory)][string[]]$ArgumentList, [Parameter(Mandatory)][ValidateRange(1, 86400)][int]$TimeoutSec,
          [ValidateRange(100, 60000)][int]$CleanupWaitMs = 15000)
    # r11 (adversary r11 A5, A6): after the bound, the kill wait and both stream waits share ONE budget ($CleanupWaitMs: they used to add up to 3 x 15 s past a caller's deadline), and a tree kill
    # that threw is never "confirmed" because the root happened to exit: killConfirmed needs no kill error AND the root gone.
    $psi = [Diagnostics.ProcessStartInfo]::new($FilePath)
    foreach ($a in $ArgumentList) { [void]$psi.ArgumentList.Add($a) }
    $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.RedirectStandardInput = $true; $psi.CreateNoWindow = $true
    # A1-CLOCK-FREE-ANCESTRY-1 r1: ancestry is proved from a listing of the identities (pid + creation stamp) taken BEFORE the root starts, never from comparing creation stamps. One listing is
    # reused for 30 s (a process in it was alive before ANY later root started, so reuse stays sound; a process started since is simply not an outsider: an unconfirmed kill, never a
    # false confirmation), so a quick child pays no scan. A listing that cannot be read is cached as unknown for the same 30 s: the tree is then unknown.
    # sol A2 on 91e548f8: the listing may not push this call past the caller's absolute deadline. It is refreshed only when the caller granted at least 3 s, under a 1 s CIM timeout, and the
    # time it took is taken OFF the child's wait below (the call still ends $TimeoutSec after it began); under 3 s the listing already cached (or none: an unknown tree on a timeout) is used.
    # r2 (sol r2 A4 on b428e461): ONE clock for the whole call, started first; the child's wait is what is left of -TimeoutSec after the listing, the launch and the stream setup, so none of them
    # can push a successful run past the caller's deadline. The census runs only when the caller granted 5 s or more (a cold listing costs up to its 1 s CIM timeout plus decoding).
    $censusClock = New-VenueBoundedClock
    # R2-RESIDUE-3 r2 (sol r8 A3): the snapshot helpers get this ONE clock and the ABSOLUTE bound on it ($TimeoutSec * 1000 for the call, -CleanupWaitMs for the cleanup), never a relative allowance:
    # a caller suspended between reading the allowance and the helper's first statement would otherwise hand over a figure that is already stale, and the helper's own stopwatch would read
    # the suspension as free time. Each helper decides at the moment of dispatch against this clock.
    $callMs = { $censusClock.Elapsed.TotalMilliseconds }.GetNewClosure()
    if ($script:VenueProcessTreeHelpersLoaded -and $TimeoutSec -ge 5 -and ($null -eq $script:VenueBaselineClock -or $script:VenueBaselineClock.Elapsed.TotalSeconds -gt 30)) {
        $script:VenueBaseline = $null
        try { $script:VenueBaseline = Get-AttrCudaProcessTreeSnapshot -BaselineOnly -OperationTimeoutSec 1 -BudgetMs ($TimeoutSec * 1000.0) -Clock $callMs } catch { $script:VenueBaseline = $null }
        $script:VenueBaselineClock = [Diagnostics.Stopwatch]::StartNew()
    } elseif ($TimeoutSec -lt 5 -and $null -ne $script:VenueBaselineClock -and $script:VenueBaselineClock.Elapsed.TotalSeconds -gt 30) {
        # sol r2-b A4 on ac0d5b6d: a short grant refreshes nothing, but it never reuses a listing older than 30 s either (none: an unknown tree on a timeout)
        $script:VenueBaseline = $null; $script:VenueBaselineClock = $null
    }
    # sol r2-b A2: a listing that returned after the caller's whole allowance starts no child (nothing was started, so nothing is left behind)
    # R2-RESIDUE-2 r1 (sol B3 = key3 H5): the typed refusal stays (timedOut), but nothing was launched, so no kill is claimed: started=$false and killConfirmed=$false (callers read started first)
    # VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1: whether the job proof is usable NOW (r1 fix 1, adversary A2: never waits for the compile, which runs on a background runspace; r2: never
    # imports the runner module either, Test-VenueBoundedJobReady)
    $jobReady = ($TimeoutSec -ge 5) -and (Test-VenueBoundedJobReady)
    if ($censusClock.Elapsed.TotalMilliseconds -ge $TimeoutSec * 1000.0) { return [pscustomobject]@{ exit = $null; timedOut = $true; started = $false; killConfirmed = $false; stdout = ''; stderr = '' } }
    # r2 (adversary A1 on 5feffadf): the root is created SUSPENDED, put in its job, and only then resumed (Start-DvGitInJob), so every process of its tree is in the job from its first
    # instruction and the job proves the tree. No child created (Start-DvGitInJob's $null), no native type, or no job: Process.Start and the listing proof, as before. A child that was
    # created but not started cleanly is already terminated with its job: one that failed before its resume (DV_GIT_START_FAILED, DV_GIT_JOB_ASSIGN_FAILED, DV_GIT_RESUME_FAILED) never
    # ran a single instruction, so the Process.Start fallback starts it once; one that failed after it (DV_GIT_STREAM_FAILED) did run, and the call throws rather than run it twice.
    # r2 fix 2 (adversary A1 on ca536acd): the start may be held up (scheduling, a slow CreateProcessW) past the call's allowance; the root is then never resumed (-BeforeResume reads
    # the call's ONE clock against its absolute bound, DV_GIT_RESUME_REFUSED) and the fallback Process.Start re-reads it too, so nothing is started after the allowance: both end as the
    # typed not-started refusal above (started=$false, timedOut=$true, killConfirmed=$false).
    $notStarted = [pscustomobject]@{ exit = $null; timedOut = $true; started = $false; killConfirmed = $false; stdout = ''; stderr = '' }
    $resumeInTime = { [double](& $callMs) -lt $TimeoutSec * 1000.0 }.GetNewClosure()
    $job = [IntPtr]::Zero; $jobProof = $false; $started = $null
    if ($jobReady) {
        try { $job = [MlvVenueBoundedJob]::Create() } catch { $job = [IntPtr]::Zero }
        if ($job -ne [IntPtr]::Zero) {
            try { $started = & $script:VenueDvRunner { param($j, $s, $b) $n = Get-DvJobNative; if ($null -ne $n) { Start-DvGitInJob -Native $n -Job $j -Psi $s -BeforeResume $b } } $job $psi $resumeInTime } catch { $started = $null }
            if ($null -ne $started -and $null -ne $started.Failure) {
                if ($started.Failure -ceq 'DV_GIT_RESUME_REFUSED') { [MlvVenueBoundedJob]::Close($job); return $notStarted }
                if ($started.Failure -ceq 'DV_GIT_STREAM_FAILED') { [MlvVenueBoundedJob]::Close($job); throw "VENUE_BOUNDED_START_FAILED the root ran but its output could not be read; it was terminated with its job ($($started.Detail))" }
                $started = $null
            }
            if ($null -eq $started) { [MlvVenueBoundedJob]::Close($job); $job = [IntPtr]::Zero } else { $jobProof = $true }
        }
    }
    if (-not $jobProof -and -not (& $resumeInTime)) { return $notStarted }
    if ($jobProof) {
        # Start-DvGitInJob closed the child's stdin (it reads EOF at once, as the Close() below gives it). Both streams are decoded as Process.Start decodes them: the console's output code page.
        $p = $started.Process
        $outReader = [IO.StreamReader]::new($started.Out, [Console]::OutputEncoding, $true); $errReader = [IO.StreamReader]::new($started.Err.BaseStream, [Console]::OutputEncoding, $true)
        $outTask = $outReader.ReadToEndAsync(); $errTask = $errReader.ReadToEndAsync()
    } else {
        $p = [Diagnostics.Process]::Start($psi)
        $p.StandardInput.Close()
        $outTask = $p.StandardOutput.ReadToEndAsync(); $errTask = $p.StandardError.ReadToEndAsync()
    }
    # r2 (sol r2 A3 on b428e461): the descendants must be recorded while their parents live, but the kill belongs at the bound, not after a scan that can take seconds. The tree is recorded
    # ONE LEAD (2 s) BEFORE the bound (a 1 s CIM timeout), the child keeps running for the rest of its allowance, and the kill follows at the bound itself. A child that exits first costs
    # nothing; a descendant it starts after the record is found by the wait (a child of a recorded member, or an unproven row). A call granted under 5 s records the tree at its timeout instead (below).
    $tree = $null
    $exitedEarly = $false
    $earlyRecord = $script:VenueProcessTreeHelpersLoaded -and $TimeoutSec -ge 5
    if ($earlyRecord) {
        $leadWaitMs = $TimeoutSec * 1000.0 - $censusClock.Elapsed.TotalMilliseconds - 2000.0
        if ($leadWaitMs -ge 1.0) { $exitedEarly = Wait-VenueBoundedExit -Process $p -Clock $callMs -BoundMs ($TimeoutSec * 1000.0 - 2000.0) }
        # R2-RESIDUE r1 (sol A3 on 96cbe079): the record is a scan like the others: it starts only when its 1 s CIM timeout (and 100 ms of slack) still fits what is left of the allowance, read at the
        # moment it is granted; a caller resumed at or past the bound launches no scan (the tree is then unknown, an unconfirmed kill, never a scan that delays the kill past the deadline).
        # R2-RESIDUE-2 r1 (sol B2): the snapshot decodes its rows under -BudgetMs (what is left of the allowance at the dispatch; past it the tree is unknown), and a snapshot that came back past the bound is
        # never used, so a record dispatched in time cannot hold the kill past the deadline and then feed late evidence to the cleanup.
        if (-not $exitedEarly) { try { $earlyGrantSec = [int][Math]::Min(1.0, [Math]::Floor(($TimeoutSec * 1000.0 - $censusClock.Elapsed.TotalMilliseconds - 100.0) / 1000.0)); if ($earlyGrantSec -ge 1) { $tree = Get-AttrCudaProcessTreeSnapshot -RootProcessId $p.Id -Baseline $script:VenueBaseline -OperationTimeoutSec $earlyGrantSec -BudgetMs ($TimeoutSec * 1000.0) -Clock $callMs; if ($censusClock.Elapsed.TotalMilliseconds -gt $TimeoutSec * 1000.0) { $tree = $null } } } catch { $tree = $null } }
    }
    # sol r2-b A2: a root seen exiting only after the call's allowance ran out is not a success: with no time left the run counts as timed out (the kill then reaches an exited root, or its tree)
    # R2-RESIDUE-2 r1 (sol B1 = key3 B1, refiled A2): ONE clock read fixes the grant (the whole milliseconds left, rounded UP, so a child due inside the allowance is waited for: the old floor polled
    # for 0 ms with 0.65 ms left and rejected an exit 0.55 ms away; nothing left grants no wait), and the clock is read AGAIN when the wait returns: a root seen exiting past the bound (the wait's
    # timer-tick slack, or a poll between two reads that straddled it) is a timeout whatever the wait said. A root that exited during the lead wait above is judged by the same second read.
    # R2-RESIDUE-3 r2 (adversary A1 on 3853fb75): that one read is now taken INSIDE the wait seam, at the dispatch, from the caller's clock and the absolute bound; no figure read here crosses the call.
    $exited = $exitedEarly -or (Wait-VenueBoundedExit -Process $p -Clock $callMs -BoundMs ($TimeoutSec * 1000.0))
    $timedOut = (-not $exited) -or ($censusClock.Elapsed.TotalMilliseconds -gt $TimeoutSec * 1000.0)
    $killErrored = $false
    $treeGone = $true
    $cleanup = [Diagnostics.Stopwatch]::StartNew()
    $cleanupMs = { $cleanup.Elapsed.TotalMilliseconds }.GetNewClosure()
    if ($timedOut) {
        # EXPORT-KILL-DESCENDANT-CONFIRM-1 (adversary pass 26 A1 sibling): the root's exit alone confirmed the tree, while Kill($true) may return with a descendant alive. The
        # descendants are recorded before the kill and each must be seen gone inside the same -CleanupWaitMs budget; a survivor or an unreadable tree is an unconfirmed kill.
        # (r1 fix iteration, adversary A3 on 2223cc4d: a snapshot that ends past the budget is no snapshot, and the tree wait gets only what is left; each CIM scan has a 1 s floor)
        # (r2: with 5 s or more granted the tree was already recorded before the bound, above, so the kill is at the bound; only a call granted under 5 s records it here, at the timeout, under the budget rules below)
        # (r1 fix 2, adversary A2 on 348c4357: the snapshot scan starts only when CIM's 1 s floor fits the budget; under 1 s the tree is unknown, an unconfirmed kill)
        # (r3, adversary A3 on 4d69f211: the budget is re-read from the one $cleanup stopwatch, and the scan gets only the whole seconds still left; when less than the
        # 1 s floor is left no scan starts and the tree is unknown. r7b: the helpers were defined when this module loaded, above; the clock is read to the fraction of
        # a millisecond (adversary A3 on 1413e30f: a truncated 500.6 ms granted a 1 s scan with 999.4 ms left))
        # (r6, adversary pass 7 A2 sibling: the whole seconds left are read at the moment the scan's timeout is granted, not from a value taken earlier, and under the 1 s floor no scan starts)
        if (-not $earlyRecord -and $script:VenueProcessTreeHelpersLoaded -and $CleanupWaitMs -ge 1000) { try { $grantSec = [int][Math]::Floor(($CleanupWaitMs - $cleanup.Elapsed.TotalMilliseconds - 100.0) / 1000.0); if ($grantSec -ge 1) { $tree = Get-AttrCudaProcessTreeSnapshot -RootProcessId $p.Id -Baseline $script:VenueBaseline -OperationTimeoutSec ([int][Math]::Floor(($CleanupWaitMs - $cleanup.Elapsed.TotalMilliseconds - 100.0) / 1000.0)) -BudgetMs $CleanupWaitMs -Clock $cleanupMs } } catch { $tree = $null } }
        if ($cleanup.Elapsed.TotalMilliseconds -ge $CleanupWaitMs) { $tree = $null }
        # r2 (sol r1 A2): every grant below is the whole milliseconds of the exact remaining time (a double); a truncated ElapsedMilliseconds read granted up to a millisecond too much.
        try { $p.Kill($true) } catch { $killErrored = $true }; [void]$p.WaitForExit([int][Math]::Floor([Math]::Max(0.0, $CleanupWaitMs - $cleanup.Elapsed.TotalMilliseconds)))
        # VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1: with the job proof, the job is terminated too (an orphan the tree kill cannot reach dies with it) and the tree is gone only when the job
        # reads no active process inside the same budget; without it, the listing proof decides, as before
        if ($jobProof) { try { [void][MlvVenueBoundedJob]::Terminate($job) } catch { }; $treeGone = [bool](Wait-VenueBoundedJobEmpty -Job $job -Clock $cleanupMs -BoundMs $CleanupWaitMs) }
        else { $treeGone = $(if ($null -eq $tree) { $false } else { [bool](Wait-AttrCudaProcessTreeGone -Snapshot $tree -WaitMs $CleanupWaitMs -Clock $cleanupMs).confirmed }) }
        # r7b (adversary A3 on 1413e30f): the wait's own clock starts after its -WaitMs was read from this one, so its bound can end past this allowance; a confirmation
        # that returns past the one cleanup allowance is late evidence and confirms nothing.
        if ($cleanup.Elapsed.TotalMilliseconds -gt $CleanupWaitMs) { $treeGone = $false }
    }
    [void]$outTask.Wait([int][Math]::Floor([Math]::Max(0.0, $CleanupWaitMs - $cleanup.Elapsed.TotalMilliseconds))); [void]$errTask.Wait([int][Math]::Floor([Math]::Max(0.0, $CleanupWaitMs - $cleanup.Elapsed.TotalMilliseconds)))
    # r2: a root Start-DvGitInJob started was opened by id, whose Process.ExitCode does not read: its exit code is GetExitCodeProcess on the handle the start kept (Get-DvExitCode; $null
    # when that read fails, never a guessed 0)
    $exitCode = $(if ($timedOut) { $null } elseif ($jobProof) { & $script:VenueDvRunner { param($pp, $s) Get-DvExitCode -Proc $pp -Started $s -Native (Get-DvJobNative) } $p $started } else { $p.ExitCode })
    $result = [pscustomobject]@{ exit = $exitCode; timedOut = $timedOut; started = $true; killConfirmed = $(if ($timedOut) { (-not $killErrored) -and [bool]$p.HasExited -and $treeGone } else { $true })
        stdout = $(if ($outTask.IsCompleted) { $outTask.Result } else { '' }); stderr = $(if ($errTask.IsCompleted) { $errTask.Result } else { '' }) }
    if ($job -ne [IntPtr]::Zero) { try { [MlvVenueBoundedJob]::Close($job) } catch { } }   # no kill-on-close limit: closing the handle leaves a child that exited in time, and its tree, as they are
    if ($jobProof) {
        # the process handle the start kept, read last (HasExited and the exit code above); the pipe readers only once both reads are done (closing a pipe under a blocked read can block)
        try { $native = & $script:VenueDvRunner { Get-DvJobNative }; [void]$native::CloseHandle($started.Handle) } catch { }
        if ($outTask.IsCompleted -and $errTask.IsCompleted) { try { $outReader.Dispose(); $errReader.Dispose() } catch { } }
    }
    $result
}

function Get-VenueDriverScriptMissing {
    <#
    .SYNOPSIS
    LANE-RETIRE-LIVE-DETACHED-DRIVER-GUARD-1: '' when every script a venue driver is about to launch exists, else the typed line
    `VENUE_DRIVER_SCRIPT_MISSING path=<first missing path>`. A driver (Invoke-VenueChain, or a lane-local detached driver that imported
    this module at start, so the check survives its worktree being removed) calls it before each launch and STOPS on a non-empty answer:
    a missing script is not "the venue was not measured" (2026-10-24: a driver logged VENUE_QUIET_UNKNOWN every 5 min for 40 min instead).
    #>
    param([Parameter(Mandatory)][AllowEmptyCollection()][string[]]$Path)
    foreach ($p in $Path) {
        if ($p -and -not (Test-Path -LiteralPath $p -PathType Leaf)) { return "VENUE_DRIVER_SCRIPT_MISSING path=$p" }
    }
    return ''
}

Export-ModuleMember -Function New-VenueCapsProbeId, Get-VenueDriverScriptMissing, Get-VenueMainRoot, Get-VenueClaimPath, Get-VenueClaim, Get-VenueClaimStaleReason, Request-VenueClaim, Release-VenueClaim,
    Get-VenueTicketDir, New-VenueTicket, Get-VenueTickets, Get-VenueTicketStaleReason, Get-VenueTicketProbeStaleSec, Update-VenueTicket, Remove-VenueTicket, Get-VenueClaimStatus, Format-VenueClaimStatus, Format-VenueTicketQueue,
    ConvertFrom-VenueGateLog, Get-VenueQuietRateTable, Format-VenueQuietRateTable, Select-VenueQuietWindow,
    Get-VenueSupplementarySpecSkip, Get-VenueSupplementaryIdle, Get-VenueStagedBuildManifest, Get-VenueStagedArtifactNames, Get-VenueRemoteJobIds, Get-VenueRemoteJobState, Invoke-VenueBoundedProcess, Complete-VenueProcess,
    Get-VenueJobResult, Request-VenueJobCancel, Read-VenueLeaseBatchReceipt, Get-VenueInterleavedLegPlan, Get-VenueLegPreLoadSample, Get-VenueLegPreLoadMean, Test-VenueLegTerminalSampleCountable, ConvertFrom-VenueSmokeHostLoad, ConvertFrom-VenueSmokeResultText, Find-VenueJsonDuplicateMember, Get-VenuePlannedLegType, Get-VenueLegHostLoad, Limit-VenueHostLoadToDeadline, Test-VenueReceiptIsExportLeg,Get-VenueReferenceHostLoadRefusal, Get-VenueReferenceArmVerdict, Get-VenueLeaseLedgerPath, Read-VenueLeaseLedger, Add-VenueLeaseLedger, Get-VenueLeaseBudgetWait, Get-VenueRunStartCap, Get-VenueLegPlaySeconds, Get-VenuePlanPlaySeconds, ConvertTo-VenueStartCapTime,Get-VenueLeaseCaps, Resolve-VenueLeaseCaps,
    Get-VenueClaimAgeSec, Update-VenueClaim, Start-VenueKeeper, Stop-VenueKeeper, Start-VenueClaimKeeper, Get-VenueClaimKeeperLoss, New-VenueJobLivenessWrite, Write-VenueJobLiveness, Test-VenueJobLivenessReadback, Start-VenueJobLiveness, Stop-VenueJobLiveness
