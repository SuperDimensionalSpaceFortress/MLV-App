# CI-SELF-HOSTED-CONSOLE-AND-CURSOR-ROWS-1: what a step says about a console_tests run after the process is gone.
#
# Dot-source it, then:
#   $run = Start-ConsoleRunReceipt -Directory <folder>
#   & "...\console_tests.exe" --check-golden
#   $code = $LASTEXITCODE                         # right behind the program, before any other native command
#   $step = Complete-ConsoleRunReceipt -Run $run -NativeExit $code
#   $host.SetShouldExit($step)                    # the shell of the job (pwsh -Command ". '{0}'") turns every `exit <n>` of a step into 1
#   exit $step
#
# The program writes the receipt (tests/common/run_receipt.h). This side adds what only a parent can see: the native exit code.
# It prints one CONSOLE-RUN line, writes the same record beside the receipt, and returns the code for the step:
#   0             the program ended with 0 and its receipt, made for this run, says success with a golden that matched
#   native code   every other end with a code that is not 0, unchanged
#   70            the program ended with 0, but the receipt does not bear that out
#   71            the program did not start
# It names no cause that was not seen: when the terminal record is missing, the process ended without running its own end.

$ConsoleRunReceiptMaxBytes = 2048
# reason -> the exit codes main() of console_tests gives it; $null: any code but 0 (the program did not choose it in main()).
$ConsoleRunReasonCodes = @{
    success              = @(0)
    failed_tests         = @(1)
    hash_output_error    = @(2)
    golden_mismatch      = @(3)
    selection_refused    = @(7, 8)
    exit_called          = $null
    unexpected_exception = $null
}

function Start-ConsoleRunReceipt {
    param([Parameter(Mandatory)][string]$Directory)
    $ErrorActionPreference = 'Stop'
    $folder = (New-Item -ItemType Directory -Force -Path $Directory).FullName
    $id = [guid]::NewGuid().ToString('N')
    $run = [pscustomobject]@{
        Id         = $id
        Path       = Join-Path $folder "console-run-$id.receipt.txt"
        ResultPath = Join-Path $folder "console-run-$id.result.json"
    }
    $env:MLVAPP_TEST_RUN_RECEIPT = $run.Path
    $env:MLVAPP_TEST_RUN_RECEIPT_ID = $run.Id
    # A program that does not start leaves $LASTEXITCODE as it was; an older 0 must not read as its result.
    $global:LASTEXITCODE = $null
    return $run
}

# The fields of the two lines, in the writer's order, with its limits (tests/common/run_receipt.cpp).
$ConsoleRunProgressFields = [ordered]@{ run = 'text:64'; pid = 'count'; entered = 'count'; phase = 'text:32'; test = 'name' }
$ConsoleRunTerminalFields = [ordered]@{
    run = 'text:64'; pid = 'count'; reason = 'text:32'; exitCode = 'code'; phase = 'text:32'; entered = 'count'; failed = 'count'
    skipped = 'count'; golden = 'text:16'; outputTaken = 'flag'; firstFailed = 'name'; detail = 'text:160'
}

# One line of the receipt as an object, or $null when the writer cannot have written it. Not a JSON parser: one of those takes a list, a
# field twice or a note, and the writer makes none of them. So each line has one spelling, and its length.
function Read-ConsoleRunLine {
    param([string]$Line, [string]$Schema, [System.Collections.Specialized.OrderedDictionary]$Fields)
    if ($Line.Length -ne $ConsoleRunReceiptMaxBytes / 2 - 1) { return $null }
    $pattern = '\A\{"schema":"' + [regex]::Escape($Schema) + '"'
    foreach ($name in $Fields.Keys) {
        $kind, $limit = $Fields[$name].Split(':')
        $pattern += ',"' + $name + '":' + $(switch ($kind) {
                'text' { '"(?<' + $name + '>(?:[\x20\x21\x23-\x5B\x5D-\x7E]|\\["\\]){0,' + $limit + '})"' }
                'name' { '"(?<' + $name + '>(?:[A-Za-z0-9_]+\.[A-Za-z0-9_]+)?)"' }
                'count' { '(?<' + $name + '>0|[1-9][0-9]{0,9})' }
                'code' { '(?<' + $name + '>null|0|-?[1-9][0-9]{0,9})' }
                'flag' { '(?<' + $name + '>true|false)' }
            })
    }
    $match = [regex]::Match($Line, $pattern + '\} *\z')
    if (-not $match.Success) { return $null }
    $record = @{}
    foreach ($name in $Fields.Keys) {
        $value = $match.Groups[$name].Value
        switch ($Fields[$name].Split(':')[0]) {
            'text' { $record[$name] = $value -replace '\\(.)', '$1' }
            'name' { if ($value.Length -gt 200) { return $null }; $record[$name] = $value }
            'count' { if ([long]$value -gt [int]::MaxValue) { return $null }; $record[$name] = [long]$value }
            'code' { $record[$name] = if ($value -ceq 'null') { $null } else { [long]$value } }
            'flag' { $record[$name] = $value -ceq 'true' }
        }
    }
    if ($record.pid -eq 0) { return $null }
    return $record
}

# What the receipt file alone says: State is absent, malformed, foreign, unfinished or finished. Progress and Terminal are the records
# of this run that are whole; a broken end does not take the progress line with it.
function Read-ConsoleRunReceipt {
    param([Parameter(Mandatory)]$Run)
    $read = [pscustomobject]@{ State = 'absent'; Progress = $null; Terminal = $null }
    if (-not (Test-Path -LiteralPath $Run.Path -PathType Leaf)) { return $read }
    $read.State = 'malformed'
    try {
        if ((Get-Item -LiteralPath $Run.Path -ErrorAction Stop).Length -gt $ConsoleRunReceiptMaxBytes) { return $read }
        $text = [Text.Encoding]::Latin1.GetString([IO.File]::ReadAllBytes($Run.Path))
    } catch { return $read }
    $end = $text.IndexOf("`n")
    if ($end -lt 0) { return $read }
    $progress = Read-ConsoleRunLine $text.Substring(0, $end) 'console-run-progress.v1' $ConsoleRunProgressFields
    if ($null -eq $progress) { return $read }
    if ($progress.run -cne $Run.Id) { $read.State = 'foreign'; return $read }
    $read.Progress = $progress
    $rest = $text.Substring($end + 1)
    # Nothing, or a line without its line feed: the process ended before its terminal record was whole.
    if (-not $rest.Contains("`n")) { $read.State = 'unfinished'; return $read }
    if ($rest.IndexOf("`n") -ne $rest.Length - 1) { return $read }
    $terminal = Read-ConsoleRunLine $rest.TrimEnd("`n") 'console-run-terminal.v1' $ConsoleRunTerminalFields
    if ($null -eq $terminal) { return $read }
    if ($terminal.run -cne $Run.Id) { $read.State = 'foreign'; return $read }
    $read.Terminal = $terminal
    $read.State = 'finished'
    return $read
}

# Whether the writer can have left this finished receipt in a --check-golden run that ended with this code.
function Test-ConsoleRunAgrees {
    param($Progress, $Terminal, [int]$NativeExit)
    $entered = $Terminal.entered
    if ($Terminal.pid -ne $Progress.pid -or $entered -ne $Progress.entered -or $Terminal.phase -cne $Progress.phase) { return $false }
    if ($Terminal.phase -cnotin 'startup', 'test', 'hash_output', 'golden', 'teardown') { return $false }
    if ($Terminal.golden -cnotin 'matched', 'not_reached') { return $false }
    if (-not ($ConsoleRunReasonCodes.Keys -ccontains $Terminal.reason)) { return $false }
    if ($Terminal.failed + $Terminal.skipped -gt $entered) { return $false }
    if (($Terminal.failed -gt 0) -ne ($Terminal.firstFailed -cne '') -or ($entered -gt 0) -ne ($Progress.test -cne '')) { return $false }
    if ($Terminal.phase -ceq 'startup' -and $entered -ne 0) { return $false }
    if ($Terminal.phase -cin 'test', 'hash_output', 'golden' -and $entered -eq 0) { return $false }
    if ($Terminal.golden -ceq 'matched' -and ($entered -eq 0 -or $Terminal.phase -cnotin 'golden', 'teardown')) { return $false }
    $codes = $ConsoleRunReasonCodes[$Terminal.reason]
    if ($null -eq $codes) { return $null -eq $Terminal.exitCode -and $NativeExit -ne 0 }
    # main() chose the code: it was on its way out.
    if ($Terminal.exitCode -ne $NativeExit -or $codes -notcontains $NativeExit -or $Terminal.phase -cne 'teardown') { return $false }
    # This is the step that checks the golden: a success that did not compare it, or skipped every test, is none.
    switch -CaseSensitive ($Terminal.reason) {
        'success' { return $entered -gt $Terminal.skipped -and $Terminal.failed -eq 0 -and $Terminal.golden -ceq 'matched' }
        'failed_tests' { return $Terminal.failed -gt 0 -and $Terminal.golden -ceq 'matched' }
        'selection_refused' { return $entered -eq 0 -and $Terminal.golden -ceq 'not_reached' }
        default { return $entered -gt 0 -and $Terminal.golden -ceq 'not_reached' } # the hash file and the golden end the run at once
    }
}

function Complete-ConsoleRunReceipt {
    param([Parameter(Mandatory)]$Run, [AllowNull()][Nullable[int]]$NativeExit)
    Remove-Item Env:MLVAPP_TEST_RUN_RECEIPT, Env:MLVAPP_TEST_RUN_RECEIPT_ID -ErrorAction SilentlyContinue
    $launched = $null -ne $NativeExit
    $receipt = Read-ConsoleRunReceipt -Run $Run
    # Only whole records of this run are quoted.
    $progress = $receipt.Progress
    $terminal = $receipt.Terminal
    $verdict = if (-not $launched) { 'launch_failed' }
    elseif ($receipt.State -eq 'absent') { 'receipt_absent' }
    elseif ($receipt.State -eq 'malformed') { 'receipt_malformed' }
    elseif ($receipt.State -eq 'foreign') { 'receipt_of_another_run' }
    elseif ($receipt.State -eq 'unfinished') { 'completion_missing' }
    elseif (-not (Test-ConsoleRunAgrees $progress $terminal $NativeExit)) { 'receipt_inconsistent' }
    elseif ($NativeExit -eq 0) { 'controlled_success' }
    else { 'controlled_failure' }

    $stepExit = if (-not $launched) { 71 } elseif ($verdict -eq 'controlled_success') { 0 } elseif ($NativeExit -ne 0) { [int]$NativeExit } else { 70 }
    $result = [ordered]@{
        schema        = 'console-run-result.v1'
        run           = $Run.Id
        verdict       = $verdict
        launched      = $launched
        nativeExit    = $NativeExit
        nativeExitHex = $(if ($launched) { '0x{0:X8}' -f [int]$NativeExit } else { $null })
        stepExit      = $stepExit
        reason        = $(if ($null -ne $terminal) { $terminal.reason } else { 'not_recorded' })
        phase         = $(if ($null -ne $progress) { $progress.phase } else { 'not_recorded' })
        entered       = $(if ($null -ne $progress) { $progress.entered } else { $null })
        lastEntered   = $(if ($null -ne $progress) { $progress.test } else { $null })
        failed        = $(if ($null -ne $terminal) { $terminal.failed } else { $null })
        skipped       = $(if ($null -ne $terminal) { $terminal.skipped } else { $null })
        firstFailed   = $(if ($null -ne $terminal) { $terminal.firstFailed } else { $null })
        golden        = $(if ($null -ne $terminal) { $terminal.golden } else { 'not_recorded' })
        outputTaken   = $(if ($null -ne $terminal) { $terminal.outputTaken } else { $null })
        detail        = $(if ($null -ne $terminal) { $terminal.detail } else { $null })
        cause         = $(if ($verdict -like 'controlled_*') { 'see reason' } else { 'not observed' })
    }
    $line = 'CONSOLE-RUN ' + (($result.GetEnumerator() | Select-Object -Skip 2 | ForEach-Object {
                '{0}={1}' -f $_.Key, $(if ([string]$_.Value -eq '') { '-' } else { $_.Value }) }) -join ' ')
    Write-Host $line
    try {
        [IO.File]::WriteAllText($Run.ResultPath, ($result | ConvertTo-Json -Compress) + "`n")
    } catch {
        # The line above is the record then; the verdict does not depend on this file.
        Write-Host "The result file of the run was not written: $($_.Exception.Message)"
    }
    return $stepExit
}
