<#
.SYNOPSIS
  Read-only order check for one exclusive-short heavy-slot ticket (VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1, r6, Grok G4).

.DESCRIPTION
  The ledger's admit line carries the class a ticket ASKED for and the wait; heavy-slot writes the requested class even when it ordered the
  ticket as shared (heavy-slot.ps1:723-724 vs :599, :301-306), so that line reads the same whether or not the stage was promoted. This script reads a
  ledger file (never writes, takes no lock, shares DELETE so heavy-slot's own replace is never blocked) and prints ONE line:

    HEAVY_SLOT_ORDER_PROOF verdict=<ahead|ORDER_UNOBSERVED|unknown> ticket=<id> older_shared_queued=<n> reason=<why>

  The ledger has NO enqueue event, so precedence is judged from two clocks that are kept apart (r9, pass 9 A1-A3, pass 10 A1-A3):
    ORDER  = the physical append order of the admit lines (a line is appended at the moment its ticket is admitted);
    TIME   = bounds on each ticket's enqueue and slot-acquire instants. Only bounds that follow from heavy-slot's own code are used (no
             assumed duration for sampling or settling, and not waitedMs as a LOWER bound: heavy-slot reads it after the acquire, so it can
             include time after the acquire, pass 11 A1). heavy-slot creates the id, THEN enqueues, then acquires, settles and samples, so
               enqueue >= the stamp at the start of the id (yyyyMMddTHHmmssfffZ-...)        [a lower bound, never the enqueue itself]
               acquire >= enqueue >= id stamp
               acquire <= at - settleMs              (sampling and the ledger write come after the acquire)
               enqueue <= at - settleMs - waitedMs   (the wait clock starts after the enqueue and is read before the settle)
             Every bound taken from an `at` stamp is widened by 1 s, the tolerance for a wall clock stepped between two readings, so a
             crossing of up to that size cannot decide a verdict (pass 11 A2). A line with waitedMs or settleMs ABSENT has only enqueue <= at and
             acquire <= at, so whatever depends on it is unknown; a line whose waitedMs or settleMs is PRESENT but not a number of 0 .. 31 days
             is contradictory-timing (r15, pass 16 A3), as is a root admit whose ticket or class is absent, null or not a string (A1).
             r16: that holds on ANY admit line (an unusable line that is not the stage's or a rival's makes the verdict unknown too), the
             range is judged on the literal's effective magnitude, and a class is read in any letter case, as heavy-slot reads it; a line
             that is not the stage's and names none of heavy-slot's three classes is unknown.
  A shared ticket under 60 min old (by id stamp, which can only overstate its age) at the stage's admit is a COMPETITOR. It is OLDER when its
  enqueue upper bound is before the stage's id stamp, and YOUNGER when its id stamp is after the stage's enqueue upper bound; any other pair
  is UNORDERED. Bounds that contradict each other (an `at` before the ticket's own id, a lower bound above an upper bound) are unknown.
  SLOT DOMAIN (pass 11 A3): a ticket under HEAVY_SLOT_COUNT > 1 can hold another slot beside an exclusive-short ticket, and the admit line
  carries no slot count. `ahead` therefore also needs the stage's and the competitor's own receipt (<ledger dir>\receipts\<ticket>.json, or
  held\<ticket>.json while it runs) to name the same slotName with slotCount 1; without them the verdict is unknown.

  ahead            exit 0: a competitor the bounds INDICATE older, in the stage's one-slot domain, was appended AFTER the stage's admit line, so
                   it was probably still queued when the stage was admitted. ahead is HEURISTIC, not a proof, until
                   HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1 lands: pass 12 A1 is a false ahead when the shared rival enqueued after the
                   stage's admit (the ledger carries no exact enqueue stamp).
  ORDER_UNOBSERVED exit 3: every competitor was proved younger, or proved to hold the slot already (acquire upper bound at or before the
                   stage's id stamp), or there is none. Never a success.
  unknown          exit 4: ledger missing or unreadable or holding unusable numbers, a non-empty ledger line that is not one JSON object (the
                   reason names the line; only a ROOT `event` of `admit` is an admission, r12), no admit line for the ticket, a duplicate admit
                   line (for the stage or for any competitor, at any spacing), a young admit line whose `at` is unusable (unusable-stamp), a receipt that is not ONE object naming the ticket it is the
                   receipt for (receipt-not-one-object / receipt-ticket-missing / receipt-ticket-mismatch), an
                   admit class other than exclusive-short, an unordered competitor, contradictory timing on a line, an `at` stamp that steps
                   back in append order on ANY admit line (any class, age or id) from the first to the last line the verdict reads, stage and
                   rivals (a clock stepped back: contradictory-chronology; an unusable `at` there is unusable-stamp; r17), a domain
                   that is unverified or mixed, or an older shared ticket appended BEFORE the stage. Never read as ahead.
  `not-ahead` is retired (pass 11 A1): to prove an older shared ticket was still QUEUED when the stage enqueued, the ledger would need its
  acquire time from below, and the admit line has none (waitedMs is read after the acquire). That case now prints unknown
  reason=older-shared-admitted-first-queue-state-unprovable, exit 4, which is as much a failure as not-ahead was.
  Everything above is a HEURISTIC read of bounds (not a proof: pass 12 A1), so a real ledger with few usable fields reads unknown more often than a guess would; the exact
  enqueue and acquire instants that would tighten it (they are in heavy-slot's own receipts) are HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1
  (QUEUED, P2), which is the successor for a pair these bounds cannot order.
#>
[CmdletBinding()]
param([Parameter(Mandatory)][string]$LedgerPath, [Parameter(Mandatory)][string]$TicketId)
# r19 (pass 22 A1): the verdict is the same under an inherited Set-StrictMode -Version Latest as without it. Every read of a value that can be absent (a regex
# group, a ledger property) goes through [string] or PSObject.Properties[...], never a bare .Length or .name on a possibly-null value.
$ErrorActionPreference = 'Stop'
$inv = [Globalization.CultureInfo]::InvariantCulture
function ConvertTo-OneLine([string]$Value) {
    # r13 (sol r12 B1): the ONE sanitizer for every field of the result record. Every C0 control character (CR, LF and TAB included), DEL, every C1
    # control (NEL is 0x85) and the Unicode line and paragraph separators become `_`, so no value from a ticket argument, a parsed ledger field or an
    # exception message can end the record or start a second one for a reader that splits on any of them (Python splitlines, a terminal, a log shipper).
    return [regex]::Replace($Value, '[\x00-\x1F\x7F-\x9F  ]', '_')
}
function Test-Same($A, $B) {
    # r13 pass 15 A1: identity is ORDINAL. PowerShell's -ceq/-cne compare by culture, so U+00AD or DEL made two different strings equal
    # (a different slot domain, ticket, class or event read as the same one); String.EndsWith(string) is culture-sensitive too. Both must be real strings.
    return ($A -is [string] -and $B -is [string] -and [string]::Equals($A, $B, [StringComparison]::Ordinal))
}
function Test-ClassIs($Class, [string]$Name) {
    # r16 (B2): heavy-slot takes --class in any letter case (heavy-slot.ps1:541 `-notin`) and logs it as given (:723), so a logged class names
    # one of its classes when it matches CASE-INSENSITIVELY. Only ASCII letters and '-' qualify: on those, OrdinalIgnoreCase and PowerShell's
    # own case-insensitive compare agree, and any other character (U+00AD, a long s) is a class this reader will not guess at.
    return ($Class -is [string] -and $Class -cmatch '\A[A-Za-z-]+\z' -and [string]::Equals($Class, $Name, [StringComparison]::OrdinalIgnoreCase))
}
function Out-Proof([string]$Verdict, [int]$Code, [string]$Why, [int]$Older = 0) {
    # Every interpolated field goes through ConvertTo-OneLine here and nowhere else, so a future reason source cannot reopen the class (pass 14 A2, r13 B1).
    # The ticket also loses its whitespace, as in r12 (pass 14 A2).
    [Console]::Out.WriteLine(('HEAVY_SLOT_ORDER_PROOF verdict={0} ticket={1} older_shared_queued={2} reason={3}' -f (ConvertTo-OneLine $Verdict), (ConvertTo-OneLine ($TicketId -replace '\s', '_')), (ConvertTo-OneLine ([string]$Older)), (ConvertTo-OneLine $Why)))
    exit $Code
}
function Get-Enq([string]$Id) {
    $t = [DateTime]::MinValue
    if ($Id -cmatch '^(\d{8}T\d{9}Z)-' -and [DateTime]::TryParseExact($Matches[1], "yyyyMMdd'T'HHmmssfff'Z'", $inv, 'AssumeUniversal,AdjustToUniversal', [ref]$t)) { return $t }
    return $null
}
try {
    $fs = [IO.File]::Open($LedgerPath, 'Open', 'Read', [IO.FileShare]'ReadWrite,Delete')
    try { $text = (New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)).ReadToEnd() } finally { $fs.Dispose() }
} catch { Out-Proof 'unknown' 4 ('ledger-unreadable: ' + ($_.Exception.Message -replace '\s+', ' ')) }
function Get-NumExact([string]$Line, [string]$Name) {
    # A millisecond count heavy-slot could have written: a JSON number, exactly 0 .. 2678400000 (31 days; its longest wait is a week). The check is on the
    # literal's own text, never on a double: -1e-400 reads as the double -0.0 (>= 0) and 2678400000.000000001 rounds onto the cap (r15 pass 17 A3).
    # Returns State = absent (the root has no such field: loose bounds, pass 10 A3), bad (present, not usable: the line is contradictory-timing, r15 A3) or ok.
    $absent = [pscustomobject]@{ State = 'absent'; Value = 0.0 }
    $bad = [pscustomobject]@{ State = 'bad'; Value = 0.0 }
    $raw = $null; $present = $false
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse($Line)
        try {
            if ($doc.RootElement.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { return $bad }
            foreach ($p in $doc.RootElement.EnumerateObject()) {   # the last duplicate wins, as in ConvertFrom-Json; names match as PSObject.Properties does (any case)
                if ([string]::Equals($p.Name, $Name, [StringComparison]::OrdinalIgnoreCase)) {
                    $present = $true
                    $raw = $null
                    if ($p.Value.ValueKind -eq [System.Text.Json.JsonValueKind]::Number) { $raw = $p.Value.GetRawText() }
                }
            }
        } finally { $doc.Dispose() }
    } catch { return $bad }
    if (-not $present) { return $absent }
    if ($null -eq $raw -or $raw -cnotmatch '^(-?)([0-9]+)(?:\.([0-9]+))?(?:[eE]([+-]?[0-9]+))?$') { return $bad }
    $neg = ($Matches[1] -ceq '-'); $digits = ($Matches[2] + $Matches[3]).TrimStart('0'); $fracLen = ([string]$Matches[3]).Length   # r19 (pass 22 A1): group 3 is absent for an integer literal; $null.Length throws under an inherited Set-StrictMode -Version Latest
    if ($digits.Length -eq 0) { return [pscustomobject]@{ State = 'ok'; Value = 0.0 } }   # -0, -0.0 and 0.0e5 are exactly zero
    if ($neg) { return $bad }
    $e = [System.Numerics.BigInteger]::Zero
    if ($Matches[4]) { $e = [System.Numerics.BigInteger]::Parse($Matches[4], [Globalization.CultureInfo]::InvariantCulture) }
    # r16 (B1, pass 18 A1): the range is judged on the literal's EFFECTIVE magnitude, never on its exponent alone. With <digits> the significant
    # digits (leading zeros stripped), the value is exactly 0.<digits> x 10^m with m = exponent + digit count - fraction length, so
    # 10^(m-1) <= value < 10^m. The cap 2678400000 is 0.26784 x 10^10: m above 10 is over it, m below 10 is under it, and m = 10 is decided
    # EXACTLY by comparing the digit strings (no BigInteger power, so no digit bound is needed). '1' + 100011 zeros + 'e-100001' has m = 11 (1e10,
    # over the cap: bad); '0.' + 100001 zeros + '1e100001' has m = 0 (0.1: ok). Nothing here returns a value the digits did not give.
    $m = [System.Numerics.BigInteger]::Add($e, [System.Numerics.BigInteger]($digits.Length - $fracLen))
    if ($m -gt [System.Numerics.BigInteger]10) { return $bad }
    if ($m -eq [System.Numerics.BigInteger]10 -and [string]::CompareOrdinal($digits.TrimEnd('0'), '26784') -gt 0) { return $bad }
    # In range. Below 1e-341 the nearest double is 0.0 (the least subnormal is about 4.9e-324); otherwise the double is read from the normalised
    # text, whose exponent is small whatever the literal's own exponent was.
    if ($m -lt [System.Numerics.BigInteger](-340)) { return [pscustomobject]@{ State = 'ok'; Value = 0.0 } }
    return [pscustomobject]@{ State = 'ok'; Value = [double]::Parse(('0.' + $digits + 'e' + $m.ToString([Globalization.CultureInfo]::InvariantCulture)), [Globalization.NumberStyles]::Float, $inv) }
}
function Test-JsonObject($Value) {
    # ConvertFrom-Json wraps every value in a PSObject, so `-is [pscustomobject]` is true for arrays, numbers and strings too (r12): test the runtime type.
    return ($null -ne $Value -and (Test-Same $Value.GetType().FullName 'System.Management.Automation.PSCustomObject'))
}
$clockTolerance = [TimeSpan]::FromSeconds(1)
function Get-Domain([string]$Ticket) {
    # "<slotName>|<slotCount>" from the ticket's own receipt (finished) or held record (running), beside the ledger; $null when neither says.
    if ($Ticket -cnotmatch '^[0-9A-Za-z._-]+$') { return $null }
    $dir = [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($LedgerPath))
    foreach ($sub in 'receipts', 'held') {
        $f = [IO.Path]::Combine($dir, $sub, $Ticket + '.json')
        if (-not [IO.File]::Exists($f)) { continue }
        try {
            $fs = [IO.File]::Open($f, 'Open', 'Read', [IO.FileShare]'ReadWrite,Delete')
            # -NoEnumerate: a singleton array stays an array and is refused below, never unwrapped into the object it holds (r12 B3).
            try { $j = (New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)).ReadToEnd() | ConvertFrom-Json -NoEnumerate -ErrorAction Stop } finally { $fs.Dispose() }
        } catch { continue }
        # r12 B3 (pass 13 A3): the record must be ONE object that names the ticket it is the record for; otherwise its slot domain says nothing about it.
        if (-not (Test-JsonObject $j)) { Out-Proof 'unknown' 4 'receipt-not-one-object' }
        $own = $j.PSObject.Properties['ticket']
        if (-not $own -or $own.Value -isnot [string] -or -not $own.Value) { Out-Proof 'unknown' 4 'receipt-ticket-missing' }
        if (-not (Test-Same $own.Value $Ticket)) { Out-Proof 'unknown' 4 'receipt-ticket-mismatch' }
        $n = $j.PSObject.Properties['slotCount']; $name = $j.PSObject.Properties['slotName']
        if ($n -and $name -and ($n.Value -is [int] -or $n.Value -is [long]) -and $name.Value -is [string] -and $name.Value) { return ('{0}|{1}' -f $name.Value, $n.Value) }
    }
    return $null
}
try {
$idx = 0
$unstamped = New-Object System.Collections.Generic.List[object]
$badLines = New-Object System.Collections.Generic.List[int]   # r16 (INV-10): every root admit line whose timing heavy-slot could not have written
$stampLines = New-Object System.Collections.Generic.List[object]   # r17 F1: Idx and `at` (null when unusable) of EVERY root admit line, in append order
$admitCount = New-Object 'System.Collections.Generic.Dictionary[string,int]' ([StringComparer]::Ordinal)   # ticket -> root admit events naming it, counted BEFORE any field validity filter (r12 B2)
$enqLines = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([StringComparer]::Ordinal)   # ENQUEUE-BOUNDS-1: ticket -> line numbers of its root enqueue events
$allAdmits = New-Object System.Collections.Generic.List[object]   # ENQUEUE-BOUNDS-1: Ticket, Class, Idx of EVERY attributable root admit, before the id/stamp filters
$admits = foreach ($line in ($text -split "`n")) {
    $idx++
    if ([string]::IsNullOrWhiteSpace($line)) { continue }
    # r12 B1 (pass 13 A1): the ledger is JSON, so read the parsed ROOT `event`. A substring match took a nested metadata.event and skipped
    # `"event": "admit"`. A non-empty line that is not one JSON object is no evidence either way, so the verdict is unknown, never a silent skip.
    try { $r = $line | ConvertFrom-Json -NoEnumerate -ErrorAction Stop } catch { $r = $null }
    if (-not (Test-JsonObject $r)) { Out-Proof 'unknown' 4 ('ledger-line-{0}-not-a-json-object' -f $idx) }
    $ev = $r.PSObject.Properties['event']
    # r16 class sweep (B2): heavy-slot writes the event as the literal 'admit' (heavy-slot.ps1:723); an event that is 'admit' in another letter case
    # is no line it wrote, and it must not drop out of the admissions unseen.
    if ($ev -and (Test-ClassIs $ev.Value 'admit') -and -not (Test-Same $ev.Value 'admit')) { Out-Proof 'unknown' 4 ('ledger-line-{0}-event-not-exact' -f $idx) }
    # ENQUEUE-BOUNDS-1: the `enqueue` event is read exactly as `admit` is: the literal root value, any other letter case unknown, and a ticket
    # that is absent, null, not a string or blank is an enqueue nobody can attribute (unknown). Its `at` is never read: only its position is.
    if ($ev -and (Test-ClassIs $ev.Value 'enqueue') -and -not (Test-Same $ev.Value 'enqueue')) { Out-Proof 'unknown' 4 ('ledger-line-{0}-event-not-exact' -f $idx) }
    if ($ev -and (Test-Same $ev.Value 'enqueue')) {
        $ep = $r.PSObject.Properties['ticket']
        if (-not $ep -or $null -eq $ep.Value) { Out-Proof 'unknown' 4 ('enqueue-line-{0}-ticket-missing' -f $idx) }
        if ($ep.Value -isnot [string]) { Out-Proof 'unknown' 4 ('enqueue-line-{0}-ticket-not-a-string' -f $idx) }
        if ([string]::IsNullOrWhiteSpace($ep.Value)) { Out-Proof 'unknown' 4 ('enqueue-line-{0}-ticket-blank' -f $idx) }
        if (-not $enqLines.ContainsKey($ep.Value)) { $enqLines[$ep.Value] = New-Object System.Collections.Generic.List[int] }
        $enqLines[$ep.Value].Add($idx)
        continue
    }
    if (-not ($ev -and (Test-Same $ev.Value 'admit'))) { continue }
    # r13 pass 15 A2: a root admit whose ticket or class is a structured value (an array, an object, a number) is an admission nobody can attribute.
    # `[string]@('x')` is 'x', so casting it would let `["<ticket>"]` pass as the ticket; the verdict is unknown instead.
    # r15 pass 16 A1: a root admit whose ticket or class is ABSENT or JSON null is the same: an admission nobody can attribute (it used to cast to an
    # empty string, leave the competitor set, and let a verdict of ahead stand). Both ticket and class must be present and a string.
    foreach ($fn in 'ticket', 'class') {
        $pp = $r.PSObject.Properties[$fn]
        if (-not $pp -or $null -eq $pp.Value) { Out-Proof 'unknown' 4 ('admit-line-{0}-{1}-missing' -f $idx, $fn) }
        if ($pp.Value -isnot [string]) { Out-Proof 'unknown' 4 ('admit-line-{0}-{1}-not-a-string' -f $idx, $fn) }
        # r15 pass 17 A1: an empty or all-whitespace string names nothing either (it was skipped as an unusable id, or excluded as no class).
        if ([string]::IsNullOrWhiteSpace($pp.Value)) { Out-Proof 'unknown' 4 ('admit-line-{0}-{1}-blank' -f $idx, $fn) }
    }
    # r16 (B2): a line that is not the stage's must carry one of heavy-slot's three classes (shared, exclusive-short, or exclusive when none was
    # given, heavy-slot.ps1:569), in any letter case. Anything else is an admission nobody can classify, so it is unknown, never dropped. The
    # stage's own class is judged below, exactly.
    if (-not (Test-Same $r.ticket $TicketId) -and -not ((Test-ClassIs $r.class 'shared') -or (Test-ClassIs $r.class 'exclusive-short') -or (Test-ClassIs $r.class 'exclusive'))) {
        Out-Proof 'unknown' 4 ('admit-line-{0}-class-unrecognised' -f $idx)
    }
    # r16 (sol INV-10, pass 18 A2): a PRESENT timing field heavy-slot could not have written makes ANY admit line unusable, whatever its class,
    # age or id, so it is judged here, before any filter can skip the line, and the verdict is unknown below (never ahead).
    $wn = Get-NumExact $line 'waitedMs'; $sn = Get-NumExact $line 'settleMs'
    $numBad = ($wn.State -ceq 'bad') -or ($sn.State -ceq 'bad')
    if ($numBad) { $badLines.Add($idx) }
    $key = [string]$r.ticket
    $prior = 0; [void]$admitCount.TryGetValue($key, [ref]$prior); $admitCount[$key] = $prior + 1
    $allAdmits.Add([pscustomobject]@{ Ticket = $key; Class = [string]$r.class; Idx = $idx })
    $enq = Get-Enq ([string]$r.ticket)
    # r19 (pass 22 A1 sweep): `$r.at` on a line with no `at` property throws under an inherited Set-StrictMode -Version Latest; read it through PSObject.Properties.
    $atp = $r.PSObject.Properties['at']; $at = $null; if ($atp) { $at = $atp.Value }
    # r13 pass 15 A3: ConvertFrom-Json gives Kind Utc for `...Z` and Local for `+hh:mm` (both name an instant) but Unspecified for a stamp with no zone, which
    # ToUniversalTime() would read in the HOST's zone. heavy-slot always writes `Z`, so any other shape (no zone, an array, a string the converter left alone)
    # is an unusable stamp: the host's zone must never decide an order.
    if ($at -is [DateTime] -and $at.Kind -ne [DateTimeKind]::Unspecified) { $at = $at.ToUniversalTime() } else { $at = $null }
    # r17 F1 (pass 20 A1): every root admit line's stamp, whatever its class, age or id, is kept for the chronology walk, BEFORE any filter below.
    $stampLines.Add([pscustomobject]@{ Idx = $idx; At = $at })
    # An id that is no heavy-slot id has no age to judge (skipped, as before). A usable id with an unusable `at` is a ticket that may have competed:
    # remember it, and a young one makes the verdict unknown below instead of vanishing from the competitor set (r12, pass 14 A1).
    if (-not $enq) { continue }
    if (-not $at) { $unstamped.Add([pscustomobject]@{ Ticket = [string]$r.ticket; Enq = $enq; Idx = $idx }); continue }
    # Bounds from the line's own fields (see .DESCRIPTION). Without both waitedMs and settleMs the upper bounds are the admit stamp itself.
    $w = $null; if ($wn.State -ceq 'ok') { $w = $wn.Value }
    $s = $null; if ($sn.State -ceq 'ok') { $s = $sn.Value }
    # r15 pass 16 A3: only an ABSENT field gets the loose bounds. A field that is PRESENT but that Get-NumExact rejects (1e100, over 31 days, below zero, NaN,
    # a string, null) is a line heavy-slot could not have written, so the line is Bad (contradictory-timing, unknown) whether it is the stage's or a rival's.
    $acqHi = $at; $acqLo = $enq; $enqHi = $at; $enqLo = $enq
    if ($null -ne $w -and $null -ne $s) {
        $acqHi = $at - [TimeSpan]::FromMilliseconds($s)
        $enqHi = $acqHi - [TimeSpan]::FromMilliseconds($w)
    }
    # Pass 10 A2: bounds that cross, or an `at` before the ticket's own id, cannot all be true.
    $bad = $numBad -or (($enq - $at) -gt $clockTolerance) -or (($enqLo - $enqHi) -gt $clockTolerance) -or (($acqLo - $acqHi) -gt $clockTolerance)
    if ($bad -and -not $numBad) { $badLines.Add($idx) }   # r16 (INV-10): crossed bounds make any line unusable too, not only the stage's or a rival's
    # Pass 11 A2: a crossing inside the tolerance is not "contradictory", but it must not decide a verdict either, so every bound taken
    # from an `at` stamp is widened by the tolerance before any comparison.
    $acqHi = $acqHi + $clockTolerance; $enqHi = $enqHi + $clockTolerance
    [pscustomobject]@{ Ticket = [string]$r.ticket; Class = [string]$r.class; Enq = $enq; At = $at; Idx = $idx; AcqHi = $acqHi; AcqLo = $acqLo; EnqHi = $enqHi; EnqLo = $enqLo; Bad = $bad }
}
$stageLines = @($admits | Where-Object { Test-Same $_.Ticket $TicketId })
$stage = $stageLines | Select-Object -First 1
if (-not $stage) { Out-Proof 'unknown' 4 'no-admit-line-for-ticket' }
# r13 (sol r12 B1): the class is a ledger value, so only a bounded token of it is echoed: no `=`, space or line boundary survives, and no result-shaped text
# from the ledger can appear in the record (the sanitizer in Out-Proof is the second layer).
if (-not (Test-Same $stage.Class 'exclusive-short')) { Out-Proof 'unknown' 4 ('admit-class-is-' + ([regex]::Replace($stage.Class, '[^0-9A-Za-z._-]', '_') -replace '^(.{0,64}).*$', '$1')) }
# Sibling of A3: a ticket is admitted once, and never before its own id was minted; either one means the ledger or a clock cannot be trusted.
if (($stageLines.Count -gt 1) -or ($admitCount[$TicketId] -gt 1)) { Out-Proof 'unknown' 4 'duplicate-admit-line-for-ticket' }   # r12 B2: counted from every root admit, valid fields or not
if (($stage.Enq - $stage.At) -gt $clockTolerance) { Out-Proof 'unknown' 4 'stage-admitted-before-its-own-id' }
$young = [TimeSpan]::FromMinutes(60)
foreach ($u in $unstamped) { if (($stage.At - $u.Enq) -lt $young) { Out-Proof 'unknown' 4 ('admit-line-{0}-unusable-stamp' -f $u.Idx) } }
if ($stage.Bad) { Out-Proof 'unknown' 4 'contradictory-timing' }
# r16 (sol INV-10, pass 18 A2): a Bad line that is not the stage's (an exclusive-short or exclusive line, an old one, one with no usable id or stamp)
# used to leave by the rival filter below with its Bad unread. A ledger holding a line heavy-slot could not have written proves no order.
if ($badLines.Count -gt 0) { Out-Proof 'unknown' 4 'contradictory-timing' }
# r16 (B2): the rival class is compared as heavy-slot compares it (any letter case), so a shared ticket logged as `Shared` stays a competitor.
$rivals = @($admits | Where-Object { (Test-ClassIs $_.Class 'shared') -and -not (Test-Same $_.Ticket $stage.Ticket) -and ($stage.At - $_.Enq) -lt $young })
# r12 B2: a competitor admitted twice (at any spacing, with any fields) cannot be a witness; an earlier occurrence that is ignored must not leave a second to supply it.
foreach ($c in $rivals) { if ($admitCount[$c.Ticket] -gt 1) { Out-Proof 'unknown' 4 'duplicate-admit-line-for-competitor' } }
foreach ($c in $rivals) { if ($c.Bad) { Out-Proof 'unknown' 4 'contradictory-timing' } }
# A3: the physical append order is the admit order; an `at` stamp that disagrees with it (beyond a 1 s race between two writers) is a stepped
# clock, and nothing is proved from either clock then.
# r16 pass 19 A1: EVERY pair of lines the verdict reads (the stage and each rival), not only rival against stage: in append order the `at` stamps
# must never go back, so two rivals whose stamps contradict their own append order are unknown too.
# Any disagreement counts, however small: two writers racing inside the tolerance cannot say who was admitted first.
# r17 F1 (pass 20 A1): the walk covers EVERY root admit line from the first to the last line the verdict reads (stage and rivals), whatever its
# class (exclusive, exclusive-short, shared of any age), and whether or not it carries a heavy-slot id: a clock step on a line the rival filter
# drops is still a clock step between two lines it reads. An in-span line whose `at` cannot be read cannot be shown in order, so it is unknown.
# Lines outside the span are not walked: a whole-ledger walk would let one historical step poison every later proof (fable r16).
$readIdx = @(@($stage) + $rivals | ForEach-Object { $_.Idx })
$spanLo = ($readIdx | Measure-Object -Minimum).Minimum; $spanHi = ($readIdx | Measure-Object -Maximum).Maximum
$latestAt = $null
foreach ($c in $stampLines) {
    if ($c.Idx -lt $spanLo -or $c.Idx -gt $spanHi) { continue }
    if ($null -eq $c.At) { Out-Proof 'unknown' 4 ('admit-line-{0}-unusable-stamp' -f $c.Idx) }
    if ($null -ne $latestAt -and $c.At -lt $latestAt) { Out-Proof 'unknown' 4 'contradictory-chronology' }
    if ($null -eq $latestAt -or $c.At -gt $latestAt) { $latestAt = $c.At }
}
# ENQUEUE-BOUNDS-1 (pass 9 A1-A3, pass 12 A1): the ORDER is decided from EVENTS in physical append order and nothing else. Every check above
# that reads a clock (an `at` stamp, an id stamp, waitedMs or settleMs) can only end the run as unknown; none of them can produce ahead or
# ORDER_UNOBSERVED. In a one-slot domain the holder's admit line is appended before it releases (heavy-slot.ps1 :723, release after the child
# exits), so admit-line order IS acquire order; an enqueue line appended inside the state lock that writes the queue record is enqueue order.
$stageEnq = $null; if ($enqLines.ContainsKey($TicketId)) { $stageEnq = $enqLines[$TicketId] }
if ($stageEnq -and $stageEnq.Count -gt 1) { Out-Proof 'unknown' 4 'duplicate-enqueue-line-for-ticket' }
if ($stageEnq -and $stageEnq[0] -gt $stage.Idx) { Out-Proof 'unknown' 4 'stage-enqueue-after-admit' }
# A candidate is a shared admission (any letter case, any id, any age) appended AFTER the stage's admit: in a one-slot domain it acquired after
# the stage did. A shared admission appended before it acquired first, so the stage did not pass it (pass 9 A2: the holder it waited for).
$cands = @($allAdmits | Where-Object { (Test-ClassIs $_.Class 'shared') -and -not (Test-Same $_.Ticket $TicketId) -and $_.Idx -gt $stage.Idx })
$aheadBy = New-Object System.Collections.Generic.List[string]
if ($cands.Count -gt 0) {
    foreach ($c in $cands) { if ($admitCount[$c.Ticket] -gt 1) { Out-Proof 'unknown' 4 'duplicate-admit-line-for-competitor' } }
    # Which of them enqueued before the stage is only in the enqueue events; without them the order is unknown, never guessed from a clock.
    if (-not $stageEnq) { Out-Proof 'unknown' 4 'stage-enqueue-event-missing' }
    foreach ($c in $cands) {
        if (-not $enqLines.ContainsKey($c.Ticket)) { Out-Proof 'unknown' 4 'competitor-enqueue-event-missing' }
        $ce = $enqLines[$c.Ticket]
        if ($ce.Count -gt 1) { Out-Proof 'unknown' 4 'duplicate-enqueue-line-for-competitor' }
        if ($ce[0] -gt $c.Idx) { Out-Proof 'unknown' 4 'competitor-enqueue-after-admit' }
        # Enqueued before the stage, acquired after it: it was queued when the stage was admitted (pass 12 A1: one enqueued after is not).
        if ($ce[0] -lt $stageEnq[0]) { $aheadBy.Add($c.Ticket) }
    }
}
if ($aheadBy.Count -gt 0) {
    # Pass 11 A3: the admit line has no slot count, so the witnesses and the stage must show one shared one-slot domain in their own records.
    $dom = Get-Domain $TicketId
    if (-not $dom) { Out-Proof 'unknown' 4 'slot-domain-unverified' $aheadBy.Count }
    if (-not $dom.EndsWith('|1', [StringComparison]::Ordinal)) { Out-Proof 'unknown' 4 'slot-domain-mixed' $aheadBy.Count }
    foreach ($t in $aheadBy) {
        $d = Get-Domain $t
        if (-not $d) { Out-Proof 'unknown' 4 'slot-domain-unverified' $aheadBy.Count }
        if (-not (Test-Same $d $dom)) { Out-Proof 'unknown' 4 'slot-domain-mixed' $aheadBy.Count }
    }
    Out-Proof 'ahead' 0 'admitted-before-a-shared-ticket-whose-enqueue-event-precedes-the-stage-enqueue' $aheadBy.Count
}
Out-Proof 'ORDER_UNOBSERVED' 3 'no-shared-ticket-enqueued-before-the-stage-was-admitted-after-it' 0
} catch {
    # A value the arithmetic cannot take must still end in ONE typed verdict, never a bare error and a silent exit (pass 10 A3).
    Out-Proof 'unknown' 4 ('ledger-unusable: ' + ($_.Exception.Message -replace '\s+', ' '))
}
