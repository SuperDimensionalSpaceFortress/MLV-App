# UmRunSideFileRetention.psm1 - ULTRA-MAGNUS-G-SOURCE-ZIP-RETENTION-1.
#
# Bounded retention for the <jobId>-source.zip side files um-run.ps1 (UmRunDrop.psm1) places in an agent's inbox\.
# Neither agent ever moves or deletes a side file: Move-JobArtifacts (tools/profiling/bachelor/ultra-magnus-agent.ps1) and
# the Ultra-Magnus agent (tools/profiling/ultra-magnus-agent.ps1) move only the job script, its meta.json and its cancel
# file to processed\. Measured 2026-12-22T02:36Z: Ultra-Magnus inbox\ held 560 source zips (175.9 GB, 553 of them
# playback-attr-3-cuda-dllpair-*), G: had 7.3 MB free and every post-merge bench ended VENUE_SPACE_FLOOR.
#
# THE RULE (Invoke-UmRunSideFileRetention):
#   - candidates are plain files (no reparse point) directly in <AgentShare>\inbox whose name is <stem>-source.zip; nothing
#     else in the inbox is ever a candidate, and nothing outside it is ever listed or touched (no recursion);
#   - candidates are grouped by SUBJECT (Get-UmRunSideFileSubject: the stem with its first 8..40-hex token and everything
#     after it removed, so every playback-attr-3-cuda-dllpair-<sha12>[-tag] is one subject); the newest -KeepNewest per
#     subject (by LastWriteTimeUtc, then name) are kept;
#   - a candidate is never deleted when the current invocation names it (-ProtectName leaf, or its stem is -ProtectJobId),
#     or when a live job or lease names it: its stem appears (case-insensitive) in the NAME or the TEXT of any inbox job
#     script, claim (.meta.json), in-flight placement (.sidepart / .tmp), any file in running\, or any file in the lease
#     folders slot-holders\ and notafter\. Over-matching only keeps more.
#   - FAIL CLOSED: when any of those reads fails (an unreadable folder or file, running\ missing, a lease folder that exists
#     but cannot be listed), NOTHING is deleted and the result says FAIL_CLOSED with the reason.
#   - -DryRun lists exactly what would go and deletes nothing.
# A file whose delete fails is reported and kept; the others still go.
#
# Residual race (named, not closed): a drop that claims a NEW job id naming an OLD candidate after this function read the
# claims and before it deleted that candidate. Side files are named by their own job id and a job id is never reused
# (UmRunDrop refuses an id whose result exists), so this needs a job that names another job's side file; the drop's own
# hash check then fails it loudly (UMRUN_SIDEFILE_MISSING / the job's sourceArchive step), never silently.
#
# ASCII only.

Set-StrictMode -Version 3

$script:SourceZipPattern = '^(?<stem>[A-Za-z0-9][A-Za-z0-9._-]*)-source\.zip$'
$script:LeaseFolders = @('slot-holders', 'notafter')

function Get-UmRunSideFileSubject {
    # '<stem>-source.zip' -> its subject; $null for any other name.
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Name)
    $m = [regex]::Match($Name, $script:SourceZipPattern)
    if (-not $m.Success) { return $null }
    $stem = $m.Groups['stem'].Value
    $subject = [regex]::Replace($stem, '-[0-9A-Fa-f]{8,40}(-.*)?$', '')
    if (-not $subject) { return $stem }
    return $subject
}

function Read-UmRunRetentionCorpus {
    # Every name and text a live job or lease could name a side file by. Throws on any unreadable read (the caller fails closed).
    param([Parameter(Mandatory = $true)][string]$AgentShare, [Parameter(Mandatory = $true)][object[]]$InboxFiles)
    $corpus = [System.Collections.Generic.List[string]]::new()
    foreach ($f in $InboxFiles) {
        $n = $f.Name
        if ($n -like '*.job.ps1' -or $n -like '*.meta.json' -or $n -like '*.sidepart' -or $n -like '*.tmp') {
            $corpus.Add($n)
            if ($n -like '*.job.ps1' -or $n -like '*.meta.json') {
                $corpus.Add([string](Get-Content -LiteralPath $f.FullName -Raw -ErrorAction Stop))
            }
        }
    }
    $running = Join-Path $AgentShare 'running'
    if (-not (Test-Path -LiteralPath $running -PathType Container)) { throw "running\ is missing at $running, so no live job can be ruled out" }
    $folders = @($running)
    foreach ($lf in $script:LeaseFolders) {
        $p = Join-Path $AgentShare $lf
        if (Test-Path -LiteralPath $p) { $folders += $p }
    }
    foreach ($dir in $folders) {
        foreach ($f in @(Get-ChildItem -LiteralPath $dir -Force -ErrorAction Stop)) {
            $corpus.Add($f.Name)
            if (-not $f.PSIsContainer) { $corpus.Add([string](Get-Content -LiteralPath $f.FullName -Raw -ErrorAction Stop)) }
        }
    }
    return , $corpus.ToArray()
}

function Invoke-UmRunSideFileRetention {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$AgentShare,
        [ValidateRange(1, 1000)][int]$KeepNewest = 3,
        [string[]]$ProtectName = @(),
        [string]$ProtectJobId = '',
        [switch]$DryRun,
        # Test seam: deletes one file. Production never passes it.
        [scriptblock]$Remover = { param($Path) Remove-Item -LiteralPath $Path -Force -ErrorAction Stop },
        # Test seam: invoked with no arguments after the candidates were listed and before the protections are read.
        [scriptblock]$TestHookBeforeProtectionRead = $null
    )
    $res = [ordered]@{ state = 'NOTHING'; reason = ''; keepNewest = $KeepNewest; candidates = 0; kept = 0; protected = @(); deleted = @(); failed = @(); bytesFreed = [long]0; bytesPlanned = [long]0 }
    $inbox = Join-Path $AgentShare 'inbox'
    try {
        $inboxFull = (Get-Item -LiteralPath $inbox -Force -ErrorAction Stop).FullName.TrimEnd('\')
        $inboxFiles = @(Get-ChildItem -LiteralPath $inbox -File -Force -ErrorAction Stop)
    } catch {
        $res.state = 'FAIL_CLOSED'; $res.reason = "inbox unreadable: $($_.Exception.Message)"
        return [pscustomobject]$res
    }
    $cands = @($inboxFiles | Where-Object {
            ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0 -and
            $null -ne (Get-UmRunSideFileSubject -Name $_.Name) -and
            [string]::Equals($_.DirectoryName.TrimEnd('\'), $inboxFull, [StringComparison]::OrdinalIgnoreCase) })
    $res.candidates = $cands.Count
    $drop = [System.Collections.Generic.List[object]]::new()
    foreach ($g in @($cands | Group-Object -Property { (Get-UmRunSideFileSubject -Name $_.Name).ToLowerInvariant() })) {
        $ordered = @($g.Group | Sort-Object -Property @{ Expression = { $_.LastWriteTimeUtc }; Descending = $true }, @{ Expression = { $_.Name }; Descending = $true })
        for ($i = $KeepNewest; $i -lt $ordered.Count; $i++) { $drop.Add($ordered[$i]) }
    }
    if ($drop.Count -eq 0) { $res.kept = $cands.Count; return [pscustomobject]$res }

    if ($TestHookBeforeProtectionRead) { & $TestHookBeforeProtectionRead }
    try {
        $corpus = Read-UmRunRetentionCorpus -AgentShare $AgentShare -InboxFiles $inboxFiles
    } catch {
        $res.state = 'FAIL_CLOSED'; $res.reason = "a job or lease read failed, so nothing was deleted: $($_.Exception.Message)"
        $res.kept = $cands.Count
        return [pscustomobject]$res
    }
    $protectNames = @($ProtectName | Where-Object { $_ } | ForEach-Object { [IO.Path]::GetFileName([string]$_) })
    $go = [System.Collections.Generic.List[object]]::new()
    $protected = [System.Collections.Generic.List[string]]::new()
    foreach ($f in $drop) {
        $stem = $f.Name.Substring(0, $f.Name.Length - '-source.zip'.Length)
        $named = ($protectNames -contains $f.Name) -or ($ProtectJobId -and [string]::Equals($stem, $ProtectJobId, [StringComparison]::OrdinalIgnoreCase))
        if (-not $named) {
            foreach ($t in $corpus) {
                if ($t -and $t.IndexOf($stem, [StringComparison]::OrdinalIgnoreCase) -ge 0) { $named = $true; break }
            }
        }
        if ($named) { $protected.Add($f.Name) } else { $go.Add($f) }
    }
    $res.protected = $protected.ToArray()
    $res.kept = $cands.Count - $go.Count
    foreach ($f in $go) { $res.bytesPlanned += [long]$f.Length }
    if ($DryRun) {
        $res.state = 'DRY_RUN'
        $res.deleted = @($go | ForEach-Object { [pscustomobject]@{ name = $_.Name; path = $_.FullName; bytes = [long]$_.Length; mtimeUtc = $_.LastWriteTimeUtc.ToString('o') } })
        return [pscustomobject]$res
    }
    $deleted = [System.Collections.Generic.List[object]]::new()
    $failed = [System.Collections.Generic.List[object]]::new()
    foreach ($f in $go) {
        try {
            & $Remover $f.FullName
            $deleted.Add([pscustomobject]@{ name = $f.Name; path = $f.FullName; bytes = [long]$f.Length; mtimeUtc = $f.LastWriteTimeUtc.ToString('o') })
            $res.bytesFreed += [long]$f.Length
        } catch {
            $failed.Add([pscustomobject]@{ name = $f.Name; error = $_.Exception.Message })
        }
    }
    $res.deleted = $deleted.ToArray()
    $res.failed = $failed.ToArray()
    $res.kept = $cands.Count - $deleted.Count
    $res.state = 'OK'
    return [pscustomobject]$res
}

function Format-UmRunSideFileRetentionLine {
    # The one line um-run.ps1 prints for a retention pass.
    param([Parameter(Mandatory = $true)]$Result)
    $line = "UMRUN_SIDEFILE_RETENTION state=$($Result.state) keepNewest=$($Result.keepNewest) candidates=$($Result.candidates) kept=$($Result.kept) protected=$(@($Result.protected).Count) deleted=$(@($Result.deleted).Count) failed=$(@($Result.failed).Count) bytesFreed=$($Result.bytesFreed)"
    if ($Result.reason) { $line += " reason=$($Result.reason)" }
    return $line
}

Export-ModuleMember -Function Get-UmRunSideFileSubject, Invoke-UmRunSideFileRetention, Format-UmRunSideFileRetentionLine
