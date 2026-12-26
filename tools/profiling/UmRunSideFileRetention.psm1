# UmRunSideFileRetention.psm1 - ULTRA-MAGNUS-G-SOURCE-ZIP-RETENTION-1.
#
# Bounded retention for the <jobId>-source.zip side files um-run.ps1 (UmRunDrop.psm1) places in an agent's inbox\.
# Neither agent ever moves or deletes a side file: Move-JobArtifacts (tools/profiling/bachelor/ultra-magnus-agent.ps1) and
# the Ultra-Magnus agent (tools/profiling/ultra-magnus-agent.ps1) move only the job script, its meta.json and its cancel
# file to processed\. Measured 2026-12-22T02:36Z: Ultra-Magnus inbox\ held 560 source zips (175.9 GB, 553 of them
# playback-attr-3-cuda-dllpair-*), G: had 7.3 MB free and every post-merge bench ended VENUE_SPACE_FLOOR.
#
# THE RULE (Invoke-UmRunSideFileRetention):
#   - candidates are plain files (no reparse point) directly in <AgentShare>\inbox whose name is <stem>-source.zip in any
#     case; nothing else is a candidate and nothing outside the inbox is touched (no recursion). The share root, inbox\,
#     running\ and any lease folder must be real directories, never a junction or link (else FAIL_CLOSED);
#   - candidates are grouped by SUBJECT (Get-UmRunSideFileSubject: the stem without its first 8..40-hex token and what
#     follows). After the call that runs it places its own side files (-IncomingName), each subject holds at most
#     -KeepNewest: the newest (by LastWriteTimeUtc, then name) are kept, one fewer per incoming file of that subject;
#   - a candidate is never deleted when the current call names it (-IncomingName / -ProtectName leaf, -ProtectJobId stem,
#     or its stem appears in -ProtectText, e.g. the job script about to be dropped), or a live job or lease names it: its
#     stem appears (case-insensitive) in the NAME of any inbox or running\ or lease file, or in the TEXT of any inbox,
#     running\ or lease file with a text extension (.ps1 .json .tmp .txt .csv .cancel; a .sidepart is name-only). Over-
#     matching only keeps more;
#   - FAIL CLOSED: any failed read, a text file over 64 MiB, running\ missing, or a linked folder: NOTHING is deleted;
#   - two-phase delete (closes the scan-then-delete race): every victim is first RENAMED to <name>.<nonce>.retire (a drop
#     reusing it by name then sees no file and copies its own), its size and time are checked against the listing, then
#     every protection is read AGAIN; a victim named by that second read, or any victim when the second read fails, the
#     deadline passes or -Cancel is set, is renamed back. Only the retired file this pass renamed is ever deleted, and a
#     delete counts only when the file is gone afterwards. A drop claims its job id (meta.json) before it looks for a
#     side file, so a drop that reuses a victim is always seen by the second read;
#   - a .retire left by a pass that died (older than 10 min, original name free) is renamed back first;
#   - -MaxSeconds bounds the pass: past it nothing more is renamed or deleted and retired files are restored;
#   - -DryRun lists exactly what would go and renames or deletes nothing.
#
# ASCII only.

Set-StrictMode -Version 3

$script:SourceZipPattern = '^(?<stem>[A-Za-z0-9][A-Za-z0-9._-]*)-source\.zip\z'
$script:RetirePattern = '^(?<orig>[A-Za-z0-9][A-Za-z0-9._-]*-source\.zip)\.(?<ts>[0-9]{14})\.[0-9a-f]{32}\.retire\z'
$script:LeaseFolders = @('slot-holders', 'notafter')
$script:TextExtensions = @('.ps1', '.json', '.tmp', '.txt', '.csv', '.cancel')
$script:MaxTextBytes = 64MB

function Get-UmRunSideFileSubject {
    # '<stem>-source.zip' (any case) -> its subject; $null for any other name.
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Name)
    $m = [regex]::Match($Name, $script:SourceZipPattern, [Text.RegularExpressions.RegexOptions]::IgnoreCase)
    if (-not $m.Success) { return $null }
    $stem = $m.Groups['stem'].Value
    $subject = [regex]::Replace($stem, '-[0-9A-Fa-f]{8,40}(-.*)?\z', '')
    if (-not $subject) { return $stem }
    return $subject
}

function Get-UmRunSourceZipStem([string]$Name) { return $Name.Substring(0, $Name.Length - '-source.zip'.Length) }

function Test-UmRunRealDirectory([string]$Path) {
    $i = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if (-not $i.PSIsContainer) { throw "$Path is not a directory" }
    if (($i.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { throw "$Path is a junction or link, not a real directory" }
    return $i
}

function Read-UmRunRetentionCorpus {
    # Every name and text a live job or lease could name a side file by. Throws on any failed read (the caller fails closed).
    param([Parameter(Mandatory = $true)][string]$AgentShare, [string[]]$SkipNames = @())
    $corpus = [System.Collections.Generic.List[string]]::new()
    $inbox = Join-Path $AgentShare 'inbox'
    $running = Join-Path $AgentShare 'running'
    if (-not (Test-Path -LiteralPath $running -PathType Container)) { throw "running\ is missing at $running, so no live job can be ruled out" }
    $folders = @($inbox, $running)
    foreach ($lf in $script:LeaseFolders) {
        $p = Join-Path $AgentShare $lf
        if (Test-Path -LiteralPath $p) { $folders += $p }
    }
    foreach ($dir in $folders) {
        [void](Test-UmRunRealDirectory $dir)
        foreach ($f in @(Get-ChildItem -LiteralPath $dir -Force -ErrorAction Stop)) {
            if ($dir -eq $inbox -and $SkipNames -contains $f.Name) { continue }
            $corpus.Add($f.Name)
            if ($f.PSIsContainer) { continue }
            if ($script:TextExtensions -notcontains $f.Extension.ToLowerInvariant()) { continue }
            if ($f.Length -gt $script:MaxTextBytes) { throw "$($f.FullName) is $($f.Length) bytes, too large to rule out" }
            $corpus.Add([string](Get-Content -LiteralPath $f.FullName -Raw -ErrorAction Stop))
        }
    }
    return , $corpus.ToArray()
}

function Test-UmRunRetireStale([string]$Name) {
    # A .retire whose own UTC stamp is more than 10 minutes old: the pass that renamed it is gone (a pass is bounded by -MaxSeconds).
    $m = [regex]::Match($Name, $script:RetirePattern)
    if (-not $m.Success) { return $false }
    $ts = [DateTime]::MinValue
    $styles = [Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal
    if (-not [DateTime]::TryParseExact($m.Groups['ts'].Value, 'yyyyMMddHHmmss', [Globalization.CultureInfo]::InvariantCulture, $styles, [ref]$ts)) { return $false }
    return $ts -lt [DateTime]::UtcNow.AddMinutes(-10)
}

function Test-UmRunStemNamed([string]$Stem, [string[]]$Corpus) {
    foreach ($t in $Corpus) { if ($t -and $t.IndexOf($Stem, [StringComparison]::OrdinalIgnoreCase) -ge 0) { return $true } }
    return $false
}

function Invoke-UmRunSideFileRetention {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$AgentShare,
        [ValidateRange(1, 1000)][int]$KeepNewest = 3,
        # Leaf names the calling submission is about to place: protected, and counted against their subject's budget.
        [string[]]$IncomingName = @(),
        [string[]]$ProtectName = @(),
        [string]$ProtectJobId = '',
        # Text the calling submission carries (its job script, its text side files): any stem it contains is protected.
        [string[]]$ProtectText = @(),
        [switch]$DryRun,
        [ValidateRange(1, 3600)][int]$MaxSeconds = 30,
        # Set $Cancel.cancel = $true from another thread to stop the pass (um-run's wall deadline): retired files are restored.
        [hashtable]$Cancel = $null,
        # Test seams. Production never passes them.
        [scriptblock]$Remover = { param($Path) Remove-Item -LiteralPath $Path -Force -ErrorAction Stop },
        [scriptblock]$TestHookBeforeProtectionRead = $null,
        [scriptblock]$TestHookAfterRetire = $null
    )
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $stop = { ($sw.Elapsed.TotalSeconds -ge $MaxSeconds) -or ($null -ne $Cancel -and [bool]$Cancel['cancel']) }
    $res = [ordered]@{ state = 'NOTHING'; reason = ''; keepNewest = $KeepNewest; candidates = 0; kept = 0; protected = @(); deleted = @(); failed = @(); restored = @(); bytesFreed = [long]0; bytesPlanned = [long]0 }
    $inbox = Join-Path $AgentShare 'inbox'
    try {
        [void](Test-UmRunRealDirectory $AgentShare)
        $inboxFull = (Test-UmRunRealDirectory $inbox).FullName.TrimEnd('\')
        $inboxFiles = @(Get-ChildItem -LiteralPath $inbox -File -Force -ErrorAction Stop)
    } catch {
        $res.state = 'FAIL_CLOSED'; $res.reason = "inbox unreadable: $($_.Exception.Message)"
        return [pscustomobject]$res
    }
    $inboxNames = @($inboxFiles | ForEach-Object { $_.Name })
    $restored = [System.Collections.Generic.List[string]]::new()
    if (-not $DryRun) {
        # A pass that died between its rename and its delete: give the file its name back (it is a candidate again).
        foreach ($f in @($inboxFiles | Where-Object { (Test-UmRunRetireStale $_.Name) })) {
            $orig = [regex]::Match($f.Name, $script:RetirePattern).Groups['orig'].Value
            if ($inboxNames -notcontains $orig) {
                try { Move-Item -LiteralPath $f.FullName -Destination (Join-Path $inbox $orig) -ErrorAction Stop; $restored.Add($orig) } catch { }
            }
        }
        if ($restored.Count -gt 0) {
            try { $inboxFiles = @(Get-ChildItem -LiteralPath $inbox -File -Force -ErrorAction Stop) } catch {
                $res.state = 'FAIL_CLOSED'; $res.reason = "inbox unreadable: $($_.Exception.Message)"; $res.restored = $restored.ToArray()
                return [pscustomobject]$res
            }
        }
    }
    $res.restored = $restored.ToArray()
    $cands = @($inboxFiles | Where-Object {
            ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) -eq 0 -and
            $null -ne (Get-UmRunSideFileSubject -Name $_.Name) -and
            [string]::Equals($_.DirectoryName.TrimEnd('\'), $inboxFull, [StringComparison]::OrdinalIgnoreCase) })
    $res.candidates = $cands.Count
    $incoming = @($IncomingName | Where-Object { $_ } | ForEach-Object { [IO.Path]::GetFileName([string]$_) })
    $candNames = @($cands | ForEach-Object { $_.Name.ToLowerInvariant() })
    $incomingBySubject = @{}
    foreach ($n in $incoming) {
        $s = Get-UmRunSideFileSubject -Name $n
        if ($null -ne $s -and $candNames -notcontains $n.ToLowerInvariant()) { $k = $s.ToLowerInvariant(); $incomingBySubject[$k] = 1 + [int]$incomingBySubject[$k] }
    }
    $drop = [System.Collections.Generic.List[object]]::new()
    foreach ($g in @($cands | Group-Object -Property { (Get-UmRunSideFileSubject -Name $_.Name).ToLowerInvariant() })) {
        $keep = [Math]::Max(0, $KeepNewest - [int]$incomingBySubject[$g.Name])
        $ordered = @($g.Group | Sort-Object -Property @{ Expression = { $_.LastWriteTimeUtc }; Descending = $true }, @{ Expression = { $_.Name }; Descending = $true })
        for ($i = $keep; $i -lt $ordered.Count; $i++) { $drop.Add($ordered[$i]) }
    }
    if ($drop.Count -eq 0) { $res.kept = $cands.Count; return [pscustomobject]$res }

    if ($TestHookBeforeProtectionRead) { $null = & $TestHookBeforeProtectionRead }
    $protectNames = @(@($incoming) + @($ProtectName | Where-Object { $_ } | ForEach-Object { [IO.Path]::GetFileName([string]$_) }))
    $callerText = @($ProtectText | Where-Object { $_ })
    $isProtected = {
        param($f, $corpus)
        $stem = Get-UmRunSourceZipStem $f.Name
        if (@($protectNames | Where-Object { [string]::Equals($_, $f.Name, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0) { return $true }
        if ($ProtectJobId -and [string]::Equals($stem, $ProtectJobId, [StringComparison]::OrdinalIgnoreCase)) { return $true }
        if (Test-UmRunStemNamed $stem $callerText) { return $true }
        return (Test-UmRunStemNamed $stem $corpus)
    }
    $candidateNames = @($cands | ForEach-Object { $_.Name })
    try {
        $corpus = Read-UmRunRetentionCorpus -AgentShare $AgentShare -SkipNames $candidateNames
    } catch {
        $res.state = 'FAIL_CLOSED'; $res.reason = "a job or lease read failed, so nothing was deleted: $($_.Exception.Message)"
        $res.kept = $cands.Count
        return [pscustomobject]$res
    }
    $go = [System.Collections.Generic.List[object]]::new()
    $protected = [System.Collections.Generic.List[string]]::new()
    foreach ($f in $drop) { if (& $isProtected $f $corpus) { $protected.Add($f.Name) } else { $go.Add($f) } }
    $res.protected = $protected.ToArray()
    $res.kept = $cands.Count - $go.Count
    foreach ($f in $go) { $res.bytesPlanned += [long]$f.Length }
    if ($DryRun) {
        $res.state = 'DRY_RUN'
        $res.deleted = @($go | ForEach-Object { [pscustomobject]@{ name = $_.Name; path = $_.FullName; bytes = [long]$_.Length; mtimeUtc = $_.LastWriteTimeUtc.ToString('o') } })
        return [pscustomobject]$res
    }
    if ($go.Count -eq 0) { $res.state = 'OK'; return [pscustomobject]$res }
    if (& $stop) { $res.state = 'TIMEOUT'; $res.reason = "the pass reached its $MaxSeconds s bound before renaming anything"; $res.kept = $cands.Count; return [pscustomobject]$res }

    # Phase 1: retire (rename) every victim, checking it is still the file that was listed.
    $nonce = [guid]::NewGuid().ToString('N')
    $failed = [System.Collections.Generic.List[object]]::new()
    $retired = [System.Collections.Generic.List[object]]::new()
    foreach ($f in $go) {
        if (& $stop) { break }
        $ret = Join-Path $inbox "$($f.Name).$([DateTime]::UtcNow.ToString('yyyyMMddHHmmss')).$nonce.retire"
        try { Move-Item -LiteralPath $f.FullName -Destination $ret -ErrorAction Stop } catch { $failed.Add([pscustomobject]@{ name = $f.Name; error = "rename: $($_.Exception.Message)" }); continue }
        $entry = [pscustomobject]@{ file = $f; retired = $ret }
        try {
            $now = Get-Item -LiteralPath $ret -Force -ErrorAction Stop
            if ($now.Length -ne $f.Length -or $now.LastWriteTimeUtc -ne $f.LastWriteTimeUtc) { throw "it changed after it was listed" }
            $retired.Add($entry)
        } catch {
            try { Move-Item -LiteralPath $ret -Destination $f.FullName -ErrorAction Stop } catch { }
            $failed.Add([pscustomobject]@{ name = $f.Name; error = "kept: $($_.Exception.Message)" })
        }
    }
    if ($TestHookAfterRetire) { $null = & $TestHookAfterRetire }
    # Phase 2: read every protection again; restore anything now named, or everything when that read fails or time is up.
    $again = $null; $againErr = ''
    try { $again = Read-UmRunRetentionCorpus -AgentShare $AgentShare -SkipNames @($candidateNames + @($retired | ForEach-Object { [IO.Path]::GetFileName($_.retired) })) } catch { $againErr = $_.Exception.Message }
    $deleted = [System.Collections.Generic.List[object]]::new()
    $lateProtected = [System.Collections.Generic.List[string]]::new()
    foreach ($e in $retired) {
        $f = $e.file
        $back = ($null -eq $again) -or (& $stop) -or (& $isProtected $f $again)
        if ($back) {
            if (Test-Path -LiteralPath $f.FullName) {
                # A drop placed its own verified copy under the name meanwhile: the retired one is a duplicate; it is kept and reported.
                $failed.Add([pscustomobject]@{ name = $f.Name; error = "kept as $([IO.Path]::GetFileName($e.retired)): the name was reused while it was retired" })
            } else {
                try { Move-Item -LiteralPath $e.retired -Destination $f.FullName -ErrorAction Stop } catch { $failed.Add([pscustomobject]@{ name = $f.Name; error = "restore: $($_.Exception.Message)" }) }
            }
            if ($null -ne $again -and -not (& $stop)) { $lateProtected.Add($f.Name) }
            continue
        }
        try { & { $ErrorActionPreference = 'Stop'; $null = & $Remover $e.retired } } catch { }
        if (Test-Path -LiteralPath $e.retired) {
            $why = 'delete failed; kept'
            if (-not (Test-Path -LiteralPath $f.FullName)) {
                try { Move-Item -LiteralPath $e.retired -Destination $f.FullName -ErrorAction Stop } catch { $why = "delete failed; kept as $([IO.Path]::GetFileName($e.retired))" }
            } else { $why = "delete failed; kept as $([IO.Path]::GetFileName($e.retired))" }
            $failed.Add([pscustomobject]@{ name = $f.Name; error = $why })
        } else {
            $deleted.Add([pscustomobject]@{ name = $f.Name; path = $f.FullName; bytes = [long]$f.Length; mtimeUtc = $f.LastWriteTimeUtc.ToString('o') })
            $res.bytesFreed += [long]$f.Length
        }
    }
    $res.protected = @($protected.ToArray() + $lateProtected.ToArray())
    $res.deleted = $deleted.ToArray()
    $res.failed = $failed.ToArray()
    $res.kept = $cands.Count - $deleted.Count
    if ($null -eq $again) { $res.state = 'FAIL_CLOSED'; $res.reason = "the second protection read failed, so every retired file was restored: $againErr" }
    elseif (& $stop) { $res.state = 'TIMEOUT'; $res.reason = "the pass reached its $MaxSeconds s bound or was cancelled; what it had retired was restored" }
    else { $res.state = 'OK' }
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
