# Test stub of the machine heavy-slot CLI (C:\ProgramData\HeavySlot\bin\heavy-slot.ps1), for test_build_guard.py.
# It never touches a kernel mutex or the real state directory. STUB_HEAVY_SLOT_MODE picks the behaviour:
#   run        print the ticket line, run the command after '--', return its exit code (the real run path)
#   unguarded  as run, but export no HEAVY_SLOT_HELD / HEAVY_SLOT_HELD_START: heavy-slot's own fail-open (M6) that runs the holder
#              without its slot, so the holder writes owner=none
#   marked75   print the ticket line, write a marker that names this run to --exit-file, exit 75
#   unmarked75 print the ticket line, exit 75 with no marker
#   forged75   print the ticket line, write a marker with another nonce, exit 75
#   marked9    print the ticket line, write a matching marker that says code 9, exit 9 (not a heavy-slot code)
#   marked     print the ticket line, write a matching marker for STUB_HEAVY_SLOT_CODE, exit with it (75/76/77)
#   bare       print the ticket line, exit STUB_HEAVY_SLOT_CODE before any admission, no marker
#   readyexit  stands in for a holder that wrote its ready file and then ended: write the ready file named in the
#              holder's -EncodedCommand, wait STUB_HEAVY_SLOT_HOLD_S seconds (default 0), exit STUB_HEAVY_SLOT_CODE (default 0)
#   passthrough  heavy-slot's nested run under a verified ancestor slot: ticket passthrough-<pid>, inherited HEAVY_SLOT_HELD kept, then run
#   pinwarn    print heavy-slot's own PIN MISMATCH warning, then behave as run
#   queued     a scripted queue with NO real time passing: STUB_HEAVY_SLOT_QUEUE_MIN is how many minutes of other work stand ahead of this
#              ticket. A --wait of at least that many minutes is admitted (behaves as run); a shorter one is the timed-out refusal (behaves
#              as marked75). Each call is a NEW ticket, as in the real CLI, so a refused caller that retries starts at the back.
#   slots      the real CLI's rule for a shared ticket, on plain files (no mutex): this run waits up to --wait for ANY ONE free slot k below
#              its own HEAVY_SLOT_COUNT (unset or not a number: 1), a slot being the file STUB_HEAVY_SLOT_DIR\slot-<k>.lock held open with
#              no sharing. Admitted, it behaves as run and gives the slot back when it ends (its log line names the slot); else marked75.
#              The queue order of the real CLI is not modelled.
#   readyorphan  a holder child writes the ready file and ends (after STUB_HEAVY_SLOT_CHILD_S seconds, default 0), while
#              heavy-slot itself stays up STUB_HEAVY_SLOT_HOLD_S
#              seconds (its release work after the child), then exits STUB_HEAVY_SLOT_CODE (default 0).
#              STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT=1 publishes the ready file only once that child has ended (see the mode).
#   locklog    hold this run's log open with read access and no read sharing, print the PIN MISMATCH warning, then run
#   readypartial  publish the ready file in two writes, like a reader catching it half written: first only the ticket and
#              holder lines (no owner, no 'end'), then after STUB_HEAVY_SLOT_CHILD_S seconds (default 2) the complete record,
#              whose owner=<pid>@1 names no running process (a dead slot owner); STUB_HEAVY_SLOT_FINAL=malformed writes a
#              complete record whose holder line does not parse instead. STUB_HEAVY_SLOT_FINAL=none never writes the complete
#              record (the publication failed and the holder's trap ended it); =empty writes an empty ready file and nothing
#              more. Then it waits STUB_HEAVY_SLOT_HOLD_S and exits STUB_HEAVY_SLOT_CODE.
# The real-path modes (run, pinwarn, locklog) export HEAVY_SLOT_HELD and HEAVY_SLOT_HELD_START (this process's start time,
# or STUB_HEAVY_SLOT_HELD_START, which stands in for a pid reused since the slot owner exported its start time).
# STUB_HEAVY_SLOT_DELAY_S (run, pinwarn and readyexit) waits that many seconds before starting the child, like a queue wait for the slot.
# Every call appends one JSON line (argv, the two EXPECT variables, the slot-selection variables it inherited, and the
# child's start and end) to STUB_HEAVY_SLOT_LOG.
$argv = @($args)
$mode = if ($env:STUB_HEAVY_SLOT_MODE) { $env:STUB_HEAVY_SLOT_MODE } else { 'run' }
$ticket = 'stub-{0}' -f $PID
# passthrough: heavy-slot's own nested run (Test-HeldPassthrough verified an ancestor's slot): ticket passthrough-<pid>, the inherited
# HEAVY_SLOT_HELD / _START left as they are, the class never looked at.
if ($mode -eq 'passthrough') { $ticket = 'passthrough-{0}' -f $PID }
$nonce = [Guid]::NewGuid().ToString('N')
[Console]::Error.WriteLine("HEAVY-SLOT TICKET $ticket $nonce")
$exitFile = $null
$command = @()
for ($i = 0; $i -lt $argv.Count; $i++) {
    if ($argv[$i] -eq '--exit-file') { $exitFile = $argv[$i + 1] }
    if ($argv[$i] -eq '--') { $command = @($argv | Select-Object -Skip ($i + 1)); break }
}
$record = [ordered]@{ argv = $argv; expectSha = $env:HEAVY_SLOT_EXPECT_SHA256; expectKeeper = $env:HEAVY_SLOT_EXPECT_KEEPER; mode = $mode; childStart = $null; childEnd = $null
    slotEnv = [ordered]@{ name = $env:HEAVY_SLOT_NAME; count = $env:HEAVY_SLOT_COUNT; dir = $env:HEAVY_SLOT_DIR; keeperOwner = $env:HEAVY_SLOT_KEEPER_OWNER
        held = $env:HEAVY_SLOT_HELD; heldStart = $env:HEAVY_SLOT_HELD_START; heldName = $env:HEAVY_SLOT_HELD_NAME } }
function Write-StubMarker([string]$Nonce, [int]$Code = 75) {
    $marker = [ordered]@{ source = 'heavy-slot'; code = $Code; reason = 'timed out after 3600s waiting for the slot'; ticket = $ticket; nonce = $Nonce; pid = $PID }
    if ($exitFile) { Set-Content -LiteralPath $exitFile -Value ($marker | ConvertTo-Json -Compress) -Encoding ascii }
}
$code = 0
$stubCode = if ($env:STUB_HEAVY_SLOT_CODE) { [int]$env:STUB_HEAVY_SLOT_CODE } else { 0 }
if ($mode -eq 'locklog') { $held = [IO.File]::Open(($exitFile -replace '\.exit\.json$', '.log'), 'Open', 'Read', 'Write') }
if ($mode -in 'pinwarn', 'locklog') { [Console]::Error.WriteLine('HEAVY-SLOT WARN: PIN MISMATCH: this heavy-slot.ps1 is 00, HEAVY_SLOT_EXPECT_SHA256 is 11') }
function Get-StubReadyPath {
    $encoded = $command[[array]::IndexOf($command, '-EncodedCommand') + 1]
    $holder = [Text.Encoding]::Unicode.GetString([Convert]::FromBase64String($encoded))
    if ($holder -match "(?m)^Set-Content -LiteralPath '((?:[^']|'')+)'") { return ($Matches[1] -replace "''", "'") }
}
$waitMin = 0.0
for ($i = 0; $i -lt $argv.Count; $i++) {
    if ($argv[$i] -eq '--') { break }
    if ($argv[$i] -eq '--wait' -and $argv[$i + 1] -match '^(\d+(\.\d+)?)m$') { $waitMin = [double]::Parse($Matches[1], [Globalization.CultureInfo]::InvariantCulture) }
}
$slotFile = $null
if ($mode -eq 'slots') {
    $slotCount = 0
    if (-not [int]::TryParse([string]$env:HEAVY_SLOT_COUNT, [ref]$slotCount) -or $slotCount -lt 1) { $slotCount = 1 }
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while ($true) {
        for ($k = 0; $k -lt $slotCount -and -not $slotFile; $k++) {
            try { $slotFile = [IO.File]::Open((Join-Path $env:STUB_HEAVY_SLOT_DIR "slot-$k.lock"), 'OpenOrCreate', 'ReadWrite', 'None'); $record.slot = $k } catch [IO.IOException] { }
        }
        if ($slotFile -or $clock.Elapsed.TotalMinutes -ge $waitMin) { break }
        Start-Sleep -Milliseconds 100
    }
    $mode = if ($slotFile) { 'run' } else { 'marked75' }
    $record.mode = "slots->$mode"
}
if ($mode -eq 'queued') {
    $mode = if ($waitMin -ge [double]::Parse($env:STUB_HEAVY_SLOT_QUEUE_MIN, [Globalization.CultureInfo]::InvariantCulture)) { 'run' } else { 'marked75' }
    $record.mode = "queued->$mode"
}
switch ($mode) {
    'marked75' { Write-StubMarker $nonce; $code = 75 }
    'forged75' { Write-StubMarker ([Guid]::NewGuid().ToString('N')); $code = 75 }
    'unmarked75' { $code = 75 }
    'marked9' { Write-StubMarker $nonce 9; $code = 9 }
    'marked' { Write-StubMarker $nonce $stubCode; $code = $stubCode }
    'bare' { $code = $stubCode }
    'readyexit' {
        if ($env:STUB_HEAVY_SLOT_DELAY_S) { Start-Sleep -Seconds ([int]$env:STUB_HEAVY_SLOT_DELAY_S) }
        $ticks = (Get-Process -Id $PID).StartTime.ToUniversalTime().Ticks
        Set-Content -LiteralPath (Get-StubReadyPath) -Value @("${ticket}:$PID", "holder=$PID@$ticks", 'owner=none', 'end') -Encoding ascii
        $record.childStart = [DateTime]::UtcNow.ToString('o')
        if ($env:STUB_HEAVY_SLOT_HOLD_S) { Start-Sleep -Seconds ([double]$env:STUB_HEAVY_SLOT_HOLD_S) }
        $record.childEnd = [DateTime]::UtcNow.ToString('o')
        $code = $stubCode
    }
    'readyorphan' {
        $ready = (Get-StubReadyPath) -replace "'", "''"
        $childS = if ($env:STUB_HEAVY_SLOT_CHILD_S) { [double]$env:STUB_HEAVY_SLOT_CHILD_S } else { 0 }
        # STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT=1: the child writes a staging file and this stub publishes it as the ready file only
        # after the child has ended, so the guard's first read of the ready file always finds its holder already gone (the
        # guard polls every 250 ms, and a holder that is still shutting down when it is read is an admission, not a requeue).
        $readyPath = $ready -replace "''", "'"
        if ($env:STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT -eq '1') { $ready = ($readyPath + '.staging') -replace "'", "''" }
        $record.childStart = [DateTime]::UtcNow.ToString('o')
        & $command[0] -NoProfile -NonInteractive -Command "Set-Content -LiteralPath '$ready' -Value @('${ticket}:$PID', ('holder={0}@{1}' -f `$PID, (Get-Process -Id `$PID).StartTime.ToUniversalTime().Ticks), 'owner=none', 'end') -Encoding ascii; Start-Sleep -Seconds $childS"
        if ($env:STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT -eq '1') { Move-Item -LiteralPath ($readyPath + '.staging') -Destination $readyPath -Force }
        $record.childEnd = [DateTime]::UtcNow.ToString('o')
        if ($env:STUB_HEAVY_SLOT_HOLD_S) { Start-Sleep -Seconds ([double]$env:STUB_HEAVY_SLOT_HOLD_S) }
        $code = $stubCode
    }
    'readypartial' {
        $ready = Get-StubReadyPath
        $ticks = (Get-Process -Id $PID).StartTime.ToUniversalTime().Ticks
        $record.childStart = [DateTime]::UtcNow.ToString('o')
        if ($env:STUB_HEAVY_SLOT_FINAL -eq 'empty') { [IO.File]::WriteAllText($ready, '') }
        else { Set-Content -LiteralPath $ready -Value @("${ticket}:$PID", "holder=$PID@$ticks") -Encoding ascii }
        Start-Sleep -Seconds $(if ($env:STUB_HEAVY_SLOT_CHILD_S) { [double]$env:STUB_HEAVY_SLOT_CHILD_S } else { 2 })
        $final = if ($env:STUB_HEAVY_SLOT_FINAL -eq 'malformed') { @("${ticket}:$PID", "holder=$PID", 'owner=none', 'end') }
                 elseif ($env:STUB_HEAVY_SLOT_FINAL -notin 'none', 'empty') { @("${ticket}:$PID", "holder=$PID@$ticks", "owner=$PID@1", 'end') }
        if ($final) { Set-Content -LiteralPath $ready -Value $final -Encoding ascii }
        if ($env:STUB_HEAVY_SLOT_HOLD_S) { Start-Sleep -Seconds ([double]$env:STUB_HEAVY_SLOT_HOLD_S) }
        $record.childEnd = [DateTime]::UtcNow.ToString('o')
        $code = $stubCode
    }
    default {
        if ($env:STUB_HEAVY_SLOT_DELAY_S) { Start-Sleep -Seconds ([int]$env:STUB_HEAVY_SLOT_DELAY_S) }
        $record.childStart = [DateTime]::UtcNow.ToString('o')
        if ($mode -eq 'passthrough') {
            # nothing exported: the child inherits the ancestor's HEAVY_SLOT_HELD as the guard passed it
        } elseif ($mode -eq 'unguarded') {
            # heavy-slot's own fail-open (M6): the holder runs WITHOUT the slot, so nothing is exported and it writes owner=none.
            $env:HEAVY_SLOT_HELD = $null; $env:HEAVY_SLOT_HELD_START = $null
        } else {
            $env:HEAVY_SLOT_HELD = "${ticket}:$PID"
            # Like the real CLI, the owner's start time goes beside it; STUB_HEAVY_SLOT_HELD_START stands in for a reused pid.
            $env:HEAVY_SLOT_HELD_START = if ($env:STUB_HEAVY_SLOT_HELD_START) { $env:STUB_HEAVY_SLOT_HELD_START } else { (Get-Process -Id $PID).StartTime.ToUniversalTime().ToString('o') }
        }
        $exe = $command[0]
        $rest = @(if ($command.Count -gt 1) { $command[1..($command.Count - 1)] })
        & $exe @rest
        $code = $LASTEXITCODE
        $record.childEnd = [DateTime]::UtcNow.ToString('o')
    }
}
if ($slotFile) { $slotFile.Dispose() }
if ($env:STUB_HEAVY_SLOT_LOG) { Add-Content -LiteralPath $env:STUB_HEAVY_SLOT_LOG -Value ($record | ConvertTo-Json -Compress) -Encoding ascii }
exit $code
