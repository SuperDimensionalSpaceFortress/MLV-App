<#
.SYNOPSIS
  Read-only order check for one exclusive-short heavy-slot ticket (VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1, r6, Grok G4).

.DESCRIPTION
  The ledger's admit line carries the class a ticket ASKED for and the wait; heavy-slot writes the requested class even when it ordered the
  ticket as shared (heavy-slot.ps1:723-724 vs :599, :301-306), so that line reads the same whether or not the stage was promoted. This script reads a
  ledger file (never writes, takes no lock, shares DELETE so heavy-slot's own replace is never blocked) and prints ONE line:

    HEAVY_SLOT_ORDER_PROOF verdict=<ahead|not-ahead|ORDER_UNOBSERVED|unknown> ticket=<id> older_shared_queued=<n> reason=<why>

  The ledger has NO enqueue event, so precedence is judged from two clocks that are kept apart (r9, pass 9 A1-A3):
    ORDER  = the physical append order of the admit lines (a line is appended at the moment its ticket is admitted);
    TIME   = bounds on each ticket's enqueue and slot-acquire instants, taken from its OWN admit line: acquire <= at - settleMs, and
             enqueue <= at - settleMs - waitedMs; acquire >= at - settleMs - samples*15 s (10 s interval + a load read); the enqueue is never
             before the stamp at the start of its id (yyyyMMddTHHmmssfffZ-...), because heavy-slot creates the id first. The id stamp is
             therefore a LOWER bound on the enqueue, never the enqueue itself (A1). A line without waitedMs, settleMs and samples has no
             upper bound, so what depends on it is unknown.
  A shared ticket under 60 min old (by id stamp) at the stage's admit is a COMPETITOR. It is OLDER when its enqueue upper bound is before the
  stage's enqueue lower bound, and YOUNGER when the reverse holds; any other pair is UNORDERED.

  ahead            exit 0: a competitor PROVED older was appended AFTER the stage's admit line, so it was still queued when the stage was
                   admitted (an exclusive-short ticket takes the whole machine, so a holder cannot overlap it).
  not-ahead        exit 1: a competitor PROVED older, and PROVED still queued when the stage enqueued (its slot acquire lower bound is after the
                   stage's enqueue upper bound), was appended BEFORE the stage's admit line. A shared ticket that already HELD the slot when
                   the stage enqueued is a wait for an existing holder, never not-ahead (A2).
  ORDER_UNOBSERVED exit 3: every competitor was proved younger, or proved to hold the slot already, or there is none. Never a success.
  unknown          exit 4: ledger missing or unreadable, no admit line for the ticket, an admit class other than exclusive-short, an unordered
                   competitor, contradicting evidence, or a competitor whose `at` stamp disagrees with its physical order against the stage's
                   (a clock stepped back: reason contradictory-chronology, A3). Never read as ahead.
  `ahead` and `not-ahead` are proved from these bounds, but the ledger is still a record of the ask and the wait: an exact enqueue event
  is what HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1 (QUEUED, P2) would add; until it lands a ticket outside the bounds reads unknown.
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
    $p = $Rec.PSObject.Properties[$Name]
    if ($p -and ($p.Value -is [int] -or $p.Value -is [long] -or $p.Value -is [double]) -and $p.Value -ge 0) { return [double]$p.Value }
    return $null
}
$samplePad = [TimeSpan]::FromSeconds(15)    # one sample = a 10 s interval plus a load read
$queueGap = [TimeSpan]::FromSeconds(15)     # the queue write precedes heavy-slot's wait clock by at most its state-lock retries
$clockTolerance = [TimeSpan]::FromSeconds(1)
$idx = 0
$admits = foreach ($line in ($text -split "`n")) {
    $idx++
    if (-not $line.Contains('"event":"admit"')) { continue }
    try { $r = $line | ConvertFrom-Json -ErrorAction Stop } catch { continue }
    $enq = Get-Enq ([string]$r.ticket)
    $at = $r.at
    if ($at -is [DateTime]) { $at = $at.ToUniversalTime() } else { $p = [DateTime]::MinValue; if ([DateTime]::TryParse([string]$at, $inv, 'AssumeUniversal,AdjustToUniversal', [ref]$p)) { $at = $p } else { $at = $null } }
    if (-not ($enq -and $at)) { continue }
    # Bounds from the line's own fields (see .DESCRIPTION). Without all three the upper bounds are the admit stamp itself.
    $w = Get-Num $r 'waitedMs'; $s = Get-Num $r 'settleMs'; $n = Get-Num $r 'samples'
    $acqHi = $at; $acqLo = $enq; $enqHi = $at; $enqLo = $enq
    if ($null -ne $w -and $null -ne $s -and $null -ne $n) {
        $acqHi = $at - [TimeSpan]::FromMilliseconds($s)
        $acqLo = $acqHi - [TimeSpan]::FromTicks($samplePad.Ticks * [long]$n)
        $enqHi = $acqHi - [TimeSpan]::FromMilliseconds($w)
        $lo = $acqLo - [TimeSpan]::FromMilliseconds($w) - $queueGap
        if ($lo -gt $enqLo) { $enqLo = $lo }
    }
    [pscustomobject]@{ Ticket = [string]$r.ticket; Class = [string]$r.class; Enq = $enq; At = $at; Idx = $idx; AcqHi = $acqHi; AcqLo = $acqLo; EnqHi = $enqHi; EnqLo = $enqLo }
}
$stageLines = @($admits | Where-Object { $_.Ticket -ceq $TicketId })
$stage = $stageLines | Select-Object -First 1
if (-not $stage) { Out-Proof 'unknown' 4 'no-admit-line-for-ticket' }
if ($stage.Class -cne 'exclusive-short') { Out-Proof 'unknown' 4 ('admit-class-is-' + $stage.Class) }
# Sibling of A3: a ticket is admitted once, and never before its own id was minted; either one means the ledger or a clock cannot be trusted.
if ($stageLines.Count -gt 1) { Out-Proof 'unknown' 4 'duplicate-admit-line-for-ticket' }
if (($stage.Enq - $stage.At) -gt $clockTolerance) { Out-Proof 'unknown' 4 'stage-admitted-before-its-own-id' }
$young = [TimeSpan]::FromMinutes(60)
$rivals = @($admits | Where-Object { $_.Class -ceq 'shared' -and $_.Ticket -cne $stage.Ticket -and ($stage.At - $_.Enq) -lt $young })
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
