<#
.SYNOPSIS
  Read-only order check for one exclusive-short heavy-slot ticket (VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1, r6, Grok G4).

.DESCRIPTION
  The ledger's admit line carries the class a ticket ASKED for and the wait; heavy-slot writes the requested class even when it ordered the
  ticket as shared (heavy-slot.ps1:723-724 vs :599, :301-306), so that line reads the same whether or not the stage was promoted. This script reads a
  ledger file (never writes, takes no lock, shares DELETE so heavy-slot's own replace is never blocked) and prints ONE line:

    HEAVY_SLOT_ORDER_PROOF verdict=<ahead|not-ahead|ORDER_UNOBSERVED|unknown> ticket=<id> older_shared_queued=<n> reason=<why>

  The ledger has NO enqueue event, so precedence is judged from two clocks that are kept apart (r9, pass 9 A1-A3, pass 10 A1-A3):
    ORDER  = the physical append order of the admit lines (a line is appended at the moment its ticket is admitted);
    TIME   = bounds on each ticket's enqueue and slot-acquire instants. Only bounds that follow from heavy-slot's own code are used (no
             assumed duration for sampling or settling, which the line does not record): heavy-slot creates the id, THEN enqueues, THEN
             starts its wait clock, then acquires, settles and samples, so
               enqueue >= the stamp at the start of the id (yyyyMMddTHHmmssfffZ-...)        [a lower bound, never the enqueue itself]
               acquire >= id stamp + waitedMs        (the wait clock starts after the enqueue)
               acquire <= at - settleMs              (sampling and the ledger write come after the acquire)
               enqueue <= at - settleMs - waitedMs   (the enqueue is before the wait clock)
             A line without both waitedMs and settleMs (or with one that is not a number of 0 .. 31 days), has only enqueue <= at and
             acquire <= at, so whatever depends on it is unknown.
  A shared ticket under 60 min old (by id stamp, which can only overstate its age) at the stage's admit is a COMPETITOR. It is OLDER when its
  enqueue upper bound is before the stage's id stamp, and YOUNGER when its id stamp is after the stage's enqueue upper bound; any other pair
  is UNORDERED. Bounds that contradict each other (an `at` before the ticket's own id, a lower bound above an upper bound) are unknown.

  ahead            exit 0: a competitor PROVED older was appended AFTER the stage's admit line, so it was still queued when the stage was
                   admitted (an exclusive-short ticket takes the whole machine, so a holder cannot overlap it).
  not-ahead        exit 1: a competitor PROVED older, and PROVED still queued when the stage enqueued (its acquire lower bound is after the
                   stage's enqueue upper bound), was appended BEFORE the stage's admit line. A shared ticket proved to hold the slot already
                   (acquire upper bound at or before the stage's id stamp) is a wait for an existing holder, never not-ahead (A2); one that may
                   have been either is unknown.
  ORDER_UNOBSERVED exit 3: every competitor was proved younger, or proved to hold the slot already, or there is none. Never a success.
  unknown          exit 4: ledger missing or unreadable or holding unusable numbers, no admit line for the ticket, a duplicate admit line, an
                   admit class other than exclusive-short, an unordered competitor, contradicting evidence, contradictory timing on a line, or
                   a competitor whose `at` stamp disagrees with its physical order against the stage's (a clock stepped back: reason
                   contradictory-chronology, A3). Never read as ahead.
  Everything above is a PROOF from bounds, so a real ledger with few usable fields reads unknown more often than a guess would; the exact
  enqueue event that would tighten it is HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1 (QUEUED, P2), which is the successor for a pair these bounds cannot order.
#>
[CmdletBinding()]
param([Parameter(Mandatory)][string]$LedgerPath, [Parameter(Mandatory)][string]$TicketId)
$ErrorActionPreference = 'Stop'
$inv = [Globalization.CultureInfo]::InvariantCulture
function Out-Proof([string]$Verdict, [int]$Code, [string]$Why, [int]$Older = 0) {
    [Console]::Out.WriteLine(('HEAVY_SLOT_ORDER_PROOF verdict={0} ticket={1} older_shared_queued={2} reason={3}' -f $Verdict, $TicketId, $Older, $Why))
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
function Get-Num($Rec, [string]$Name) {
    # A millisecond count heavy-slot could have written: finite, not negative, at most 31 days (its longest wait is a week). Anything else
    # (1e100, NaN, a string) reads as ABSENT, so the line has loose bounds and can only make a verdict unknown (pass 10 A3).
    $p = $Rec.PSObject.Properties[$Name]
    if ($p -and ($p.Value -is [int] -or $p.Value -is [long] -or $p.Value -is [double]) -and -not [double]::IsNaN([double]$p.Value) -and $p.Value -ge 0 -and $p.Value -le 2678400000) { return [double]$p.Value }
    return $null
}
$clockTolerance = [TimeSpan]::FromSeconds(1)
try {
$idx = 0
$admits = foreach ($line in ($text -split "`n")) {
    $idx++
    if (-not $line.Contains('"event":"admit"')) { continue }
    try { $r = $line | ConvertFrom-Json -ErrorAction Stop } catch { continue }
    $enq = Get-Enq ([string]$r.ticket)
    $at = $r.at
    if ($at -is [DateTime]) { $at = $at.ToUniversalTime() } else { $p = [DateTime]::MinValue; if ([DateTime]::TryParse([string]$at, $inv, 'AssumeUniversal,AdjustToUniversal', [ref]$p)) { $at = $p } else { $at = $null } }
    if (-not ($enq -and $at)) { continue }
    # Bounds from the line's own fields (see .DESCRIPTION). Without both waitedMs and settleMs the upper bounds are the admit stamp itself.
    $w = Get-Num $r 'waitedMs'; $s = Get-Num $r 'settleMs'
    $acqHi = $at; $acqLo = $enq; $enqHi = $at; $enqLo = $enq
    if ($null -ne $w -and $null -ne $s) {
        $acqHi = $at - [TimeSpan]::FromMilliseconds($s)
        $acqLo = $enq + [TimeSpan]::FromMilliseconds($w)
        $enqHi = $acqHi - [TimeSpan]::FromMilliseconds($w)
    }
    # Pass 10 A2: bounds that cross, or an `at` before the ticket's own id, cannot all be true.
    $bad = (($enq - $at) -gt $clockTolerance) -or (($enqLo - $enqHi) -gt $clockTolerance) -or (($acqLo - $acqHi) -gt $clockTolerance)
    [pscustomobject]@{ Ticket = [string]$r.ticket; Class = [string]$r.class; Enq = $enq; At = $at; Idx = $idx; AcqHi = $acqHi; AcqLo = $acqLo; EnqHi = $enqHi; EnqLo = $enqLo; Bad = $bad }
}
$stageLines = @($admits | Where-Object { $_.Ticket -ceq $TicketId })
$stage = $stageLines | Select-Object -First 1
if (-not $stage) { Out-Proof 'unknown' 4 'no-admit-line-for-ticket' }
if ($stage.Class -cne 'exclusive-short') { Out-Proof 'unknown' 4 ('admit-class-is-' + $stage.Class) }
# Sibling of A3: a ticket is admitted once, and never before its own id was minted; either one means the ledger or a clock cannot be trusted.
if ($stageLines.Count -gt 1) { Out-Proof 'unknown' 4 'duplicate-admit-line-for-ticket' }
if (($stage.Enq - $stage.At) -gt $clockTolerance) { Out-Proof 'unknown' 4 'stage-admitted-before-its-own-id' }
$young = [TimeSpan]::FromMinutes(60)
if ($stage.Bad) { Out-Proof 'unknown' 4 'contradictory-timing' }
$rivals = @($admits | Where-Object { $_.Class -ceq 'shared' -and $_.Ticket -cne $stage.Ticket -and ($stage.At - $_.Enq) -lt $young })
foreach ($c in $rivals) { if ($c.Bad) { Out-Proof 'unknown' 4 'contradictory-timing' } }
# A3: the physical append order is the admit order; an `at` stamp that disagrees with it (beyond a 1 s race between two writers) is a stepped
# clock, and nothing is proved from either clock then.
foreach ($c in $rivals) {
    $first = $c.Idx -lt $stage.Idx
    if (($first -and ($c.At - $stage.At) -gt $clockTolerance) -or (-not $first -and ($stage.At - $c.At) -gt $clockTolerance)) { Out-Proof 'unknown' 4 'contradictory-chronology' }
}
$aheadBy = New-Object System.Collections.Generic.List[string]
$notAheadBy = New-Object System.Collections.Generic.List[string]
$unordered = New-Object System.Collections.Generic.List[string]
foreach ($c in $rivals) {
    $isOlder = $c.EnqHi -lt $stage.EnqLo       # A1: enqueued before the stage could have, by the line's own bounds, not by the id stamp
    $isYounger = $c.EnqLo -gt $stage.EnqHi
    if ($isOlder -and $isYounger) { Out-Proof 'unknown' 4 'contradictory-timing' }
    if ($c.Idx -gt $stage.Idx) {
        # Appended after the stage's admit: still queued when the stage was admitted, provided it enqueued before the stage did.
        if ($isOlder) { $aheadBy.Add($c.Ticket) } elseif (-not $isYounger) { $unordered.Add($c.Ticket) }
    } elseif ($isOlder) {
        # Admitted first. It only beat the stage out of the queue if it was still queued when the stage enqueued; a ticket that already
        # held the slot then is the existing holder the stage waits for (A2).
        if ($c.AcqHi -le $stage.EnqLo) { continue }
        if ($c.AcqLo -gt $stage.EnqHi) { $notAheadBy.Add($c.Ticket) } else { $unordered.Add($c.Ticket) }
    } elseif (-not $isYounger) {
        $unordered.Add($c.Ticket)
    }
}
if ($aheadBy.Count -gt 0 -and $notAheadBy.Count -gt 0) { Out-Proof 'unknown' 4 'contradicting-evidence' $aheadBy.Count }
if ($unordered.Count -gt 0) { Out-Proof 'unknown' 4 'competitor-order-unprovable' $aheadBy.Count }
if ($aheadBy.Count -gt 0) { Out-Proof 'ahead' 0 'admitted-before-an-older-young-shared-ticket-that-was-queued' $aheadBy.Count }
if ($notAheadBy.Count -gt 0) { Out-Proof 'not-ahead' 1 'an-older-young-shared-ticket-queued-at-enqueue-was-admitted-first' 0 }
Out-Proof 'ORDER_UNOBSERVED' 3 'no-older-young-shared-ticket-was-queued-at-admit' 0
} catch {
    # A value the arithmetic cannot take must still end in ONE typed verdict, never a bare error and a silent exit (pass 10 A3).
    Out-Proof 'unknown' 4 ('ledger-unusable: ' + ($_.Exception.Message -replace '\s+', ' '))
}
