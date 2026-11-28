<#
.SYNOPSIS
  Read-only order check for one exclusive-short heavy-slot ticket (VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1, r6, Grok G4).

.DESCRIPTION
  The ledger's admit line carries the class a ticket ASKED for and the wait; heavy-slot writes the requested class even when it ordered the
  ticket as shared (heavy-slot.ps1:723-724 vs :599, :301-306), so that line reads the same whether or not the stage was promoted. This script reads a
  ledger file (never writes, takes no lock, shares DELETE so heavy-slot's own replace is never blocked) and prints ONE line:

    HEAVY_SLOT_ORDER_PROOF verdict=<ahead|not-ahead|ORDER_UNOBSERVED|unknown> ticket=<id> older_shared_queued=<n> reason=<why>

  ahead            exit 0: the stage ticket was admitted while at least one OLDER shared ticket, under 60 min old at that moment, was still
                   queued (its admit line comes later). Oldest-first would have admitted that ticket first.
  not-ahead        exit 1: an older shared ticket under 60 min old, queued when the stage enqueued, was admitted BEFORE the stage.
  ORDER_UNOBSERVED exit 3: neither occurred (no older young shared ticket was waiting). Never a success: the build proves nothing about order.
  unknown          exit 4: ledger missing or unreadable, no admit line for the ticket, an admit class other than exclusive-short, or
                   contradicting evidence. Never read as ahead.
  A ticket's enqueue time is the UTC stamp at the start of its id (yyyyMMddTHHmmssfffZ-...).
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
$admits = foreach ($line in ($text -split "`n")) {
    if (-not $line.Contains('"event":"admit"')) { continue }
    try { $r = $line | ConvertFrom-Json -ErrorAction Stop } catch { continue }
    $enq = Get-Enq ([string]$r.ticket)
    $at = $r.at
    if ($at -is [DateTime]) { $at = $at.ToUniversalTime() } else { $p = [DateTime]::MinValue; if ([DateTime]::TryParse([string]$at, $inv, 'AssumeUniversal,AdjustToUniversal', [ref]$p)) { $at = $p } else { $at = $null } }
    if ($enq -and $at) { [pscustomobject]@{ Ticket = [string]$r.ticket; Class = [string]$r.class; Enq = $enq; At = $at } }
}
$stage = @($admits | Where-Object { $_.Ticket -ceq $TicketId }) | Select-Object -First 1
if (-not $stage) { Out-Proof 'unknown' 4 'no-admit-line-for-ticket' }
if ($stage.Class -cne 'exclusive-short') { Out-Proof 'unknown' 4 ('admit-class-is-' + $stage.Class) }
$young = [TimeSpan]::FromMinutes(60)
$older = @($admits | Where-Object { $_.Class -ceq 'shared' -and $_.Enq -lt $stage.Enq -and ($stage.At - $_.Enq) -lt $young })
$queuedAfter = @($older | Where-Object { $_.At -gt $stage.At })
$admittedFirst = @($older | Where-Object { $_.At -lt $stage.At -and $_.At -gt $stage.Enq })
if ($queuedAfter.Count -gt 0 -and $admittedFirst.Count -gt 0) { Out-Proof 'unknown' 4 'contradicting-evidence' $queuedAfter.Count }
if ($queuedAfter.Count -gt 0) { Out-Proof 'ahead' 0 'admitted-before-an-older-young-shared-ticket-that-was-queued' $queuedAfter.Count }
if ($admittedFirst.Count -gt 0) { Out-Proof 'not-ahead' 1 'an-older-young-shared-ticket-was-admitted-first' 0 }
Out-Proof 'ORDER_UNOBSERVED' 3 'no-older-young-shared-ticket-was-queued-at-admit' 0
