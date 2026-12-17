<#
.SYNOPSIS
  Read-only order check for one exclusive-short heavy-slot ticket (VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1, r6, Grok G4).

.DESCRIPTION
  The ledger's admit line carries the class a ticket ASKED for and the wait; heavy-slot writes the requested class even when it ordered the
  ticket as shared (heavy-slot.ps1:723-724 vs :599, :301-306), so that line reads the same whether or not the stage was promoted. This script reads a
  ledger file (never writes, takes no lock, shares DELETE so heavy-slot's own replace is never blocked) and prints ONE line:

    HEAVY_SLOT_ORDER_PROOF verdict=<ahead|ORDER_UNOBSERVED|unknown> ticket=<id> older_shared_queued=<n> reason=<why>

  PRECEDENCE CONTRACT (HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1; #931 pass 9 A1-A3, pass 12 A1): the order is decided from ROOT `event`
  lines `enqueue` and `admit` in physical APPEND ORDER and from nothing else. No clock decides an order: not an `at` stamp, not the id
  stamp (yyyyMMddTHHmmssfffZ-...), not waitedMs or settleMs, and no file time (the queue directory is never read).
    admit   heavy-slot appends a ticket's admit line after it acquires the slot and before the child starts, and releases only after the
            child exits (heavy-slot.ps1 :723), so in a one-slot domain admit-line append order IS acquire order.
    enqueue an `enqueue` line appended inside the state lock that writes queue\<ticket>.json is enqueue order. heavy-slot does NOT write
            it yet (producer card HEAVY-SLOT-LEDGER-ENQUEUE-EVENT-1); until it does, every stage that has a candidate reads unknown
            reason=stage-enqueue-event-missing, which is exact, never a guess. Its `at` is never read, only its position. The event must be
            the exact literal (another letter case: ledger-line-N-event-not-exact) and its ticket a non-blank string
            (enqueue-line-N-ticket-missing|not-a-string|blank).
  CANDIDATE = a shared admission (class `shared` in any letter case, as heavy-slot reads --class; any id; any age) appended AFTER the stage's
  admit line: it acquired after the stage. A shared admission appended BEFORE it acquired first and was not passed (pass 9 A2).
  WITNESS   = a candidate whose single enqueue line precedes the stage's single enqueue line: it was queued when the stage was admitted
  (pass 12 A1: a candidate enqueued after the stage's enqueue is no witness). Any other root line naming the stage or a candidate (reaped,
  yield, demoted, exit, ...) between its enqueue and its admit line means its queue state changed in between: unknown (r2 adversary A2).
  SLOT DOMAIN (pass 11 A3): a ticket under HEAVY_SLOT_COUNT > 1 can hold another slot beside an exclusive-short ticket, and the admit line
  carries no slot count. `ahead` therefore also needs the stage's and each witness's own receipt (<ledger dir>\receipts\<ticket>.json, or
  held\<ticket>.json while it runs) to name the same slotName with slotCount 1, and that name must start with `Global\` (a Local\ or
  unprefixed name is a per-session mutex, r2 adversary A3); without them the verdict is unknown.
  HOST IDENTITY (r4, pass 2 A3): a Global\ name is one mutex on ONE machine only; two hosts that share a state directory can both report
  Global\HeavySlot with slotCount 1 and hold two different mutexes. The same record (receipt first, held second; never completed from the
  other file) must therefore carry `hostId`, a stable machine identity (for example the MachineGuid) as a non-blank string, and the stage's
  and every witness's must be ordinal-equal. A record without one reads unknown reason=slot-domain-host-missing (absent, null, not a string,
  blank); unequal ids read unknown reason=slot-domain-host-mismatch. heavy-slot does not write it yet (producer card
  HEAVY-SLOT-LEDGER-ENQUEUE-EVENT-1, which already owes the enqueue event), so a real ledger reads unknown until it does: exact, not a guess.
  A reap that heavy-slot never logged (a failed ledger append with no restore line) leaves no event a reader can see; producer contract item 2
  (a queue-file change and its ledger line are one locked transaction) closes it, and until then the missing enqueue event already reads unknown.

  ahead            exit 0: at least one witness, in the stage's one-slot domain. Exact under the contract above, not a heuristic.
  ORDER_UNOBSERVED exit 3: no candidate, or no candidate is a witness. Never a success.
  unknown          exit 4: the events cannot decide. A candidate exists but the stage's or a candidate's enqueue line is missing
                   (stage-enqueue-event-missing, competitor-enqueue-event-missing), duplicated (duplicate-enqueue-line-for-ticket|competitor)
                   or appended after its own admit (stage-enqueue-after-admit, competitor-enqueue-after-admit); another line naming it
                   between its enqueue and admit (stage-queue-event-between-enqueue-and-admit, competitor-queue-event-between-enqueue-and-admit);
                   a `reaped` line naming it anywhere after its enqueue, a late-logged reap included (stage|competitor-reaped-after-enqueue);
                   a ledger line or receipt that only the lenient parser accepts (ledger-line-N-not-strict-json, receipt-not-strict-json);
                   a duplicate admit line (stage or competitor, at any spacing); no admit line for the ticket; an admit class other than
                   exclusive-short; a domain that is unverified, mixed or not Global\ (slot-domain-not-global); a receipt that is not ONE
                   object naming its own ticket, including one that exists but does not parse (receipt-not-one-object / receipt-ticket-missing
                   / receipt-ticket-mismatch) or names a member twice (receipt-duplicate-key); the ledger missing, unreadable, a non-empty
                   line that is not one JSON object (only a ROOT `event` is read, r12) or one whose root names a member twice in any letter
                   case (ledger-line-N-duplicate-key); a root admit whose ticket or class is absent, null, not a string or blank, or that is not the
                   stage's and names none of heavy-slot's classes (shared, exclusive-short, exclusive; any letter case).
                   INTEGRITY VETOES that read a clock remain, and each can only END the run as unknown, never produce ahead or
                   ORDER_UNOBSERVED: a waitedMs/settleMs present but not a number of 0 .. 31 days, or bounds that cross
                   (contradictory-timing, on ANY admit line); an `at` that steps back in append order between the first and last line read,
                   the stage's, the young rivals' and every candidate's (contradictory-chronology, r2 adversary A1); an unusable `at` there or on a young line (unusable-stamp); a stage admitted before its own id
                   (stage-admitted-before-its-own-id). Every bound taken from an `at` stamp is widened by a 1 s clock tolerance.
  The admit line's waitedMs is the wait, not the order, and its class is the class the ticket ASKED for. `not-ahead` is retired (pass 11 A1);
  the bounds reason older-shared-admitted-first-queue-state-unprovable is retired with the clock decision it came from.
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
function Get-StrictJsonProblem([string]$Text) {
    # ENQUEUE-BOUNDS-1 r2 (adversary A4): ConvertFrom-Json keeps only the LAST of two root members with one name (any letter case, as
    # PSObject.Properties reads them), so {"event":"exit","event":"enqueue",...} read as an enqueue line and the conflicting value vanished
    # unseen. A root object that names a member twice is no record heavy-slot wrote: the caller makes the verdict unknown.
    # r2 pass 2 A1: ConvertFrom-Json is LENIENT (a trailing comma, more than 64 levels of nesting), so text it accepted but the strict parser
    # refuses used to return $false here and its last duplicate still won. The guard now fails closed: a strict-parse failure is $true too.
    # Returns '' for one strict JSON value with no repeated root member, else 'duplicate-key' or 'not-strict-json'.
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse($Text)
        try {
            if ($doc.RootElement.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { return '' }
            $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
            foreach ($p in $doc.RootElement.EnumerateObject()) { if (-not $seen.Add($p.Name)) { return 'duplicate-key' } }
        } finally { $doc.Dispose() }
    } catch { return 'not-strict-json' }
    return ''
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
            try { $rt = (New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)).ReadToEnd() } finally { $fs.Dispose() }
        } catch { continue }
        # ENQUEUE-BOUNDS-1 r2 (advisory A6): a receipt that EXISTS but does not parse is not one object; it used to be skipped, so a held
        # record could supply the domain the broken receipt never showed. (A file that cannot be opened is still skipped, as before.)
        # -NoEnumerate: a singleton array stays an array and is refused below, never unwrapped into the object it holds (r12 B3).
        try { $j = $rt | ConvertFrom-Json -NoEnumerate -ErrorAction Stop } catch { Out-Proof 'unknown' 4 'receipt-not-one-object' }
        $strict = Get-StrictJsonProblem $rt   # r2 (A4 sibling; pass 2 A1): the last of two slotName/slotCount/ticket members must not win unseen
        if ($strict) { Out-Proof 'unknown' 4 ('receipt-' + $strict) }
        # r12 B3 (pass 13 A3): the record must be ONE object that names the ticket it is the record for; otherwise its slot domain says nothing about it.
        if (-not (Test-JsonObject $j)) { Out-Proof 'unknown' 4 'receipt-not-one-object' }
        $own = $j.PSObject.Properties['ticket']
        if (-not $own -or $own.Value -isnot [string] -or -not $own.Value) { Out-Proof 'unknown' 4 'receipt-ticket-missing' }
        if (-not (Test-Same $own.Value $Ticket)) { Out-Proof 'unknown' 4 'receipt-ticket-mismatch' }
        $n = $j.PSObject.Properties['slotCount']; $name = $j.PSObject.Properties['slotName']
        if ($n -and $name -and ($n.Value -is [int] -or $n.Value -is [long]) -and $name.Value -is [string] -and $name.Value) {
            # r4 (pass 2 A3): the machine identity comes from the SAME record that names the domain (never completed from the other file). Only a
            # non-blank string counts; anything else (absent, null, number, bool, array, object, blank) is $null and reads slot-domain-host-missing.
            $hp = $j.PSObject.Properties['hostId']; $hostId = $null
            if ($hp -and $hp.Value -is [string] -and -not [string]::IsNullOrWhiteSpace($hp.Value)) { $hostId = $hp.Value }
            return [pscustomobject]@{ Domain = ('{0}|{1}' -f $name.Value, $n.Value); HostId = $hostId }
        }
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
$otherLines = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([StringComparer]::Ordinal)   # r2 (A2): ticket -> line numbers of root lines that are neither enqueue nor admit
$reapedLines = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([StringComparer]::Ordinal)   # r2 pass 2 A2: ticket -> line numbers of its root `reaped` events
$admits = foreach ($line in ($text -split "`n")) {
    $idx++
    if ([string]::IsNullOrWhiteSpace($line)) { continue }
    # r12 B1 (pass 13 A1): the ledger is JSON, so read the parsed ROOT `event`. A substring match took a nested metadata.event and skipped
    # `"event": "admit"`. A non-empty line that is not one JSON object is no evidence either way, so the verdict is unknown, never a silent skip.
    try { $r = $line | ConvertFrom-Json -NoEnumerate -ErrorAction Stop } catch { $r = $null }
    if (-not (Test-JsonObject $r)) { Out-Proof 'unknown' 4 ('ledger-line-{0}-not-a-json-object' -f $idx) }
    $strict = Get-StrictJsonProblem $line   # r2 (adversary A4; pass 2 A1: a line only the lenient parser accepts is refused too)
    if ($strict) { Out-Proof 'unknown' 4 ('ledger-line-{0}-{1}' -f $idx, $strict) }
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
    if (-not ($ev -and (Test-Same $ev.Value 'admit'))) {
        # r2 (adversary A2): any OTHER root line that names a ticket (reaped kind=queue, yield, demoted, exit, ...) is remembered by position.
        # One that falls between a ticket's enqueue and its admit means its queue state changed in between (a reaped queue file the heartbeat
        # later restored), so that enqueue line no longer proves the ticket was queued throughout: the verdict that needs it is unknown.
        $op = $r.PSObject.Properties['ticket']
        if ($op -and $op.Value -is [string] -and $op.Value) {
            if (-not $otherLines.ContainsKey($op.Value)) { $otherLines[$op.Value] = New-Object System.Collections.Generic.List[int] }
            $otherLines[$op.Value].Add($idx)
            # r2 pass 2 A2: a reap can be LOGGED late (after the ticket's admit), so a `reaped` line anywhere after its enqueue counts.
            if ($ev -and (Test-Same $ev.Value 'reaped')) {
                if (-not $reapedLines.ContainsKey($op.Value)) { $reapedLines[$op.Value] = New-Object System.Collections.Generic.List[int] }
                $reapedLines[$op.Value].Add($idx)
            }
        }
        continue
    }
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
# ENQUEUE-BOUNDS-1 r2 (adversary A1): the span also covers every CANDIDATE the event verdict reads (a shared admission appended after the
# stage's, of any id or age). The age filter keeps a candidate with an old id stamp out of $rivals, so a clock step on it went unwalked.
$cands = @($allAdmits | Where-Object { (Test-ClassIs $_.Class 'shared') -and -not (Test-Same $_.Ticket $TicketId) -and $_.Idx -gt $stage.Idx })
$readIdx = @(@(@($stage) + $rivals | ForEach-Object { $_.Idx }) + @($cands | ForEach-Object { $_.Idx }))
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
# ($cands is computed above, before the chronology walk, so the walk covers it.)
function Test-Interrupted([string]$Ticket, [int]$From, [int]$To) {
    # r2 (A2): true when a root line that is neither enqueue nor admit names the ticket strictly between its enqueue and its admit line.
    if (-not $otherLines.ContainsKey($Ticket)) { return $false }
    foreach ($i in $otherLines[$Ticket]) { if ($i -gt $From -and $i -lt $To) { return $true } }
    return $false
}
function Test-ReapedAfter([string]$Ticket, [int]$From) {
    # r2 pass 2 A2: a `reaped` event naming the ticket ANYWHERE after its enqueue line (a reap logged after the admit is still a reap).
    if (-not $reapedLines.ContainsKey($Ticket)) { return $false }
    foreach ($i in $reapedLines[$Ticket]) { if ($i -gt $From) { return $true } }
    return $false
}
$aheadBy = New-Object System.Collections.Generic.List[string]
if ($cands.Count -gt 0) {
    foreach ($c in $cands) { if ($admitCount[$c.Ticket] -gt 1) { Out-Proof 'unknown' 4 'duplicate-admit-line-for-competitor' } }
    # Which of them enqueued before the stage is only in the enqueue events; without them the order is unknown, never guessed from a clock.
    if (-not $stageEnq) { Out-Proof 'unknown' 4 'stage-enqueue-event-missing' }
    if (Test-Interrupted $TicketId $stageEnq[0] $stage.Idx) { Out-Proof 'unknown' 4 'stage-queue-event-between-enqueue-and-admit' }
    if (Test-ReapedAfter $TicketId $stageEnq[0]) { Out-Proof 'unknown' 4 'stage-reaped-after-enqueue' }
    foreach ($c in $cands) {
        if (-not $enqLines.ContainsKey($c.Ticket)) { Out-Proof 'unknown' 4 'competitor-enqueue-event-missing' }
        $ce = $enqLines[$c.Ticket]
        if ($ce.Count -gt 1) { Out-Proof 'unknown' 4 'duplicate-enqueue-line-for-competitor' }
        if ($ce[0] -gt $c.Idx) { Out-Proof 'unknown' 4 'competitor-enqueue-after-admit' }
        if (Test-Interrupted $c.Ticket $ce[0] $c.Idx) { Out-Proof 'unknown' 4 'competitor-queue-event-between-enqueue-and-admit' }
        if (Test-ReapedAfter $c.Ticket $ce[0]) { Out-Proof 'unknown' 4 'competitor-reaped-after-enqueue' }
        # Enqueued before the stage, acquired after it: it was queued when the stage was admitted (pass 12 A1: one enqueued after is not).
        if ($ce[0] -lt $stageEnq[0]) { $aheadBy.Add($c.Ticket) }
    }
}
if ($aheadBy.Count -gt 0) {
    # Pass 11 A3: the admit line has no slot count, so the witnesses and the stage must show one shared one-slot domain in their own records.
    $domRec = Get-Domain $TicketId
    if (-not $domRec) { Out-Proof 'unknown' 4 'slot-domain-unverified' $aheadBy.Count }
    $dom = $domRec.Domain
    if (-not $dom.EndsWith('|1', [StringComparison]::Ordinal)) { Out-Proof 'unknown' 4 'slot-domain-mixed' $aheadBy.Count }
    # r2 (adversary A3): admit-line order is acquire order only inside ONE mutex. A Local\ (or unprefixed) name is a per-session object, so two
    # sessions with equal receipt text hold two different mutexes. Only a Global\ name names one machine-wide mutex.
    if (-not $dom.StartsWith('Global\', [StringComparison]::Ordinal)) { Out-Proof 'unknown' 4 'slot-domain-not-global' $aheadBy.Count }
    $witnessRecs = New-Object System.Collections.Generic.List[object]
    foreach ($t in $aheadBy) {
        $dr = Get-Domain $t
        if (-not $dr) { Out-Proof 'unknown' 4 'slot-domain-unverified' $aheadBy.Count }
        if (-not (Test-Same $dr.Domain $dom)) { Out-Proof 'unknown' 4 'slot-domain-mixed' $aheadBy.Count }
        $witnessRecs.Add($dr)
    }
    # r4 (pass 2 A3): a Global\ name is one mutex only on ONE machine; two hosts sharing a state directory can both report Global\HeavySlot x1 and
    # hold two mutexes, so equal receipt text proves nothing about acquire order. Every record must name a stable `hostId` (a non-blank string,
    # written by the producer, HEAVY-SLOT-LEDGER-ENQUEUE-EVENT-1) and the stage's and each witness's must be ordinal-equal. These checks run last,
    # so every earlier unknown reason is unchanged.
    if (-not $domRec.HostId) { Out-Proof 'unknown' 4 'slot-domain-host-missing' $aheadBy.Count }
    foreach ($wr in $witnessRecs) { if (-not $wr.HostId) { Out-Proof 'unknown' 4 'slot-domain-host-missing' $aheadBy.Count } }
    foreach ($wr in $witnessRecs) { if (-not (Test-Same $wr.HostId $domRec.HostId)) { Out-Proof 'unknown' 4 'slot-domain-host-mismatch' $aheadBy.Count } }
    Out-Proof 'ahead' 0 'admitted-before-a-shared-ticket-whose-enqueue-event-precedes-the-stage-enqueue' $aheadBy.Count
}
Out-Proof 'ORDER_UNOBSERVED' 3 'no-shared-ticket-enqueued-before-the-stage-was-admitted-after-it' 0
} catch {
    # A value the arithmetic cannot take must still end in ONE typed verdict, never a bare error and a silent exit (pass 10 A3).
    Out-Proof 'unknown' 4 ('ledger-unusable: ' + ($_.Exception.Message -replace '\s+', ' '))
}
