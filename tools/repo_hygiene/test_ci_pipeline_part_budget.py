"""Pins the part budget of `Windows Product Oracles part N/5` (CI-FLAKE-PRODUCT-ORACLES-PART1-CHECK-GOLDEN-CAP-1,
PRODUCT-ORACLES-PART-TIMEOUT-HEADROOM-1: 3 parts became 5, and the budget keeps 25 % headroom at the
measured worst runner).

Part 1/3 was cancelled at the 60-minute job cap inside `Run pipeline_tests --check-golden (bounded
shards)` three times in 48 hours (#915, #924, the #925 merge_group). No shard hung: every shard was
bounded at 240 s and the part was still finishing shards two minutes before the cap. Part 1 simply
carried more than the others: its seed for the other work it owns (a console_tests build and
--check-golden, about 1,000 s) was 200 s, and the flat 30 s / 17 s shard weights hid that the
LookAssist fixture renders take 60-90 s each. The assignment now uses measured weights
(`tools/testing/pipeline_test_weights.json`), and this test prices every part with them.
"""

from __future__ import annotations

import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import tempfile
import unicodedata
import unittest
from collections.abc import Callable, Iterator
from fractions import Fraction
from pathlib import Path

from tools.repo_hygiene import ci_pipeline_part_plan as plan

# What one part may weigh: its seed plus its shards, from the table, in seconds.
#
# PRODUCT-ORACLES-PART-TIMEOUT-HEADROOM-1: the budget is derived from measured hosted wall time,
# not picked. Over the 14 newest green merge_group tests.yml runs (47368969657 back to 46833990684,
# 2026-12-02..04, 42 part jobs at 3 parts) the slowest part job ran 58.7 min (3,522 s) against a
# table price of 2,070 s: MEASURED_WORST_RATIO 1.70. The slowness was the runner, not a shard: the
# same 61 part-3 shards took 1,071 s in one run and 3,051 s in another, every shard slower by about
# the same factor. So the table price times that ratio must stay at or under 75 % of the job cap
# (HEADROOM_FRACTION, at least 25 % headroom): 1,560 s x 1.70 = 2,652 s <= 2,700 s. At 3 parts the
# plan prices 2,091 s and at 4 parts 1,663 s, both over; 5 parts price about 1,407 s. Raising this
# number is a decision to accept less headroom against runner variance, not a way to make a red
# test green: add a part or move work instead. Re-measure (the command is in the comment above the
# part job's `timeout-minutes` in tests.yml) before changing MEASURED_WORST_RATIO.
PART_BUDGET_SECONDS = 1560
JOB_CAP_SECONDS = 3600
MEASURED_WORST_RATIO = 1.70
HEADROOM_FRACTION = 0.75
MIN_SLACK_FACTOR = MEASURED_WORST_RATIO / HEADROOM_FRACTION


def parts_over_budget(load_millis: list[int]) -> list[int]:
    """1-based numbers of the parts whose table price (seed + shards) exceeds PART_BUDGET_SECONDS.

    The budget is not a parameter (adversary A7): a caller cannot price against another number. A load
    that is not a whole number of milliseconds (NaN compares false with everything) is refused. The loads
    are read once into a list first (adversary pass 3 A4: validation consumed an iterator); only a list,
    a tuple or an iterator of loads is read (pass 4 A8: a mapping would be read as its keys).
    """
    if not isinstance(load_millis, (list, tuple, Iterator)):
        raise ValueError(f"part loads must be a list, a tuple or an iterator of loads: {load_millis!r}")
    load_millis = list(load_millis)
    if not all(plan._is_whole(millis) for millis in load_millis):
        raise ValueError(f"part loads must be whole milliseconds: {load_millis!r}")
    # int.__int__ is the base slot, called unbound: it returns the stored value as a plain int and no
    # subclass hook runs. A comparison on the subclass would call its own __gt__ (pass 5 A4), and int()
    # calls its own __int__ (sol r1b B2: an __int__ returning 0 priced 1,560,001 ms as under budget).
    stored = [int.__int__(millis) for millis in load_millis]
    return [part for part, millis in enumerate(stored, start=1) if millis > PART_BUDGET_SECONDS * 1000]


def _read_workflow() -> str:
    return plan.WORKFLOW_PATH.read_text(encoding="utf-8").replace("\r\n", "\n")


def _workflow_job(workflow: str, job_id: str) -> str:
    start = workflow.index(f"\n  {job_id}:\n")
    following = re.search(r"\n  [A-Za-z0-9_-]+:\n", workflow[start + 1 :])
    return workflow[start : start + 1 + following.start()] if following else workflow[start:]


# The WHOLE step: its header keys (`- name:`, `if:`, `run: |`) and every line of its run block, through
# the part-2 golden and stress legs to the expected-failure check, comment and blank lines dropped and
# indentation stripped. Header and tail are pinned because an `if:` false on pull_request, or a second
# loop over `$shards` after the pinned one, changes the work a part does as surely as a weight does
# (adversary r2 pass 5 A1, A2). The `$goldenKeyToProducer` rows are data, compared by shape.
# The mirror in ci_pipeline_part_plan.py repeats the discovery, the windows and the assignment
# below; a changed or added line anywhere in this body (a scaled weight, another tie-break, a second
# `$myShards`, a `$script:` or `Set-Variable` spelling of a pinned variable, a new `$testsPerShard`)
# would make the budget describe a plan CI no longer runs. Pinning the whole body, rather than named
# lines or counts of named assignments, is what closes that whole class (adversary r1 passes 1-3 each
# found one more spelling of it). Any edit here must be made in ci_pipeline_part_plan.py too.
#
# Two lines are compared by shape, not text, because a card legitimately changes them:
# `$soloPattern = '<regex>'` (a card that adds a solo class edits the regex) and
# `$testsPerShard = <n>` (another test pins n to 12). Each must still occur exactly once, so the
# placeholder appears exactly once in the tuple.
SOLO_PLACEHOLDER = "$soloPattern = '<regex>'"
TESTS_PER_SHARD_PLACEHOLDER = "$testsPerShard = <n>"
GOLDEN_ENTRY_PLACEHOLDER = "'<golden key>' = '<producer test>'"
EXPECTED_STEP_BODY: tuple[str, ...] = (
    "- name: Run pipeline_tests --check-golden (bounded shards)",
    "if: needs.protected-check-route.outputs.product == 'true'",
    "run: |",
    "$env:PATH = \"$env:QT_ROOT_DIR\\bin;$env:MINGW_ROOT\\bin;$env:PATH\"",
    "$env:MLVAPP_CRASH_FORENSICS_AUTOINSTALL = \"1\"",
    "$env:MLVAPP_CRASH_FORENSICS_LOG_DIR = Join-Path $env:RUNNER_TEMP \"pipeline-crash-forensics\"",
    "New-Item -ItemType Directory -Force $env:MLVAPP_CRASH_FORENSICS_LOG_DIR | Out-Null",
    "$suiteOutput = Join-Path $env:RUNNER_TEMP \"pipeline-tests-output.txt\"",
    "New-Item -ItemType File -Force $suiteOutput | Out-Null",
    # CI-FLAKE-PIPELINE-SHARD-EXACT94-BUDGET-1 r13 (sol r12 blocker 1): names are compared by exact case, as the executable compares them.
    "$testNames = @([Linq.Enumerable]::Distinct([string[]]@(",
    "foreach ($file in Get-ChildItem tests\\pipeline -Filter *.cpp) {",
    "$text = Get-Content -LiteralPath $file.FullName -Raw",
    "foreach ($match in [regex]::Matches($text, 'TEST(?:_[FP])?\\(\\s*([A-Za-z0-9_]+)\\s*,\\s*([A-Za-z0-9_]+)')) {",
    "\"{0}.{1}\" -f $match.Groups[1].Value.Trim(), $match.Groups[2].Value.Trim()",
    "}",
    "}",
    # r19 (sol r18 blockers 1 and 2): the sort names its culture, and names that differ only by case are refused.
    ")) | Sort-Object -CaseSensitive -Culture en-US)",
    "if ($testNames.Count -eq 0) { throw \"pipeline test registry discovery returned no tests\" }",
    "$seenNames = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::OrdinalIgnoreCase)",
    "foreach ($testName in $testNames) {",
    "if (-not $seenNames.TryAdd($testName, $testName)) { throw \"pipeline test names differ only by letter case: $($seenNames[$testName]) and $testName\" }",
    "}",
    TESTS_PER_SHARD_PLACEHOLDER,
    SOLO_PLACEHOLDER,
    "$shards = @()",
    "for ($offset = 0; $offset -lt $testNames.Count; $offset += $testsPerShard) {",
    "$end = [Math]::Min($offset + $testsPerShard, $testNames.Count)",
    "$window = @($testNames[$offset..($end - 1)])",
    "$windowIndex = [int]($offset / $testsPerShard)",
    "$shared = @($window | Where-Object { $_ -cnotmatch $soloPattern })",
    "if ($shared.Count -gt 0) {",
    "$shards += @{ Name = (\"exact-{0:D2}\" -f $windowIndex); Filter = ($shared -join ':'); Index = $shards.Count }",
    "}",
    "$solo = @($window | Where-Object { $_ -cmatch $soloPattern })",
    "for ($i = 0; $i -lt $solo.Count; $i++) {",
    "$shards += @{ Name = (\"exact-{0:D2}-solo{1}\" -f $windowIndex, ($i + 1)); Filter = $solo[$i]; Index = $shards.Count }",
    "}",
    "}",
    "$shardedNames = @($shards | ForEach-Object { $_.Filter -split ':' })",
    "$sharded = [Collections.Generic.HashSet[string]]::new([string[]]$shardedNames)",
    "if ($shardedNames.Count -ne $testNames.Count -or $sharded.Count -ne $testNames.Count -or -not $sharded.SetEquals([string[]]$testNames)) {",
    "throw \"pipeline shards do not cover each test exactly once (tests=$($testNames.Count) sharded=$($shardedNames.Count))\"",
    "}",
    "Write-Output (\"pipeline shard plan: tests={0} shards={1}\" -f $testNames.Count, $shards.Count)",
    "$partCount = 8",
    *(line.strip() for where, line in plan.OTHER_PART_REFERENCE_LINES if where == "pipeline"),
    "$part = [int]$partText",
    "$weightTable = Get-Content -LiteralPath 'tools\\testing\\pipeline_test_weights.json' -Raw | ConvertFrom-Json -AsHashtable",
    "if ($weightTable.schema -ne 1 -or $weightTable.unit -ne 'milliseconds') { throw \"pipeline test weights have an unexpected schema or unit\" }",
    "if ($weightTable.partSeedMillis -isnot [array] -or @($weightTable.partSeedMillis | Where-Object { ($_ -isnot [long] -and $_ -isnot [int]) -or $_ -lt 0 -or $_ -gt "
    f"{plan.MAX_MILLIS} }}).Count -ne 0) {{ throw \"pipeline part seeds must be a list of whole milliseconds from 0 to {plan.MAX_MILLIS}\" }}",
    "if ($weightTable.testMillis -isnot [System.Collections.IDictionary] -or @(@(,$weightTable.defaultTestMillis) + @($weightTable.testMillis.get_Values()) | Where-Object { ($_ -isnot [long] -and $_ -isnot [int]) -or $_ -lt 0 -or $_ -gt "
    f"{plan.MAX_MILLIS} }}).Count -ne 0) {{ throw \"pipeline test weights must be whole milliseconds from 0 to {plan.MAX_MILLIS}\" }}",
    "$partLoad = @($weightTable.partSeedMillis | ForEach-Object { [long]$_ })",
    "if ($partLoad.Count -lt 1 -or $partLoad.Count -gt $partCount) { throw \"pipeline part seeds must have one entry per part, or fewer to extend with the last (seeds=$($partLoad.Count) parts=$partCount)\" }",
    "if ($partLoad.Count -lt $partCount) { Write-Output (\"pipeline part seeds padded seeds={0} parts={1}\" -f $partLoad.Count, $partCount) }",
    "while ($partLoad.Count -lt $partCount) { $partLoad += $partLoad[-1] }",
    "$defaultTestMillis = [long]$weightTable.defaultTestMillis",
    "foreach ($planned in $shards) {",
    "$weight = [long]0",
    "foreach ($plannedTest in ($planned.Filter -split ':')) {",
    "$weight += $(if ($weightTable.testMillis.ContainsKey($plannedTest)) { [long]$weightTable.testMillis[$plannedTest] } else { $defaultTestMillis })",
    "}",
    "$planned.Weight = $weight",
    "}",
    "$partOf = @{}",
    "$planOrder = @($shards | Sort-Object @{ Expression = { $_.Weight }; Descending = $true }, @{ Expression = { $_.Index }; Descending = $false })",
    "foreach ($planned in $planOrder) {",
    "$target = 0",
    "for ($candidate = 1; $candidate -lt $partCount; $candidate++) {",
    "if ($partLoad[$candidate] -lt $partLoad[$target]) { $target = $candidate }",
    "}",
    "$partOf[$planned.Name] = $target + 1",
    "$partLoad[$target] += $planned.Weight",
    "}",
    "$partShardCounts = @(1..$partCount | ForEach-Object { $number = $_; @($shards | Where-Object { $partOf[$_.Name] -eq $number }).Count })",
    "if ($partOf.Count -ne $shards.Count -or",
    "(($partShardCounts | Measure-Object -Sum).Sum) -ne $shards.Count -or",
    "@($partShardCounts | Where-Object { $_ -eq 0 }).Count -ne 0) {",
    "throw \"pipeline parts do not cover each shard exactly once (shards=$($shards.Count) parts=$($partShardCounts -join ','))\"",
    "}",
    "$myShards = @($shards | Where-Object { $partOf[$_.Name] -eq $part })",
    "$myTestNames = @($myShards | ForEach-Object { $_.Filter -split ':' })",
    "Write-Output (\"PIPELINE-PART-PLAN part={0}/{1} shards={2}/{3} tests={4}/{5} estimatedSeconds={6}\" -f $part, $partCount, $myShards.Count, $shards.Count, $myTestNames.Count, $testNames.Count, ($partLoad[$part - 1] / 1000))",
    "Write-Output (\"PIPELINE-PART-SHARDS part={0} {1}\" -f $part, (($myShards | ForEach-Object { $_.Name }) -join ','))",
    "Write-Output (\"PIPELINE-PART-TESTS part={0} {1}\" -f $part, ($myTestNames -join ','))",
    "function Invoke-BoundedPipelineShard {",
    "param(",
    "[string]$Name,",
    "[string[]]$Arguments,",
    "[string]$OutputPath,",
    "[int]$WaitMilliseconds = 240000",
    ")",
    "$psi = [System.Diagnostics.ProcessStartInfo]::new()",
    "$psi.FileName = (Resolve-Path \"tests\\build-ci-pipeline\\release\\pipeline_tests.exe\").Path",
    "$psi.WorkingDirectory = $env:GITHUB_WORKSPACE",
    "$psi.UseShellExecute = $false",
    "$psi.RedirectStandardOutput = $true",
    "$psi.RedirectStandardError = $true",
    "foreach ($argument in $Arguments) {",
    "[void]$psi.ArgumentList.Add($argument)",
    "}",
    "$process = [System.Diagnostics.Process]::new()",
    "$process.StartInfo = $psi",
    "if (-not $process.Start()) { throw \"failed to start pipeline shard $Name\" }",
    "$stdoutTask = $process.StandardOutput.ReadToEndAsync()",
    "$stderrTask = $process.StandardError.ReadToEndAsync()",
    "$timedOut = -not $process.WaitForExit($WaitMilliseconds)",
    "if ($timedOut) {",
    "try { $process.Kill($true) } catch { }",
    "}",
    "$process.WaitForExit()",
    "$stdout = $stdoutTask.GetAwaiter().GetResult()",
    "$stderr = $stderrTask.GetAwaiter().GetResult()",
    "$combined = $stdout + $stderr",
    "Set-Content -Path $OutputPath -Value $combined -Encoding utf8",
    "return [pscustomobject]@{",
    "ExitCode = if ($timedOut) { 124 } else { $process.ExitCode }",
    "Output = $combined",
    "TimedOut = $timedOut",
    "}",
    "}",
    "foreach ($shard in $myShards) {",
    "$shardOutput = Join-Path $env:RUNNER_TEMP (\"pipeline-tests-{0}.txt\" -f $shard.Name)",
    "Add-Content -Path $suiteOutput -Value (\"===== SHARD {0} FILTER {1} =====\" -f $shard.Name, $shard.Filter)",
    "$shardResult = Invoke-BoundedPipelineShard -Name $shard.Name -Arguments @(\"--gtest_filter=$($shard.Filter)\") -OutputPath $shardOutput",
    "Add-Content -Path $suiteOutput -Value (\"===== SHARD {0} FILTER {1} EXIT {2} =====\" -f $shard.Name, $shard.Filter, $shardResult.ExitCode)",
    "Add-Content -Path $suiteOutput -Value $shardResult.Output",
    "Write-Output (\"===== SHARD {0} FILTER {1} EXIT {2} =====\" -f $shard.Name, $shard.Filter, $shardResult.ExitCode)",
    "Write-Output $shardResult.Output",
    "$shardExit = $shardResult.ExitCode",
    "if ($shardResult.TimedOut) {",
    "throw \"pipeline_tests shard $($shard.Name) exceeded 240 seconds (exit 124; output retained)\"",
    "}",
    "if ($shardExit -notin @(0, 1)) {",
    "throw \"pipeline_tests shard $($shard.Name) failed outside the expected-failure contract (exit $shardExit)\"",
    "}",
    "}",
    "if ($part -eq 2) {",
    "$goldenKeyToProducer = [ordered]@{",
    GOLDEN_ENTRY_PLACEHOLDER,
    "}",
    "$goldenPath = (Resolve-Path 'tests\\fixtures\\golden\\pipeline_hashes.json').Path",
    "$goldenExpected = Get-Content -LiteralPath $goldenPath -Raw | ConvertFrom-Json -AsHashtable",
    "$expectedGoldenKeys = @($goldenExpected.Keys | Sort-Object)",
    "$mappedGoldenKeys = @($goldenKeyToProducer.Keys | Sort-Object)",
    "$mappingDelta = @(Compare-Object -ReferenceObject $expectedGoldenKeys -DifferenceObject $mappedGoldenKeys)",
    "if ($mappingDelta.Count -ne 0) {",
    "throw \"golden key-to-producer coverage mismatch: $($mappingDelta | Out-String)\"",
    "}",
    "$goldenProducerTests = @($goldenKeyToProducer.Values | Sort-Object -Unique)",
    "if ($goldenProducerTests.Count -ne 7) {",
    "throw \"golden producer count changed: expected 7, actual $($goldenProducerTests.Count)\"",
    "}",
    "$goldenProducerFilter = $goldenProducerTests -join ':'",
    "$goldenOutput = Join-Path $env:RUNNER_TEMP 'pipeline-tests-golden-producers.txt'",
    "$goldenActualOutput = Join-Path $env:RUNNER_TEMP 'pipeline-golden-actual.json'",
    "$goldenResult = Invoke-BoundedPipelineShard -Name 'golden-producers' -Arguments @(",
    "'--check-golden',",
    "'--hash-output', $goldenActualOutput,",
    "\"--gtest_filter=$goldenProducerFilter\"",
    ") -OutputPath $goldenOutput",
    "Add-Content -Path $suiteOutput -Value (\"===== GOLDEN PRODUCERS FILTER {0} EXIT {1} =====\" -f $goldenProducerFilter, $goldenResult.ExitCode)",
    "Add-Content -Path $suiteOutput -Value $goldenResult.Output",
    "Write-Output (\"===== GOLDEN PRODUCERS FILTER {0} EXIT {1} =====\" -f $goldenProducerFilter, $goldenResult.ExitCode)",
    "Write-Output $goldenResult.Output",
    "if ($goldenResult.TimedOut) {",
    "throw 'pipeline golden producer job exceeded 240 seconds (exit 124; output retained)'",
    "}",
    "switch ($goldenResult.ExitCode) {",
    "0 { }",
    "2 { throw 'pipeline golden producer job could not write its actual-key artifact (exit 2)' }",
    "3 { throw 'pipeline golden producer job found a missing key, mismatch, or unexpected key (exit 3)' }",
    "5 { throw 'pipeline golden producer job refused a dirty or unverifiable oracle (exit 5)' }",
    "default { throw \"pipeline golden producer job failed outside the golden contract (exit $($goldenResult.ExitCode))\" }",
    "}",
    "$stressFilter = 'ProcessingFilters.AggressiveX*'",
    "$stressBatchCount = 4",
    "$stressBatchSize = 6",
    "$stressPlannedAttempts = $stressBatchCount * $stressBatchSize",
    "$stressAchievedAttempts = 0",
    "$powerDisclosure = 'STRESS-PREREG targetPower=95% historicalContendedRate=2/72 historicalLoad=24-way derivedN=107 cp95Lower=0.0033819 lowerBoundN=885 ciLoad=6-way ciN=24 pointPower=49.1% lowerBoundPower=7.8% dependence=within-batch-correlated'",
    "Add-Content -Path $suiteOutput -Value $powerDisclosure",
    "Write-Output $powerDisclosure",
    "for ($batch = 1; $batch -le $stressBatchCount; $batch++) {",
    "$stressProcesses = @()",
    "for ($run = 1; $run -le $stressBatchSize; $run++) {",
    "$attempt = (($batch - 1) * $stressBatchSize) + $run",
    "$name = \"stress-b{0:D2}-r{1:D2}-a{2:D3}\" -f $batch, $run, $attempt",
    "$psi = [System.Diagnostics.ProcessStartInfo]::new()",
    "$psi.FileName = (Resolve-Path \"tests\\build-ci-pipeline\\release\\pipeline_tests.exe\").Path",
    "$psi.WorkingDirectory = $env:GITHUB_WORKSPACE",
    "$psi.UseShellExecute = $false",
    "$psi.RedirectStandardOutput = $true",
    "$psi.RedirectStandardError = $true",
    "[void]$psi.ArgumentList.Add(\"--gtest_filter=$stressFilter\")",
    "$process = [System.Diagnostics.Process]::new()",
    "$process.StartInfo = $psi",
    "if (-not $process.Start()) { throw \"failed to start stress repetition $name\" }",
    "$stressProcesses += [pscustomobject]@{",
    "Name = $name",
    "Process = $process",
    "Stdout = $process.StandardOutput.ReadToEndAsync()",
    "Stderr = $process.StandardError.ReadToEndAsync()",
    "}",
    "}",
    "$batchFailures = @()",
    "foreach ($stress in $stressProcesses) {",
    "$timedOut = -not $stress.Process.WaitForExit(240000)",
    "if ($timedOut) {",
    "try { $stress.Process.Kill($true) } catch { }",
    "}",
    "$stress.Process.WaitForExit()",
    "$stressOutput = $stress.Stdout.GetAwaiter().GetResult() + $stress.Stderr.GetAwaiter().GetResult()",
    "$stressExit = if ($timedOut) { 124 } else { $stress.Process.ExitCode }",
    "$stressOutputPath = Join-Path $env:RUNNER_TEMP (\"pipeline-tests-{0}.txt\" -f $stress.Name)",
    "Set-Content -Path $stressOutputPath -Value $stressOutput -Encoding utf8",
    "Add-Content -Path $suiteOutput -Value (\"===== STRESS {0} FILTER {1} EXIT {2} =====\" -f $stress.Name, $stressFilter, $stressExit)",
    "Add-Content -Path $suiteOutput -Value $stressOutput",
    "Write-Output (\"===== STRESS {0} FILTER {1} EXIT {2} =====\" -f $stress.Name, $stressFilter, $stressExit)",
    "Write-Output $stressOutput",
    "$stressAchievedAttempts++",
    "if ($stressExit -ne 0) {",
    "$batchFailures += \"$($stress.Name):$stressExit\"",
    "}",
    "}",
    "if ($batchFailures.Count -ne 0) {",
    "$abort = \"STRESS-ABORT achieved=$stressAchievedAttempts planned=$stressPlannedAttempts failures=$($batchFailures -join ',')\"",
    "Add-Content -Path $suiteOutput -Value $abort",
    "throw $abort",
    "}",
    "}",
    "$stressComplete = \"STRESS-COMPLETE achieved=$stressAchievedAttempts planned=$stressPlannedAttempts failures=0\"",
    "Add-Content -Path $suiteOutput -Value $stressComplete",
    "Write-Output $stressComplete",
    "}",
    "& tools\\testing\\check-expected-failures.ps1 -SuiteOutput $suiteOutput",
    "if ($LASTEXITCODE -ne 0) {",
    "exit $LASTEXITCODE",
    "}",
)

STEP_NAME = "Run pipeline_tests --check-golden (bounded shards)"
# The one free-text line may hold only characters that PowerShell's lexer and `-match` (.NET regex)
# read exactly as the mirror's Python `re` does. Letters, digits, `_`, `|`, `^`, `$`, `(`, `)` and an
# escaped dot (`\.`) are enough to name solo classes and tests. Anything else is refused, not
# policed one spelling at a time (adversary r2 pass 4): PowerShell reads U+2018..U+201B as single
# quotes, so `'..’; $testsPerShard *= 20; ..‘..'` hid a second statement (A1); it decodes `''` to
# `'` while Python kept both (A2); and `(?`, `\d`, `\w`, `\p{..}`, `[..]`, `{n}`, `*`, `+`, `?` and
# non-ASCII letters mean different things in the two engines. A card that really needs more
# widens this set and the mirror together.
_SOLO_SHAPE = re.compile(r"\$soloPattern = '((?:[A-Za-z0-9_|^$()]|\\\.)*)'")
_TESTS_PER_SHARD_SHAPE = re.compile(r"\$testsPerShard = [0-9]+")
# `$goldenKeyToProducer` rows (part 2): data, compared by shape and collapsed to one placeholder, so a
# new golden key does not need an edit here. The workflow compares the keys with pipeline_hashes.json
# itself and pins the producer count on its own (pinned) line.
_GOLDEN_ENTRY_SHAPE = re.compile(r"'[a-z0-9_.]+' = '[A-Za-z0-9_.]+'")


def _ps_lines(text: str) -> list[str]:
    """Split the way PowerShell does: on LF only, one trailing CR dropped per line (adversary r2 pass 6 A1).

    `str.splitlines()` also breaks on U+2028, U+2029, U+0085, \\v, \\f and \\x1c-\\x1e, which
    PowerShell reads as ordinary characters: `# comment<U+2028>$myShards = ...` is one comment line
    there and two lines here, so the guard saw an assignment that never runs.
    """
    return [line[:-1] if line.endswith("\r") else line for line in text.split("\n")]


def _unsafe_char(char: str) -> bool:
    """A character the step may not hold: any control (Cc) or line/paragraph separator (Zl, Zp) but a tab."""
    return char != "\t" and unicodedata.category(char) in ("Cc", "Zl", "Zp")


def _is_dropped(text: str) -> bool:
    """A blank line, or a line comment: `#` alone, or `#` and a space. Nothing else is skipped.

    `#requires -PSEdition Desktop` starts with `#` but is a directive that stops the script under
    pwsh Core (adversary r2 pass 6 A2), and `<#` opens a block comment that can hide whole lines; both
    stay in the body, where they differ from the pinned text.
    """
    return not text or text == "#" or text.startswith("# ")


def _step_span(lines: list[str]) -> tuple[int, int, int]:
    """Index of the step's `- name:` line, of its `run: |` line and of its last line (ValueError if it moved).

    The whole step is pinned, not only the planning prefix and the shard loop (adversary r2 pass 5):
    its header keys (`if:` decides whether any shard runs on pull_request, push and merge_group) and
    everything after the loop (a second loop over `$shards`, an early `exit`) change the work a part
    does as surely as a changed weight.
    """
    named = [i for i, line in enumerate(lines) if line.strip() == f"- name: {STEP_NAME}"]
    if len(named) != 1:
        raise ValueError(f"step {STEP_NAME!r} must appear exactly once in the job (found {len(named)})")
    step_end = next((i for i in range(named[0] + 1, len(lines)) if lines[i].startswith("      - name:")), len(lines))
    run = next((i for i in range(named[0] + 1, step_end) if lines[i].strip() == "run: |"), None)
    if run is None:
        raise ValueError("the pipeline step lost its `run: |` block")
    return named[0], run, step_end - 1


def _step_body(part_job: str) -> tuple[str, ...]:
    lines = _ps_lines(part_job)
    try:
        first, _run, last = _step_span(lines)
    except ValueError as error:
        return (f"MISSING: {error}",)
    body: list[str] = []
    for line in lines[first : last + 1]:
        unsafe = sorted({f"U+{ord(char):04X}" for char in line if _unsafe_char(char)})
        if unsafe:
            return (f"REFUSED: control or line-separator character {unsafe} in the step",)
        text = line.strip(" \t")  # str.strip() would also eat U+0085, U+2028 and the other Unicode spaces
        if _is_dropped(text):
            continue
        if _SOLO_SHAPE.fullmatch(text):
            text = SOLO_PLACEHOLDER
        elif _TESTS_PER_SHARD_SHAPE.fullmatch(text):
            text = TESTS_PER_SHARD_PLACEHOLDER
        elif _GOLDEN_ENTRY_SHAPE.fullmatch(text):
            if body and body[-1] == GOLDEN_ENTRY_PLACEHOLDER:
                continue  # the map may gain or lose entries; the workflow checks it against the golden file
            text = GOLDEN_ENTRY_PLACEHOLDER
        body.append(text)
    return tuple(body)


def _guard_flags(part_job: str) -> bool:
    """True when the guard would refuse this job text."""
    return _step_body(part_job) != EXPECTED_STEP_BODY


def _step_code_lines(part_job: str) -> list[str]:
    lines = _ps_lines(part_job)
    first, _run, last = _step_span(lines)
    return [line.strip(" \t") for line in lines[first : last + 1]]


def _solo_pattern(part_job: str) -> str:
    """The regex the mirror uses: read from the one line the body pin lets through by shape."""
    found = [m.group(1) for m in map(_SOLO_SHAPE.fullmatch, _step_code_lines(part_job)) if m]
    assert len(found) == 1, "the pipeline step must set $soloPattern exactly once, from the allowed characters"
    _solo_spellings(found[0])  # r19 (sol r18 hardening): too deep a pattern is refused with its reason, before re.compile overflows
    return found[0]


def _tests_per_shard(part_job: str) -> int:
    found = [line for line in _step_code_lines(part_job) if line.startswith("$testsPerShard = ")]
    assert len(found) == 1 and _TESTS_PER_SHARD_SHAPE.fullmatch(found[0]), "the pipeline step must set $testsPerShard exactly once"
    return int(found[0].rsplit(" ", 1)[1])


class PipelinePartBudgetTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = _read_workflow()
        cls.part_job = _workflow_job(cls.workflow, "windows-product-oracles-part")
        cls.weights = plan.load_weights()
        cls.part_count = int(re.findall(r"(?m)^\s*\$partCount = (\d+)$", cls.part_job)[0])
        cls.test_names = plan.discover_test_names()
        cls.shards = plan.build_shards(
            cls.test_names, _tests_per_shard(cls.part_job), _solo_pattern(cls.part_job)
        )
        cls.part_of, cls.load = plan.assign_parts(cls.shards, cls.weights, cls.part_count)

    def test_every_part_stays_inside_the_budget(self) -> None:
        self.assertEqual(
            parts_over_budget(self.load),
            [],
            f"parts {parts_over_budget(self.load)} of {self.part_count} are priced over the budget of "
            f"{PART_BUDGET_SECONDS} s (seed + measured shards); all parts: "
            f"{[round(m / 1000) for m in self.load]}. Add a part or move work, do not widen the job timeout",
        )

    def test_the_budget_leaves_the_job_cap_real_slack(self) -> None:
        timeout = re.search(r"(?m)^    timeout-minutes: (\d+)$", self.part_job)
        self.assertIsNotNone(timeout)
        self.assertEqual(int(timeout.group(1)) * 60, JOB_CAP_SECONDS)
        # The slowest measured runner, applied to a part priced at the budget, still leaves 25 %.
        self.assertLessEqual(PART_BUDGET_SECONDS * MEASURED_WORST_RATIO, HEADROOM_FRACTION * JOB_CAP_SECONDS)
        self.assertGreaterEqual(JOB_CAP_SECONDS / PART_BUDGET_SECONDS, MIN_SLACK_FACTOR)

    def test_an_overweight_part_table_is_refused(self) -> None:
        # The shape this card replaced: 3 parts each priced at about 2,091 s (the measured worst
        # runner, x1.70, took that to 59 min of a 60 min cap). Synthetic, so a refit of the live
        # table cannot turn this test red (adversary A2): fifteen 418 s shards on 3 unseeded parts.
        shards = [plan.Shard(f"s{i}", (f"S.T{i}",), i) for i in range(15)]
        three = {"partSeedMillis": [0, 0, 0], "defaultTestMillis": 1, "testMillis": {f"S.T{i}": 418_000 for i in range(15)}}
        _part_of, three_load = plan.assign_parts(shards, three, 3)
        self.assertEqual(three_load, [2_090_000] * 3)
        self.assertEqual(parts_over_budget(three_load), [1, 2, 3])
        # The same work on 5 parts (1,254 s each) is inside the budget: the remedy this card applied.
        five = dict(three, partSeedMillis=[0] * 5)
        self.assertEqual(parts_over_budget(plan.assign_parts(shards, five, 5)[1]), [])
        # One shard heavier than the budget is caught on its part alone, whatever the other parts carry.
        shards = [plan.Shard("heavy", ("H.Heavy",), 0), plan.Shard("a", ("A.A",), 1), plan.Shard("b", ("B.B",), 2)]
        table = {
            "partSeedMillis": [0] * self.part_count,
            "defaultTestMillis": 1000,
            "testMillis": {"H.Heavy": (PART_BUDGET_SECONDS + 1) * 1000, "A.A": 60_000, "B.B": 60_000},
        }
        heavy_part_of, heavy_load = plan.assign_parts(shards, table, self.part_count)
        self.assertEqual(parts_over_budget(heavy_load), [heavy_part_of["heavy"]])
        # A part exactly at the budget passes; one millisecond over does not.
        self.assertEqual(parts_over_budget([PART_BUDGET_SECONDS * 1000, PART_BUDGET_SECONDS * 1000 + 1]), [2])
        for bad in ([float("nan")], [1.5], [True]):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                parts_over_budget(bad)

    def test_a_table_without_its_maps_is_refused_at_load(self) -> None:
        # adversary pass 2 A9: a missing testMillis loaded, then raised KeyError at the first price.
        for text in (
            '{"schema": 1, "unit": "milliseconds", "partSeedMillis": [1, 2, 3, 4, 5], "defaultTestMillis": 717}',
            '{"schema": 1, "unit": "milliseconds", "partSeedMillis": [1, 2, 3, 4, 5], "defaultTestMillis": 717, "testMillis": []}',
            '{"schema": 1, "unit": "milliseconds", "partSeedMillis": 5, "defaultTestMillis": 717, "testMillis": {}}',
        ):
            with self.subTest(text=text), self.assertRaises(ValueError):
                plan.load_weights_from_text(text)

    def test_the_dispatched_parts_are_exactly_the_planned_parts(self) -> None:
        # Adversary A1: `exclude: [{part: 5}]` beside `part: [1, 2, 3, 4, 5]` dispatched 4 jobs for a
        # 5-part plan, so part 5's shards never ran and the aggregator still saw success.
        numbers = ", ".join(str(n) for n in range(1, self.part_count + 1))
        self.assertEqual(plan.strategy_block(self.part_job), ["strategy:", "fail-fast: false", "matrix:", f"part: [{numbers}]"])
        matrix_line = f"        part: [{numbers}]\n"
        self.assertIn(matrix_line, self.part_job)
        for extra in (
            "        exclude:\n          - part: 5\n",
            "        include:\n          - part: 6\n",
            "        shard: [a, b]\n",
            "      max-parallel: 2\n",
            # adversary pass 2 A1: a dedented comment does not end the YAML block.
            "# strategy comment\n        exclude:\n          - part: 5\n        include:\n          - part: 6\n",
            "\n  # note\n\n        exclude:\n          - part: 5\n",
        ):
            with self.subTest(extra=extra):
                mutated = self.part_job.replace(matrix_line, matrix_line + extra, 1)
                self.assertNotEqual(plan.strategy_block(mutated), plan.strategy_block(self.part_job))
        # The step itself refuses a dispatch that differs from the plan, and a part number outside it
        # (exclude 5 + include 6 dispatches five jobs, so the count alone would pass); it compares the
        # raw matrix text with the job's own index + 1 (pass 3 A3), proven in PartDispatchGuardTests.
        self.assertIn(
            "\n          if ($partText -cnotmatch '^[1-9][0-9]*\\z' -or $partText -cne [string](1 + [int]'${{ strategy.job-index }}') -or [int]'${{ strategy.job-total }}' -ne $partCount -or [int]$partText -gt $partCount) { throw",
            self.part_job,
        )

    def test_no_part_carries_once_per_run_work_its_seed_does_not_price(self) -> None:
        # Adversary A3: display parity gated `(matrix.part == 2 || matrix.part == 5)` ran twice.
        self.assertEqual(plan.once_per_run_owners(self.part_job), plan.ONCE_PER_RUN_OWNERS)
        self.assertEqual(plan.stray_matrix_part_lines(self.part_job, self.part_count), [])
        parity_if = "if: needs.protected-check-route.outputs.product == 'true' && matrix.part == 2\n"
        self.assertEqual(self.part_job.count(parity_if), 1)
        for number, mutated in enumerate((
            self.part_job.replace(parity_if, parity_if.replace("matrix.part == 2", "(matrix.part == 2 || matrix.part == 5)")),
            self.part_job.replace(parity_if, parity_if.replace("matrix.part == 2", "matrix.part >= 2")),
            self.part_job.replace(
                "      - name: Build pipeline_tests\n        if: needs.protected-check-route.outputs.product == 'true'\n",
                "      - name: Build pipeline_tests\n        if: needs.protected-check-route.outputs.product == 'true' && matrix.part == 5\n",
            ),
            self.part_job.replace("          $glDll = ", "          if ('${{ matrix.part }}' -eq '5') { }\n          $glDll = ", 1),
            # adversary pass 2 A2: the parity step copied before itself under the same name, gated on part 1.
            self.part_job.replace(
                "      - name: Display parity (software GL required, never skipped)\n        " + parity_if,
                "      - name: Display parity (software GL required, never skipped)\n        "
                + parity_if.replace("matrix.part == 2", "matrix.part == 1")
                + "        run: echo copy\n"
                + "      - name: Display parity (software GL required, never skipped)\n        "
                + parity_if,
                1,
            ),
            # adversary pass 2 A3: bracket access on the real condition, the owner shape hidden in an env scalar.
            self.part_job.replace(parity_if, parity_if.replace("matrix.part == 2", "matrix['part'] == 0")).replace(
                "          MLVAPP_REQUIRE_DISPLAY_PARITY_GL: \"1\"\n",
                "          MLVAPP_REQUIRE_DISPLAY_PARITY_GL: \"1\"\n          ORACLE_FIXTURE: |\n            "
                + parity_if.strip()
                + "\n",
                1,
            ),
            self.part_job.replace(parity_if, parity_if.replace("matrix.part == 2", "MATRIX.part == 2")),
            self.part_job.replace(parity_if, parity_if.replace("matrix.part == 2", "strategy.job-index == 1")),
            self.part_job.replace(
                "          $glDll = ", "          # ${{ strategy.job-index }}\n          $glDll = ", 1
            ),
            self.part_job.replace(
                "          MLVAPP_REQUIRE_DISPLAY_PARITY_GL: \"1\"\n",
                "          MLVAPP_REQUIRE_DISPLAY_PARITY_GL: \"1\"\n          ORACLE_PART: |\n            # ${{ matrix.part }}\n",
                1,
            ),
            self.part_job.replace(
                "      - name: Display parity (software GL required, never skipped)\n",
                "      - if: needs.protected-check-route.outputs.product == 'true' && matrix.part == 5\n        run: echo unnamed\n"
                "      - name: Display parity (software GL required, never skipped)\n",
                1,
            ),
        )):
            with self.subTest(mutation=number):
                self.assertTrue(mutated != self.part_job, f"mutation {number} did not change the job")
                self.assertTrue(
                    plan.once_per_run_owners(mutated) != plan.ONCE_PER_RUN_OWNERS
                    or plan.stray_matrix_part_lines(mutated, self.part_count) != []
                )

    def test_the_parts_are_balanced(self) -> None:
        # Part 1 was priced at 41 min against 28 min for part 3 before the measured weights.
        spread = (max(self.load) - min(self.load)) / 1000
        self.assertLessEqual(spread, 300, f"part loads {[round(m / 1000) for m in self.load]} differ by {spread:.0f} s")

    def test_the_parts_run_every_test_exactly_once(self) -> None:
        ran: list[str] = []
        for part in range(1, self.part_count + 1):
            for shard in self.shards:
                if self.part_of[shard.name] == part:
                    ran.extend(shard.tests)
        self.assertEqual(sorted(ran), sorted(self.test_names))
        self.assertEqual(len(set(ran)), len(ran))
        self.assertEqual({self.part_of[s.name] for s in self.shards}, set(range(1, self.part_count + 1)))

    def test_the_seeds_say_part_one_carries_the_console_oracle(self) -> None:
        seeds = self.weights["partSeedMillis"]
        self.assertEqual(len(seeds), self.part_count)
        # Part 1 builds console_tests and runs its --check-golden (about 11 min on a hosted runner)
        # on top of what every part does; the old seeds were 200 / 140 / 0 s. CI-TESTS-WALL-TIME-1
        # re-measured the seeds as (job run time - shard time) over 42 green part jobs: part 1 minus
        # part 3 is 469 s at the median (console build about 150 s, --check-golden about 250 s), so the
        # floor is 400 s; the 1010 s seed it replaced priced part 1 about 340 s too heavy.
        self.assertGreaterEqual(seeds[0] - seeds[2], 400_000)
        self.assertGreater(seeds[1], seeds[2])
        # Parts 3 and up carry no once-per-run work, only the Qt install and the pipeline build.
        self.assertEqual(set(seeds[2:]), {seeds[2]})

    def test_an_unlisted_test_costs_the_default_and_a_listed_one_its_row(self) -> None:
        listed = next(iter(self.weights["testMillis"]))
        one = plan.Shard("x", (listed,), 0)
        unknown = plan.Shard("y", ("NoSuchSuite.NoSuchTest",), 1)
        two = plan.Shard("z", (listed, "NoSuchSuite.NoSuchTest"), 2)
        self.assertEqual(plan.shard_millis(one, self.weights), self.weights["testMillis"][listed])
        self.assertEqual(plan.shard_millis(unknown, self.weights), self.weights["defaultTestMillis"])
        self.assertEqual(plan.shard_millis(two, self.weights), self.weights["testMillis"][listed] + self.weights["defaultTestMillis"])

    def test_the_weight_table_is_well_formed(self) -> None:
        table = self.weights["testMillis"]
        self.assertTrue(all(isinstance(v, int) and v > 0 for v in table.values()))
        self.assertTrue(all(isinstance(v, int) and v > 0 for v in self.weights["partSeedMillis"]))
        self.assertGreater(self.weights["defaultTestMillis"], 0)
        # PowerShell reads this table into a case-insensitive hashtable; two keys that differ only
        # by case would be one key there and two here.
        self.assertEqual(len({name.lower() for name in table}), len(table))

    def test_a_heavy_fixture_render_is_priced_as_heavy(self) -> None:
        # The flat 30 s solo weight priced a 90 s LookAssist render like a 10 s one.
        table = self.weights["testMillis"]
        heavy = [v for name, v in table.items() if name.startswith(("LookAssistFixtureScene.", "LookAssistFlavorsFixture."))]
        self.assertTrue(heavy)
        self.assertGreaterEqual(max(heavy), 60_000)

    def test_the_workflow_uses_the_table_the_mirror_prices(self) -> None:
        # Every line below is one the mirror repeats; changing any of them without
        # ci_pipeline_part_plan.py would make this budget describe a plan CI no longer runs.
        for needed in (
            "$weightTable = Get-Content -LiteralPath 'tools\\testing\\pipeline_test_weights.json' -Raw | ConvertFrom-Json -AsHashtable",
            "$partLoad = @($weightTable.partSeedMillis | ForEach-Object { [long]$_ })",
            "$defaultTestMillis = [long]$weightTable.defaultTestMillis",
            "$weightTable.testMillis.ContainsKey($plannedTest)",
            "$planOrder = @($shards | Sort-Object @{ Expression = { $_.Weight }; Descending = $true }, @{ Expression = { $_.Index }; Descending = $false })",
            "$partLoad[$target] += $planned.Weight",
            "if ($partLoad[$candidate] -lt $partLoad[$target]) { $target = $candidate }",
            "$myShards = @($shards | Where-Object { $partOf[$_.Name] -eq $part })",
        ):
            self.assertIn(needed, self.part_job)
        self.assertEqual(_tests_per_shard(self.part_job), 12)
        self.assertNotIn("$partLoad = @(200.0, 140.0, 0.0)", self.part_job)
        # Shards carry their plan index, which breaks weight ties the same way here and there.
        self.assertEqual(self.part_job.count("Index = $shards.Count"), 2)

    def test_the_step_body_is_exactly_what_the_mirror_repeats(self) -> None:
        self.assertEqual(_step_body(self.part_job), EXPECTED_STEP_BODY)

    def test_a_scaled_weight_in_the_workflow_is_refused(self) -> None:
        # adversary A1: `$planned.Weight = $weight * 0.4` priced part 3 at 2,541 s while every other
        # pinned line, and the budget, still passed.
        for original, mutated in (
            ("$planned.Weight = $weight", "$planned.Weight = $weight * 0.4"),
            ("$weight += $(if", "$weight += 0.4 * $(if"),
            ("else { $defaultTestMillis })", "else { 0 })"),
            ("$partLoad[$target] += $planned.Weight", "$partLoad[$target] += $planned.Weight / 2"),
            ("Descending = $true }", "Descending = $false }"),
        ):
            with self.subTest(mutated=mutated):
                self.assertIn(original, self.part_job)
                self.assertTrue(_guard_flags(self.part_job.replace(original, mutated, 1)))

    def test_a_fractional_default_is_refused(self) -> None:
        # adversary A2: PowerShell `[long]0.5` is 0 while Python kept 0.5; every number must be a
        # whole millisecond so both read the same value.
        for key in ("defaultTestMillis",):
            self.assertIsInstance(self.weights[key], int)
            self.assertNotIsInstance(self.weights[key], bool)
        for seed in self.weights["partSeedMillis"]:
            self.assertIsInstance(seed, int)
        for value in self.weights["testMillis"].values():
            self.assertIsInstance(value, int)
        with self.assertRaises(ValueError):
            plan.load_weights_from_text('{"schema": 1, "unit": "milliseconds", "partSeedMillis": [1, 2, 3], "defaultTestMillis": 0.5, "testMillis": {}}')

    def test_a_weight_the_workflow_cannot_read_is_refused(self) -> None:
        # adversary pass 2 A1: a default of 2**63 loads here but is a [long] conversion error in
        # the workflow, which converts every seed and the default unconditionally.
        base = '{"schema": 1, "unit": "milliseconds", "partSeedMillis": [1, 2, 3], "defaultTestMillis": %s, "testMillis": {"A.B": %s}}'
        plan.load_weights_from_text(base % (1400, 3000))
        for default, listed in ((2**63, 3000), (1400, 2**63), (-1, 3000), (1400, plan.MAX_MILLIS + 1), (True, 3000)):
            with self.subTest(default=default, listed=listed):
                with self.assertRaises(ValueError):
                    plan.load_weights_from_text(base % (str(default).lower(), listed))
        with self.assertRaises(ValueError):
            plan.load_weights_from_text(base.replace("[1, 2, 3]", "[1, 2, 9223372036854775808]") % (1400, 3000))

    def test_the_solo_match_is_case_sensitive_like_the_executable(self) -> None:
        # adversary pass 2 A3 had the mirror ignore case because the workflow's -match does. CI-FLAKE-PIPELINE-SHARD-EXACT94-BUDGET-1
        # pass 2 A2: the executable selects tests by exact case, so a spelling that differs only by case is a different test and
        # must not be taken for a solo one; the workflow now uses -cmatch / -cnotmatch and the mirror follows it.
        pattern = _solo_pattern(self.part_job)
        shards = plan.build_shards(["lookassistfixturescene.A", "lookassistfixturescene.B"], 12, pattern)
        self.assertEqual([shard.name for shard in shards], ["exact-00"])
        shards = plan.build_shards(["LookAssistFixtureScene.A", "LookAssistFixtureScene.B"], 12, pattern)
        self.assertEqual([shard.name for shard in shards], ["exact-00-solo1", "exact-00-solo2"])
        self.assertIn("-cmatch $soloPattern", self.part_job)
        self.assertIn("-cnotmatch $soloPattern", self.part_job)

    def test_the_mirror_reproduces_the_window_cut(self) -> None:
        # Windows are consecutive slices of the sorted names; a solo test leaves its window's
        # shared shard, so the shard tests of one window are exactly that window's names.
        per_window: dict[str, list[str]] = {}
        for shard in self.shards:
            per_window.setdefault(shard.name.split("-solo")[0], []).extend(shard.tests)
        flat = [name for key in sorted(per_window) for name in per_window[key]]
        self.assertEqual(sorted(flat), sorted(self.test_names))
        self.assertTrue(all(len(v) <= 12 for v in per_window.values()))

    def test_the_corrupt_frame_walk_sweeps_each_run_alone(self) -> None:
        # PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1 r9: run 47619195713 killed shard exact-08 at 240 s (exit 124). Its
        # window held these three sweeps (72, 42 and 67 s locally, one process each) plus 9 more tests (about 66 s),
        # so a window that holds them together can never fit. Each must be a solo shard of its own.
        sweeps = (
            "CorruptFramePlayback.R8_A1_EveryWalkValidatorReadFailureFailsTheOpenAndWritesNoMapp",
            "CorruptFramePlayback.R8_A2_Jpeg2kFrameShorterThanItsLayoutHeaderIsBad",
            "CorruptFramePlayback.R8_A3_OutOfOrderFramesGetPlaceholdersOnlyForLostFrames",
        )
        for name in sweeps:
            with self.subTest(test=name):
                self.assertIn(name, self.test_names)
                owners = [shard for shard in self.shards if name in shard.tests]
                self.assertEqual(len(owners), 1)
                self.assertEqual(tuple(owners[0].tests), (name,))
                self.assertIn("-solo", owners[0].name)

    def test_the_two_longest_amaze_export_tests_each_run_alone(self) -> None:
        # CI-FLAKE-PIPELINE-SHARD-EXACT94-BUDGET-1 r17: the merge queue of PR 1090 killed exact-28 at 240 s (exit 124). Its 12
        # DualIsoGpuAmazeExport and DualIsoGpuConfigureCache tests take about 176 s on an ordinary hosted runner; these two are
        # the longest (45 and 37 s locally). Only they are solo: the class's other tests stay in shared shards.
        solos = {
            "DualIsoGpuAmazeExport.PlaybackWithExportEnvNeverRunsAmazeOnTheGpu",
            "DualIsoGpuAmazeExport.GpuExportAmazeKillSwitchFallsBackToCpu",
        }
        self.assertLessEqual(solos, set(self.test_names))
        alone = {shard.tests[0] for shard in self.shards if "-solo" in shard.name}
        self.assertEqual({name for name in alone if name.startswith("DualIsoGpuAmazeExport.")}, solos)

    def test_a_later_amaze_test_that_starts_with_a_solo_name_stays_shared(self) -> None:
        # r18 (sol r17 hardening, AMAZE-SOLO-ANCHOR-REGRESSION-1): GpuExportAmazeKillSwitchFallsBackToCpuLite is another test, so
        # it stays in the shared group, whether or not the registry has such a name yet (adversary r18 pass 1 A1).
        group = "^DualIsoGpuAmazeExport\\.(PlaybackWithExportEnvNeverRunsAmazeOnTheGpu|GpuExportAmazeKillSwitchFallsBackToCpu)"
        longer = {
            "DualIsoGpuAmazeExport.PlaybackWithExportEnvNeverRunsAmazeOnTheGpuLite",
            "DualIsoGpuAmazeExport.GpuExportAmazeKillSwitchFallsBackToCpuLite",
        }
        names =sorted(set(self.test_names) | longer)

        def made_solo(solo_pattern: str) -> set[str]:
            shards = plan.build_shards(names, _tests_per_shard(self.part_job), solo_pattern)
            return {name for shard in shards if "-solo" in shard.name for name in shard.tests} & longer

        solo_pattern = _solo_pattern(self.part_job)
        self.assertEqual(made_solo(solo_pattern), set())
        self.assertIn(group + "$", solo_pattern)
        self.assertEqual(made_solo(solo_pattern.replace(group + "$", group, 1)), longer)

    def test_the_two_heavy_thread_identity_tests_each_run_alone(self) -> None:
        # CI-FLAKE-PIPELINE-SHARD-EXACT69-BUDGET-1: jobs 158781547335 and 158793276388 killed shard exact-69 at 240 s (exit 124).
        # The three LookAssistAnalysisThreadIdentity tests are 116 s of its 166 s on a median runner, and two of them do that work.
        for name in THREAD_IDENTITY_SOLOS:
            with self.subTest(test=name):
                self.assertIn(name, self.test_names)
                owners = [shard for shard in self.shards if name in shard.tests]
                self.assertEqual([shard.tests for shard in owners], [(name,)])
                self.assertIn("-solo", owners[0].name)
        # Only those two leave the window: the OpenMP settings test and the Clone and DynamicPipeline tests stay shared.
        classes = ("LookAssistAnalysisThreadIdentity.", "LookAssistClone.", "LookAssistDynamicPipeline.")
        alone = {shard.tests[0] for shard in self.shards if "-solo" in shard.name}
        self.assertEqual({name for name in alone if name.startswith(classes)}, set(THREAD_IDENTITY_SOLOS))

    def test_a_later_thread_identity_test_that_starts_with_a_solo_name_stays_shared(self) -> None:
        # The end anchor, for each of the two in turn: a longer name is another test and stays shared, and every test, these
        # included, is in exactly one shard. Without the anchor the longer name would get a shard of its own.
        solo_pattern = _solo_pattern(self.part_job)
        group = "^LookAssistAnalysisThreadIdentity\\.(" + "|".join(name.split(".", 1)[1] for name in THREAD_IDENTITY_SOLOS) + ")$"
        self.assertIn(group, solo_pattern)
        later = {name + "Lite" for name in THREAD_IDENTITY_SOLOS} | {"LookAssistAnalysisThreadIdentity.EachPrimitiveIsListed"}
        names = sorted(set(self.test_names) | later)

        def made_solo(pattern: str) -> set[str]:
            shards = plan.build_shards(names, _tests_per_shard(self.part_job), pattern)
            self.assertEqual(sorted(name for shard in shards for name in shard.tests), names)
            return {name for shard in shards if "-solo" in shard.name for name in shard.tests} & later

        self.assertEqual(made_solo(solo_pattern), set())
        for name in THREAD_IDENTITY_SOLOS:
            with self.subTest(unanchored=name):
                kept = [other.split(".", 1)[1] for other in THREAD_IDENTITY_SOLOS if other != name]
                open_ended = "^LookAssistAnalysisThreadIdentity\\.(" + "|".join(kept) + ")$|^" + name.replace(".", "\\.")
                self.assertEqual(made_solo(solo_pattern.replace(group, open_ended, 1)), {name + "Lite"})

    def test_no_cut_of_the_windows_brings_the_thread_identity_group_near_the_bound(self) -> None:
        # A test added earlier in the alphabet moves every later window by one name, so the group is priced for each of the 12
        # ways a window can fall on it, on the slowest job measured. On 7eac4017 the worst cut was over the bound.
        width = _tests_per_shard(self.part_job)
        classes = ("LookAssistAnalysisThreadIdentity.", "LookAssistDynamicPipeline.")

        def worst_seconds(pattern: str, registry: list[str]) -> float:
            worst = 0
            for shift in range(width):
                names = [f"AAA.Pad{number:02d}" for number in range(shift)] + registry
                for shard in plan.build_shards(names, width, pattern):
                    if any(name.startswith(classes) for name in shard.tests):
                        worst = max(worst, plan.shard_millis(shard, self.weights))
            return worst / 1000 * SLOWEST_MEASURED_JOB

        solo_pattern = _solo_pattern(self.part_job)
        self.assertLess(worst_seconds(solo_pattern, self.test_names), SHARD_BOUND_SECONDS)
        # The control is judged on one fixed window, not on the live registry: seven tests added between these classes split
        # the window and left the live cut without the two solo names under the bound (234.8 s), so it showed nothing.
        window = list(THREAD_IDENTITY_WINDOW)
        self.assertLessEqual(set(window), set(self.test_names))
        self.assertLess(worst_seconds(solo_pattern, window), SHARD_BOUND_SECONDS)
        # The same weights with the two tests back in that window are over it, so the checks above can fail.
        group = "|^LookAssistAnalysisThreadIdentity\\.(" + "|".join(name.split(".", 1)[1] for name in THREAD_IDENTITY_SOLOS) + ")$"
        self.assertIn(group, solo_pattern)
        self.assertGreater(worst_seconds(solo_pattern.replace(group, "", 1), window), SHARD_BOUND_SECONDS)

    def test_the_four_heavy_sampler_process_tests_each_run_alone(self) -> None:
        # CI-FLAKE-PIPELINE-SHARD-SAMPLER-BUDGET-1: job 159790962487 killed shard exact-82 (12 LookAssistSamplerProcess tests) at 240 s
        # (exit 124). These four are about 130 s of its 138 s on a median runner.
        for name in SAMPLER_PROCESS_SOLOS:
            with self.subTest(test=name):
                self.assertIn(name, self.test_names)
                owners = [shard for shard in self.shards if name in shard.tests]
                self.assertEqual([shard.tests for shard in owners], [(name,)])
                self.assertIn("-solo", owners[0].name)
        # Only those four leave their windows; the class's other tests stay in shared shards, each in exactly one.
        alone = {shard.tests[0] for shard in self.shards if "-solo" in shard.name}
        self.assertEqual({name for name in alone if name.startswith("LookAssistSamplerProcess.")}, set(SAMPLER_PROCESS_SOLOS))
        self.assertEqual(sorted(name for shard in self.shards for name in shard.tests), sorted(self.test_names))

    def test_a_later_sampler_process_test_that_starts_with_a_solo_name_stays_shared(self) -> None:
        # Whatever follows a solo name makes another test, so the names the pattern spells for this class are read whole: exactly the
        # four, each between ^ and $, and no open prefix that a later name of the class could start with.
        solo_pattern = _solo_pattern(self.part_job)
        suite = "lookassistsamplerprocess."

        def spelled(pattern: str) -> set[str]:
            found = set()
            for spelling in _solo_spellings(pattern):
                literal = spelling.strip("^$").lower()
                if literal.startswith(suite) or (not spelling.endswith("$") and suite.startswith(literal)) or not spelling.startswith("^"):
                    found.add(spelling)
            return found

        four = {"^" + name + "$" for name in SAMPLER_PROCESS_SOLOS}
        self.assertEqual(spelled(solo_pattern), four)
        for added in ("^LookAssistSamplerProcess\\.EachFailed", "^LookAssistS", "ExactlyOnce$", "^LookAssistSamplerProcess\\.AHeldClipKeepsItsName$"):
            with self.subTest(added=added):
                self.assertNotEqual(spelled(solo_pattern + "|" + added), four)
        # The same in the plan: every test, the later ones included, is in exactly one shard, and only an open end makes one solo.
        group = "^LookAssistSamplerProcess\\.(" + "|".join(name.split(".", 1)[1] for name in SAMPLER_PROCESS_SOLOS) + ")$"
        self.assertIn(group, solo_pattern)
        later = {name + end for name in SAMPLER_PROCESS_SOLOS for end in ("Lite", "_Smoke", "2")}
        names = sorted(set(self.test_names) | later)

        def made_solo(pattern: str) -> set[str]:
            shards = plan.build_shards(names, _tests_per_shard(self.part_job), pattern)
            self.assertEqual(sorted(name for shard in shards for name in shard.tests), names)
            return {name for shard in shards if "-solo" in shard.name for name in shard.tests} & later

        self.assertEqual(made_solo(solo_pattern), set())
        for name in SAMPLER_PROCESS_SOLOS:
            with self.subTest(unanchored=name):
                kept = [other.split(".", 1)[1] for other in SAMPLER_PROCESS_SOLOS if other != name]
                open_ended = "^LookAssistSamplerProcess\\.(" + "|".join(kept) + ")$|^" + name.replace(".", "\\.")
                self.assertEqual(made_solo(solo_pattern.replace(group, open_ended, 1)), {name + end for end in ("Lite", "_Smoke", "2")})

    def test_no_cut_of_the_windows_brings_a_sampler_process_group_near_the_bound(self) -> None:
        # A test added earlier in the alphabet moves every later window by one name, so the groups are priced for each of the 12
        # ways the windows can fall on the class, on the slowest job measured.
        width = _tests_per_shard(self.part_job)

        def worst_seconds(pattern: str, registry: list[str]) -> float:
            worst = 0
            for shift in range(width):
                names = [f"AAA.Pad{number:02d}" for number in range(shift)] + registry
                for shard in plan.build_shards(names, width, pattern):
                    if any(name.startswith("LookAssistSamplerProcess.") for name in shard.tests):
                        worst = max(worst, plan.shard_millis(shard, self.weights))
            return worst / 1000 * SLOWEST_SAMPLER_WEEK_JOB

        solo_pattern = _solo_pattern(self.part_job)
        self.assertLess(worst_seconds(solo_pattern, self.test_names), SHARD_BOUND_SECONDS)
        # The control is judged on one fixed window, not on the live registry: tests added between the four solo names
        # would split the window, and the live cut without them could then pass under the bound and show nothing.
        window = list(SAMPLER_PROCESS_WINDOW)
        self.assertLessEqual(set(window), set(self.test_names))
        self.assertLess(worst_seconds(solo_pattern, window), SHARD_BOUND_SECONDS)
        # The same weights with the four tests back in that window are over it, so the checks above can fail.
        group = "|^LookAssistSamplerProcess\\.(" + "|".join(name.split(".", 1)[1] for name in SAMPLER_PROCESS_SOLOS) + ")$"
        self.assertIn(group, solo_pattern)
        self.assertGreater(worst_seconds(solo_pattern.replace(group, "", 1), window), SHARD_BOUND_SECONDS)

    def test_the_raw_levels_look_assist_tests_each_run_alone(self) -> None:
        # CI-FLAKE-PIPELINE-SHARD-EXACT94-BUDGET-1: merge_group runs 50014137357 and 50030892010 killed shard exact-94 (the 12
        # RawLevelsPipeline tests P5..R6A5) at 240 s (exit 124); six green runs took 97-184 s. Six of its tests run headless Look
        # Assist over the tiny dual-ISO fixture (9 renders together), so each runs alone and the six that only set levels stay shared.
        look_assist = RAW_LEVELS_LOOK_ASSIST_SOLOS
        for name in look_assist:
            with self.subTest(test=name):
                self.assertIn(name, self.test_names)
                owners = [shard for shard in self.shards if name in shard.tests]
                self.assertEqual(len(owners), 1)
                self.assertEqual(tuple(owners[0].tests), (name,))
                self.assertIn("-solo", owners[0].name)
        # The tests that only set levels do not render, so they are not solo: they stay in shared shards.
        for name in (
            "RawLevelsPipeline.P7_NoRawLevelsValidateMeansNoMeasurement",
            "RawLevelsPipeline.R10S7_AShortUncompressedExtentIsNotAMeasuredSample",
            "RawLevelsPipeline.R17A12_RawFixOffAppliesTheOriginalPairUnclamped",
            "RawLevelsPipeline.R2A11_RawFixOffAppliesTheHeaderLikeTheGui",
            "RawLevelsPipeline.R5G6_AMixedReceiptPairFailsTheR3A9Contract",
            "RawLevelsPipeline.R6A5_TheLiteralHeaderPairReachesTheRuntimeUnchanged",
        ):
            with self.subTest(shared=name):
                owners = [shard for shard in self.shards if name in shard.tests]
                self.assertEqual(len(owners), 1)
                self.assertNotIn("-solo", owners[0].name)

    def test_a_later_raw_levels_test_that_shares_a_prefix_with_a_solo_one_stays_shared(self) -> None:
        # Adversary pass 1 A1 (CI-FLAKE-PIPELINE-SHARD-EXACT94-BUDGET-1): the six Look Assist tests are solo by EXACT name. A
        # prefix match (P5_, R13B1_ ...) would send a light test added later under the same prefix to a shard of its own.
        # Adversary pass 2: the same holds for a longer name that starts with a solo one (the end anchor), and for a spelling that
        # differs only by case (the executable selects by exact case, so it is another test).
        # r2 (EXACT94-SOLO-GUARD-END-ANCHOR-ALL-SIX-1, three r1 seats): the longer name is fed for EACH of the six, not two.
        solo_pattern = _solo_pattern(self.part_job)
        self.assertEqual(_raw_levels_neighbours_made_solo(self.test_names, _tests_per_shard(self.part_job), solo_pattern), [])
        self.assertEqual(len(RAW_LEVELS_NEIGHBOURS), 4 + 3 * len(RAW_LEVELS_LOOK_ASSIST_SOLOS))
        # A9: a solo alternative added for a first-letter case variant is caught by that neighbour.
        for name in RAW_LEVELS_LOOK_ASSIST_SOLOS:
            with self.subTest(case_alternative=name):
                variant = name.split(".", 1)[0] + "." + name.split(".", 1)[1][0].lower() + name.split(".", 1)[1][1:]
                mutated = solo_pattern + "|^" + variant.replace(".", "\\.") + "$"
                made_solo = _raw_levels_neighbours_made_solo(self.test_names, _tests_per_shard(self.part_job), mutated)
                self.assertIn(variant, made_solo)

    def test_dropping_the_end_anchor_of_any_one_solo_name_is_caught(self) -> None:
        # The mutation the hardening exists for: the end anchor dropped on ONE of the six names (that name moved to its own
        # alternative with no `$`) must turn the guard red, for each of the six in turn.
        solo_pattern = _solo_pattern(self.part_job)
        group = "^RawLevelsPipeline\\.(" + "|".join(name.split(".", 1)[1] for name in RAW_LEVELS_LOOK_ASSIST_SOLOS) + ")$"
        self.assertIn(group, solo_pattern)
        for name in RAW_LEVELS_LOOK_ASSIST_SOLOS:
            with self.subTest(unanchored=name):
                kept = [other.split(".", 1)[1] for other in RAW_LEVELS_LOOK_ASSIST_SOLOS if other != name]
                mutated = solo_pattern.replace(group, "^RawLevelsPipeline\\.(" + "|".join(kept) + ")$|^" + name.replace(".", "\\."), 1)
                self.assertNotEqual(mutated, solo_pattern)
                made_solo = _raw_levels_neighbours_made_solo(self.test_names, _tests_per_shard(self.part_job), mutated)
                self.assertIn(name + "_HeaderOnly", made_solo)

    def test_no_one_letter_case_variant_of_a_solo_name_is_solo(self) -> None:
        # Adversary r2 A9: the case neighbours covered the all-lower-case and first-letter spellings only, so a pattern that also
        # admitted `...P5_HandSetLevelsSurviveReopenAndLookAssisT` passed. Every spelling that differs from one of the six in the
        # case of ONE letter (class or test part) is another gtest name, and the solo pattern must admit none of them.
        solo_pattern = _solo_pattern(self.part_job)
        self.assertEqual(_one_letter_case_variants_made_solo(solo_pattern), [])
        for name in RAW_LEVELS_LOOK_ASSIST_SOLOS:
            for position in (len(name) - 1, len(name) // 2, len("RawLevelsPipeline.")):
                with self.subTest(case_alternative=name, position=position):
                    variant = name[:position] + name[position].swapcase() + name[position + 1 :]
                    mutated = solo_pattern + "|^" + variant.replace(".", "\\.") + "$"
                    self.assertEqual(_one_letter_case_variants_made_solo(mutated), [variant])

    def test_the_solo_pattern_admits_no_raw_levels_name_but_the_six(self) -> None:
        # r7 (adversary r7 pass 6c2618d7 A8; f6328e0a A5): the neighbour list above is a list of names a later card COULD add,
        # so a rule shaped for a name not on it (`|AssistL$` for a later `...LookAssistL`) passed. The pattern's shape allows only
        # literals, `\.`, groups, `|`, `^` and `$`, so every name it admits is spelled out here and checked instead: each
        # alternative starts with `^`, and the only RawLevelsPipeline names it can admit are the six, each by its exact name.
        solo_pattern = _solo_pattern(self.part_job)
        self.assertEqual(_solo_alternatives_beyond_the_six(solo_pattern), [])
        for added in (
            "AssistL$", "^RawLevelsPipeline\\.P5_HandSetLevelsSurviveReopenAndLookAssistL$", "^RawLevels", "^Raw",
            "^RawLevelsPipeline\\.P5_", "(^RawLevelsPipeline\\.X$)", "", "^(Raw|Look)LevelsPipeline\\.", "Pipeline\\.P5_",
            # r8 (adversary f6977241 A10): a case variant of the suite prefix, open or exact.
            "^raWLevels", "^rawlevelspipeline\\.", "^RAWLEVELSPIPELINE\\.P5_HandSetLevelsSurviveReopenAndLookAssist$",
        ):
            with self.subTest(added=added):
                self.assertNotEqual(_solo_alternatives_beyond_the_six(solo_pattern + "|" + added), [], added)
        for kept in ("^OtherClass\\.", "^RawLevelsPipelineX\\.", "^RawLevelsPipeline\\.P5_HandSetLevelsSurviveReopenAndLookAssist$"):
            with self.subTest(kept=kept):
                self.assertEqual(_solo_alternatives_beyond_the_six(solo_pattern + "|" + kept), [], kept)
        # r7 pass 2 (adversary 74b9f100 A9): a pattern that spells too many names is refused, not expanded (30 groups of two
        # would be 2**30 spellings).
        blown = solo_pattern + "|^OtherClass\\." + "(A|B)" * 30 + "$"
        self.assertNotEqual(_solo_alternatives_beyond_the_six(blown), [])
        # r10 (adversary bc764dfd A5): 600 nested groups around one spelling raised RecursionError; they are refused with a
        # reason. 50 nested groups are still read (r10 pass 58314be1 A3), and 51 are refused.
        deep = solo_pattern + "|" + "(" * 600 + "^OtherClass\\." + ")" * 600
        self.assertEqual(_solo_alternatives_beyond_the_six(deep), ["the solo pattern nests groups deeper than 50"])
        with self.assertRaisesRegex(ValueError, "nests groups deeper than 50"):
            _solo_pattern(self.part_job.replace(solo_pattern, deep, 1))
        for groups, expected in ((1, []), (50, []), (51, ["the solo pattern nests groups deeper than 50"])):
            with self.subTest(groups=groups):
                nested = solo_pattern + "|" + "(" * groups + "^OtherClass\\." + ")" * groups
                self.assertEqual(_solo_alternatives_beyond_the_six(nested), expected)
        # One of the six dropped is caught too: the six are solo, each by its exact name.
        dropped = solo_pattern.replace("P5_HandSetLevelsSurviveReopenAndLookAssist|", "", 1)
        self.assertNotEqual(dropped, solo_pattern)
        self.assertNotEqual(_solo_alternatives_beyond_the_six(dropped), [])


_SOLO_SPELLINGS_CAP = 10000
# r10 (adversary bc764dfd A5): groups nested deeper than this are refused with a reason, before Python's recursion limit.
_SOLO_GROUP_DEPTH_CAP = 50


def _solo_spellings(pattern: str) -> list[str]:
    """Every string the solo pattern spells, `^` and `$` kept as characters (its shape: literals, `\\.`, groups, `|`, `^`, `$`)."""
    # The open groups around the alternation being read: the whole pattern is read at -1 + 1 = 0 (r10 pass 58314be1 A3: it
    # started at 0, so the pattern itself took one level and 50 nested groups were refused).
    depth = -1

    def alternation(index: int) -> tuple[list[str], int]:
        nonlocal depth
        depth += 1
        if depth > _SOLO_GROUP_DEPTH_CAP:
            raise ValueError(f"the solo pattern nests groups deeper than {_SOLO_GROUP_DEPTH_CAP}")
        try:
            return alternatives(index)
        finally:
            depth -= 1

    def alternatives(index: int) -> tuple[list[str], int]:
        options, index = sequence(index)
        while index < len(pattern) and pattern[index] == "|":
            more, index = sequence(index + 1)
            options += more
            if len(options) > _SOLO_SPELLINGS_CAP:
                raise ValueError(f"the solo pattern spells more than {_SOLO_SPELLINGS_CAP} names")
        return options, index

    def sequence(index: int) -> tuple[list[str], int]:
        spelled = [""]
        while index < len(pattern) and pattern[index] not in "|)":
            if pattern[index] == "(":
                inner, index = alternation(index + 1)
                if index >= len(pattern) or pattern[index] != ")":
                    raise ValueError("unbalanced group in the solo pattern")
                index += 1
                # r7 pass 2 (adversary 74b9f100 A9): refuse a pattern that spells too many names instead of expanding it.
                if len(spelled) * len(inner) > _SOLO_SPELLINGS_CAP:
                    raise ValueError(f"the solo pattern spells more than {_SOLO_SPELLINGS_CAP} names")
                spelled = [head + tail for head in spelled for tail in inner]
            elif pattern[index] == "\\":
                spelled = [head + pattern[index + 1] for head in spelled]
                index += 2
            else:
                spelled = [head + pattern[index] for head in spelled]
                index += 1
        return spelled, index

    spelled, end = alternation(0)
    if end != len(pattern):
        raise ValueError("unbalanced group in the solo pattern")
    return spelled


def _solo_alternatives_beyond_the_six(pattern: str) -> list[str]:
    """Why the solo pattern could admit a RawLevelsPipeline name other than the six, or miss one of them; [] if it cannot."""
    reasons: list[str] = []
    exact: set[str] = set()
    try:
        spellings = _solo_spellings(pattern)
    except ValueError as error:
        return [str(error)]
    for spelling in spellings:
        body = spelling.lstrip("^")
        anchored = body != spelling
        literal = body.rstrip("$")
        whole = literal != body
        if "^" in literal or "$" in literal:
            continue  # an anchor inside a name never matches
        if not anchored:
            reasons.append(f"{spelling!r}: no ^, so it matches inside any name")
        # r8 (adversary f6977241 A10): the suite prefix is compared without case, so `^raWLevels` (a case variant of the suite
        # that a legal test name can carry) is read as a RawLevelsPipeline prefix too.
        elif whole:
            if literal.lower().startswith("rawlevelspipeline."):
                exact.add(literal)
                if literal not in RAW_LEVELS_LOOK_ASSIST_SOLOS:
                    reasons.append(f"{spelling!r}: a RawLevelsPipeline name that is not one of the six")
        elif literal.lower().startswith("rawlevelspipeline.") or "rawlevelspipeline.".startswith(literal.lower()):
            reasons.append(f"{spelling!r}: no $, so it admits every later RawLevelsPipeline name with this prefix")
    missing = sorted(set(RAW_LEVELS_LOOK_ASSIST_SOLOS) - exact)
    if missing:
        reasons.append(f"not solo by exact name: {missing}")
    return reasons


def _one_letter_case_variants_made_solo(solo_pattern: str) -> list[str]:
    """Each spelling of the six solo names with ONE letter's case swapped that `solo_pattern` matches (as `-cmatch` does)."""
    solo = re.compile(solo_pattern)
    return [
        variant
        for name in RAW_LEVELS_LOOK_ASSIST_SOLOS
        for position, char in enumerate(name)
        if char.isalpha()
        for variant in (name[:position] + char.swapcase() + name[position + 1 :],)
        if solo.search(variant)
    ]


# The two heavy LookAssistAnalysisThreadIdentity tests that run alone, in the order $soloPattern names them
# (CI-FLAKE-PIPELINE-SHARD-EXACT69-BUDGET-1).
THREAD_IDENTITY_SOLOS = (
    "LookAssistAnalysisThreadIdentity.EachPrimitiveGivesTheSameBytesOnTheWorkerAtFourThreads",
    "LookAssistAnalysisThreadIdentity.EachPrimitiveGivesTheSameBytesOnTheWorkerAtOneThread",
)
# The costliest window of those two without their solo names, as master a7f330e9 held it (317 s on the slowest job).
THREAD_IDENTITY_WINDOW = (
    *THREAD_IDENTITY_SOLOS,
    "LookAssistAnalysisThreadIdentity.TheWorkerTakesTheCallersOpenMpSettings",
    "LookAssistClone.CloneDoesNotRunFullDefaultInit",
    "LookAssistClone.CloneRendersIdenticallyAndOwnsItsBuffers",
    "LookAssistClone.FailedCloneNeverFreesLiveSourceBuffers",
    "LookAssistDynamicPipeline.DynamicCinemaDngExportsReopenAndDecodeEveryFrame",
    "LookAssistDynamicPipeline.ExactWbFitterUnboundedCacheAndUntaggedFrame0",
    "LookAssistDynamicPipeline.HeadlessApplyPreservesSavedCurveAndCoversMasterFallback",
    "LookAssistDynamicPipeline.MultiFrameBackgroundSamplerFullOpenAndCleanStopJoin",
    "LookAssistDynamicPipeline.ProgressIsReportedAfterTheSampleItCounts",
    "LookAssistDynamicPipeline.RenderOverrideClonePreservesVignetteAndGradientMasks",
)
# The bound on one shard's process, and the slowest of 784 green part jobs (2026-12-17..24) against the median job.
SHARD_BOUND_SECONDS = 240
SLOWEST_MEASURED_JOB = 1.91

# The four heavy LookAssistSamplerProcess tests that run alone, in the order $soloPattern names them
# (CI-FLAKE-PIPELINE-SHARD-SAMPLER-BUDGET-1).
SAMPLER_PROCESS_SOLOS = (
    "LookAssistSamplerProcess.ChildCurveEqualsTheInProcessCurve",
    "LookAssistSamplerProcess.ChildNeverWritesPlayerCaptureOrTimingOutputs",
    "LookAssistSamplerProcess.EachFailedChildFallsBackExactlyOnce",
    "LookAssistSamplerProcess.EveryWorkerCountGivesTheSameCurve",
)
# The costliest window of those four without their solo names, as master a7f330e9 held it (339 s on the slowest job).
SAMPLER_PROCESS_WINDOW = (
    "LookAssistSamplerProcess.APixelMapThatTheReceiptCannotUseIsNotLookedFor",
    "LookAssistSamplerProcess.AReceiptWithAnExternalDarkFrameStartsNoChild",
    "LookAssistSamplerProcess.ASegmentThatIsThereOnlyWhileTheChildOpensTheClipIsRefused",
    "LookAssistSamplerProcess.ASilentChildEndsAtTheProgressLimits",
    "LookAssistSamplerProcess.ATemporaryFolderOnAShareStartsNoChild",
    "LookAssistSamplerProcess.CancellingStopsTheChildAndDoesNotFallBack",
    "LookAssistSamplerProcess.ChildCurveEqualsTheInProcessCurve",
    "LookAssistSamplerProcess.ChildNeverWritesPlayerCaptureOrTimingOutputs",
    "LookAssistSamplerProcess.ClipCopyCopiesOnlyIndexedFieldsAndIgnoresLiveWorkerState",
    "LookAssistSamplerProcess.DecoderOutputDoesNotReachTheReply",
    "LookAssistSamplerProcess.EachFailedChildFallsBackExactlyOnce",
    "LookAssistSamplerProcess.EveryWorkerCountGivesTheSameCurve",
)
# The slowest of 960 green part jobs (2026-12-22..25) against the median job.
SLOWEST_SAMPLER_WEEK_JOB = 1.93

# The six Look Assist RawLevelsPipeline tests that run alone (CI-FLAKE-PIPELINE-SHARD-EXACT94-BUDGET-1).
RAW_LEVELS_LOOK_ASSIST_SOLOS = (
    "RawLevelsPipeline.P5_HandSetLevelsSurviveReopenAndLookAssist",
    "RawLevelsPipeline.P6_AutoCorrectedLevelsSurviveLookAssistAndBecomeTheBaseline",
    "RawLevelsPipeline.R3A9_RawFixOffLookAssistLeavesTheHeaderLevels",
    "RawLevelsPipeline.R13B1_AnAbstainingValidatorLeavesLookAssistsCanonicalBlack",
    "RawLevelsPipeline.R13B1_APartialVerdictOwnsOnlyTheDecidedLevel",
    "RawLevelsPipeline.R13B1_ADecidedVerdictKeepsOwnershipUnderLookAssist",
)
# Names a later card could add that must stay shared: a shared prefix (adversary pass 1 A1), a longer name that starts with a
# solo one, for every one of the six (the end anchor; pass 2, widened to all six in r2), and a case variant (pass 2).
RAW_LEVELS_NEIGHBOURS = (
    "RawLevelsPipeline.P5_HeaderOnly",
    "RawLevelsPipeline.P6_HeaderOnly",
    "RawLevelsPipeline.R3A9_HeaderOnly",
    "RawLevelsPipeline.R13B1_HeaderOnly",
    *(name + "_HeaderOnly" for name in RAW_LEVELS_LOOK_ASSIST_SOLOS),
    *(name.lower() for name in RAW_LEVELS_LOOK_ASSIST_SOLOS),
    # Adversary r2 pass 1 A9: the spelling that differs only in the test name's first letter (RawLevelsPipeline.p5_...).
    *(name.split(".", 1)[0] + "." + name.split(".", 1)[1][0].lower() + name.split(".", 1)[1][1:] for name in RAW_LEVELS_LOOK_ASSIST_SOLOS),
)


def _raw_levels_neighbours_made_solo(test_names: list[str], tests_per_shard: int, solo_pattern: str) -> list[str]:
    """The RAW_LEVELS_NEIGHBOURS that the plan, with these names added, would put in a shard of their own."""
    names = sorted(set(test_names) | set(RAW_LEVELS_NEIGHBOURS))
    shards = plan.build_shards(names, tests_per_shard, solo_pattern)
    made_solo = []
    for name in RAW_LEVELS_NEIGHBOURS:
        owners = [shard for shard in shards if name in shard.tests]
        assert len(owners) == 1, f"{name} is in {len(owners)} shards"
        if "-solo" in owners[0].name:
            made_solo.append(name)
    return made_solo


def _insert_before(part_job: str, anchor: str, new_line: str) -> str:
    """Put `new_line` on its own line, at the step's indentation, just before the line starting `anchor`."""
    marker = "          " + anchor
    assert marker in part_job, f"no line starts with {anchor!r}"
    return part_job.replace(marker, "          " + new_line + "\n" + marker, 1)


class PipelineStepBodyPinTests(unittest.TestCase):
    """Adversary r1 pass 3 (A1, A2): a NEW line anywhere in the step body changed the plan unseen."""

    # (label, line the new line goes before, the new line)
    INSERTIONS = (
        ("A1 upper-case $MYSHARDS", "$myTestNames = ", "$MYSHARDS = @($shards)"),
        ("A1 $script: scope", "$myTestNames = ", "$script:myShards = @($shards)"),
        ("A1 Set-Variable", "$myTestNames = ", "Set-Variable -Name myShards -Value $shards"),
        ("A1 New-Variable", "$myTestNames = ", "New-Variable -Name myShards -Value $shards -Force"),
        ("A2 second $soloPattern before $shards", "$shards = @()", "$soloPattern = '^$'"),
        ("A2 $testsPerShard *= before $shards", "$shards = @()", "$testsPerShard *= 20"),
        ("case-variant $TestsPerShard", "$shards = @()", "$TestsPerShard = 240"),
        ("second $soloPattern after $shards", "for ($offset = 0;", "$soloPattern = '^$'"),
        ("second $soloPattern before the first", "$soloPattern = '", "$soloPattern = '^$'"),
        ("second $testsPerShard", "$shards = @()", "$testsPerShard = 240"),
        ("a pinned name reassigned late", "$myTestNames = ", "$partOf = @{}"),
        ("a function shadowing a cmdlet", "$shards = @()", "function Sort-Object { $input }"),
    )

    @classmethod
    def setUpClass(cls) -> None:
        cls.part_job = _workflow_job(_read_workflow(), "windows-product-oracles-part")
        cls.lines = _ps_lines(cls.part_job)
        cls.first, _run, cls.last = _step_span(cls.lines)
        cls.code = [i for i in range(cls.first, cls.last + 1) if not _is_dropped(cls.lines[i].strip(" \t"))]

    def _flags(self, lines: list[str]) -> bool:
        return _guard_flags("\n".join(lines))

    def test_the_real_workflow_is_accepted(self) -> None:
        self.assertFalse(_guard_flags(self.part_job))

    def test_a_line_added_to_the_step_is_refused_whatever_its_spelling(self) -> None:
        for label, anchor, new_line in self.INSERTIONS:
            with self.subTest(label):
                self.assertTrue(_guard_flags(_insert_before(self.part_job, anchor, new_line)))

    def test_a_second_statement_on_the_solo_pattern_line_is_refused(self) -> None:
        smuggled = self.part_job.replace(
            "$soloPattern = '^(", "$soloPattern = 'x'; $testsPerShard = 240; $y = '^(", 1
        )
        self.assertNotEqual(smuggled, self.part_job)
        self.assertTrue(_guard_flags(smuggled))

    def test_the_step_header_and_everything_after_the_shard_loop_are_pinned(self) -> None:
        # adversary r2 pass 5: A1 a second `foreach ($again in $shards)` after the pinned loop ran
        # every shard on every part (3 x the priced work); A2 an `if:` that is false on pull_request,
        # push and merge_group skipped the step entirely. Both sat outside the span pinned before.
        header = "- name: " + STEP_NAME + "\n        if: needs.protected-check-route.outputs.product == 'true'"
        self.assertIn(header, self.part_job)
        second_loop = (
            "foreach ($again in $shards) {\n"
            '            $extra = Invoke-BoundedPipelineShard -Name $again.Name -Arguments @("--gtest_filter=$($again.Filter)") -OutputPath $suiteOutput\n'
            "          }"
        )
        cases = [
            ("A1 second shard loop after the first", _insert_before(self.part_job, "# Part 2 owns", second_loop)),
            ("A1 second shard loop at the end of the step", _insert_before(self.part_job, "& tools\\testing\\check-expected-failures.ps1", second_loop)),
            ("A1 exit before the expected-failure check", _insert_before(self.part_job, "& tools\\testing\\check-expected-failures.ps1", "exit 0")),
            ("A2 if: limited to workflow_dispatch", self.part_job.replace(header, header + " && github.event_name == 'workflow_dispatch'", 1)),
            ("A2 if: removed", self.part_job.replace("\n        if: needs.protected-check-route.outputs.product == 'true'\n        run: |\n          $env:PATH", "\n        run: |\n          $env:PATH", 1)),
            ("A2 continue-on-error added", self.part_job.replace(header, header + "\n        continue-on-error: true", 1)),
            ("golden producer count changed", self.part_job.replace("-ne 7", "-ne 8", 1)),
            ("stress batches changed", self.part_job.replace("$stressBatchCount = 4", "$stressBatchCount = 1", 1)),
        ]
        for label, mutated in cases:
            with self.subTest(label):
                self.assertNotEqual(mutated, self.part_job)
                self.assertTrue(_guard_flags(mutated))

    def test_the_golden_map_may_grow_and_a_value_may_change(self) -> None:
        # The map's entries are data the workflow itself checks against pipeline_hashes.json.
        entry = "              'tiny_dual_iso.preview_processing.cpu.frame0' = "
        self.assertIn(entry, self.part_job)
        grown = self.part_job.replace(entry, "              'tiny_dual_iso.some_new_key.frame0' = 'NewSuite.NewTest'\n" + entry, 1)
        self.assertNotEqual(grown, self.part_job)
        self.assertFalse(_guard_flags(grown))
        shrunk = "\n".join(
            line for line in _ps_lines(self.part_job) if not line.strip().startswith("'tiny_dual_iso.gpu_preview_subset.signature.frame1'")
        )
        self.assertNotEqual(shrunk, self.part_job)
        self.assertFalse(_guard_flags(shrunk))

    def test_a_solo_pattern_the_two_engines_could_read_differently_is_refused(self) -> None:
        # adversary r2 pass 4 A1: PowerShell reads U+2018..U+201B as single quotes, so a "second
        # statement" hid behind curly quotes; A2: PowerShell decodes `''` to `'` and the mirror
        # kept both. The free-text line may hold only characters both engines read the same way.
        original = _solo_pattern(self.part_job)
        literal = "$soloPattern = '" + original + "'"
        self.assertIn(literal, self.part_job)
        values = [("A1 curly-quote statement", original + "’; $testsPerShard *= 20; $soloPattern = 0; $y = ‘z")]
        values += [(f"quote U+{code:04X}", original + chr(code) + "x") for code in (0x2018, 0x2019, 0x201A, 0x201B)]
        values += [
            ("A2 doubled apostrophe", "^(?!''?)(?:" + original + ")"),
            ("doubled apostrophe", original + "''"),
            ("look-ahead", "^(?!x)" + original),
            ("inline option", "(?i)" + original),
            ("digit class", original + "|^\\d"),
            ("word class", original + "|^\\w"),
            ("unicode class", original + "|^\\p{L}"),
            ("set", original + "|^[A-Z]"),
            ("quantifier", original + "|^x{2}"),
            ("star", original + "|^x*"),
            ("plus", original + "|^x+"),
            ("optional", original + "|^x?"),
            ("non-ASCII letter", original + "|^é"),
            ("space", original + "| ^x"),
        ]
        for label, value in values:
            with self.subTest(label):
                mutated = self.part_job.replace(literal, "$soloPattern = '" + value + "'", 1)
                self.assertNotEqual(mutated, self.part_job)
                self.assertTrue(_guard_flags(mutated))

    def test_every_body_line_is_pinned_against_deletion_duplication_and_case_change(self) -> None:
        for index in self.code:
            line = self.lines[index]
            if _GOLDEN_ENTRY_SHAPE.fullmatch(line.strip()):
                continue  # data rows of the golden map; test_the_golden_map_may_grow_and_a_value_may_change
            with self.subTest(line=line.strip()[:70]):
                self.assertTrue(self._flags(self.lines[:index] + self.lines[index + 1 :]), "deleted")
                self.assertTrue(self._flags(self.lines[: index + 1] + [line] + self.lines[index + 1 :]), "duplicated")
                if line.swapcase() != line:
                    self.assertTrue(self._flags(self.lines[:index] + [line.swapcase()] + self.lines[index + 1 :]), "case changed")

    def test_a_statement_inserted_at_any_position_in_the_body_is_refused(self) -> None:
        for position in range(self.first + 1, self.last + 1):  # before `- name:` is outside the step
            with self.subTest(position=position):
                self.assertTrue(self._flags(self.lines[:position] + ["          $injected = 1"] + self.lines[position:]))

    def test_what_a_card_may_change_stays_accepted(self) -> None:
        # A card that adds a solo class edits the regex; comments and blank lines are not code.
        wider = self.part_job.replace("|^Debayered16ReconReuse\\.", "|^Debayered16ReconReuse\\.|^ANewSoloClass\\.", 1)
        self.assertNotEqual(wider, self.part_job)
        self.assertFalse(_guard_flags(wider))
        self.assertFalse(_guard_flags(_insert_before(self.part_job, "$shards = @()", "# a comment")))
        self.assertFalse(_guard_flags(_insert_before(self.part_job, "$shards = @()", "")))
        # The shape of $testsPerShard is free here; test_the_workflow_uses_the_table_the_mirror_prices
        # holds the value itself at 12.
        self.assertFalse(_guard_flags(self.part_job.replace("$testsPerShard = 12", "$testsPerShard = 14", 1)))

    def test_a_step_that_moved_or_lost_its_loop_is_refused(self) -> None:
        for original, mutated in (
            (STEP_NAME, STEP_NAME + " renamed"),
            ("foreach ($shard in $myShards) {", "foreach ($shard in @($myShards)) {"),
        ):
            with self.subTest(original=original):
                self.assertTrue(_guard_flags(self.part_job.replace(original, mutated, 1)))

    # adversary r2 pass 6 -----------------------------------------------------------------------

    # Every character str.splitlines() breaks a line on besides LF/CR-LF, and a lone CR and a NUL.
    BREAK_CHARS = (" ", " ", "\x85", "\x0b", "\x0c", "\x1c", "\x1d", "\x1e", "\r", "\x00")
    ASSIGNMENT = "$myShards = @($shards | Where-Object { $partOf[$_.Name] -eq $part })"

    def test_a_line_break_powershell_does_not_read_cannot_hide_code_in_a_comment(self) -> None:
        # A1, the verdict's literal input: `# accepted comment<U+2028>$myShards = ...`. PowerShell reads
        # all of it as ONE comment, so the assignment never runs (zero shards); splitlines() saw two lines.
        line = "          " + self.ASSIGNMENT
        self.assertIn(line + "\n", self.part_job)
        for char in self.BREAK_CHARS:
            with self.subTest(char=f"U+{ord(char):04X}"):
                mutated = self.part_job.replace(line, "          # accepted comment" + char + line, 1)
                self.assertNotEqual(mutated, self.part_job)
                self.assertTrue(_guard_flags(mutated))

    def test_a_break_or_control_character_is_refused_on_every_code_line_and_at_its_end(self) -> None:
        self.assertFalse(_guard_flags(self.part_job))
        for index in self.code:
            line = self.lines[index]
            for char in (" ", " ", "\x85"):
                with self.subTest(line=line.strip()[:50], char=f"U+{ord(char):04X}"):
                    hidden = self.lines[:index] + ["          # accepted" + char + line] + self.lines[index + 1 :]
                    self.assertTrue(self._flags(hidden), "comment + separator + the line")
                    self.assertTrue(self._flags(self.lines[:index] + [line + char] + self.lines[index + 1 :]), "separator at the end")

    def test_every_character_splitlines_breaks_on_is_refused_and_does_not_split_here(self) -> None:
        # Differential, exact oracle: Python's own str.splitlines() over every code point.
        for code in range(0x110000):
            char = chr(code)
            if char in "\n\t":
                continue
            if len(("a" + char + "b").splitlines()) != 1:
                self.assertTrue(_unsafe_char(char), f"U+{code:04X} splits a line in Python and is not refused")
            if char != "\r":
                self.assertEqual(_ps_lines("a" + char + "b"), ["a" + char + "b"], f"U+{code:04X} split a line")
        self.assertEqual(_ps_lines("a\r\nb\nc\r"), ["a", "b", "c"])
        self.assertEqual(_ps_lines("a\rb"), ["a\rb"])

    def test_a_requires_directive_or_a_block_comment_is_not_a_comment(self) -> None:
        # A2: `#requires -PSEdition Desktop` stops the script under pwsh Core; `<#` hides whole lines.
        for label, new_line in (
            ("A2 the verdict's literal", "#requires -PSEdition Desktop"),
            ("upper case", "#REQUIRES -Version 99"),
            ("mixed case", "#Requires -Modules NoSuchModule"),
            ("a space after the hash is not a directive but a comment", None),
            ("no space after the hash", "#not-a-pinned-comment"),
            ("hash then tab", "#\trequires -PSEdition Desktop"),
            ("block comment opened", "<#"),
            ("block comment on one line", "<# hidden #>"),
            ("block comment after code", "$shards = @() <# hidden #>"),
        ):
            with self.subTest(label):
                if new_line is None:
                    self.assertFalse(_guard_flags(_insert_before(self.part_job, "$shards = @()", "# requires is only a word here")))
                    continue
                self.assertTrue(_guard_flags(_insert_before(self.part_job, "$shards = @()", new_line)))
        block = _insert_before(self.part_job, "$shards = @()", "<#")
        block = _insert_before(block, "& tools\\testing\\check-expected-failures.ps1", "#>")
        self.assertTrue(_guard_flags(block), "a block comment spanning the shard loop")

    def test_a_lone_hash_line_stays_a_comment(self) -> None:
        self.assertFalse(_guard_flags(_insert_before(self.part_job, "$shards = @()", "#")))


PWSH = shutil.which("pwsh")
# r2, adversary pass 4 A3/A4: the seeds price the work a part does outside its shards, measured as
# (job time - shard time). An early `return` in an owned step, a new step, or a sleep added to a
# shared step changes that work without touching a weight or a part reference, so the whole part job
# outside the pipeline step (pinned line by line in EXPECTED_STEP_BODY) is pinned by fingerprint:
# non-blank lines with their indentation, line comments dropped. A change here is a decision to
# re-measure the seeds when it adds work, then re-pin.
PART_JOB_SHA256 = "bdb9dc3368bb021e166225a9f1017868f84ef662f9231f0f0ef55016c4f96682"


def _part_job_fingerprint(part_job: str) -> str:
    lines = _ps_lines(part_job)
    try:
        first, _run, last = _step_span(lines)
    except ValueError as error:
        return f"MISSING: {error}"
    kept = [line.rstrip(" \t") for line in lines[:first] + lines[last + 1 :] if not _is_dropped(line.strip(" \t"))]
    return hashlib.sha256("\n".join(kept).encode("utf-8")).hexdigest()


PARITY_STEP ="      - name: Display parity (software GL required, never skipped)\n"
UPLOAD_NAME = "          name: windows-product-oracles-pipeline-crash-forensics-part-${{ matrix.part }}\n"


def _dispatch_guard_code(part_job: str) -> str:
    """The pipeline step's top-level run lines from `$partCount = ` up to the weight table: the dispatch guard."""
    lines = _ps_lines(part_job)
    first, run, last = _step_span(lines)
    body = [line[10:] for line in lines[run + 1 : last + 1] if line.startswith("          ")]
    start = next(i for i, line in enumerate(body) if line.startswith("$partCount = "))
    end = next(i for i, line in enumerate(body) if line.startswith("$weightTable = "))
    return "\n".join(body[start:end])


def _raw_matrix_values() -> list[str]:
    """Generated matrix texts: every number -1..12 in each spelling Actions could substitute, plus junk."""
    values: list[str] = []
    for number in range(-1, 13):
        values += [str(number), f"0{number}", f"{number}.0", f"{number}.4", f"+{number}", f" {number}", f"{number} ",
                   f"{number}\n", f"{number}e0", hex(number) if number >= 0 else str(number), f"{number:02d}"]
    values += ["", "true", "٤", "４", "4,0", "1_0", " 4"]
    return list(dict.fromkeys(values))


class PartDispatchGuardTests(unittest.TestCase):
    """PRODUCT-ORACLES-PART-TIMEOUT-HEADROOM-1 r2, adversary pass 3 A3: `part: [1, 2, 3, 4, '04']` (or 4.4)
    cast to [int] 4, so part 4 ran twice and part 5's shards never ran. The guard is run in pwsh on
    generated inputs and checked against an exact oracle: a job is accepted only when the raw matrix text
    is the canonical number of its own job index + 1 and the job total is the plan's part count."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.part_job = _workflow_job(_read_workflow(), "windows-product-oracles-part")
        cls.part_count = int(re.findall(r"(?m)^\s*\$partCount = (\d+)$", cls.part_job)[0])

    @unittest.skipUnless(PWSH, "pwsh is required to run the dispatch guard")
    def test_the_dispatch_guard_matches_the_exact_oracle_on_generated_inputs(self) -> None:
        cases = [
            {"raw": raw, "index": str(index), "total": str(total)}
            for raw in _raw_matrix_values()
            for index in range(0, self.part_count + 1)
            for total in (self.part_count - 1, self.part_count, self.part_count + 1)
        ]
        script = (
            "$ErrorActionPreference = 'Stop'\n"
            "$code = [IO.File]::ReadAllText($args[0])\n"
            "$cases = [IO.File]::ReadAllText($args[1]) | ConvertFrom-Json\n"
            "foreach ($case in $cases) {\n"
            "  $text = $code.Replace('${{ matrix.part }}', $case.raw).Replace('${{ strategy.job-index }}', $case.index).Replace('${{ strategy.job-total }}', $case.total)\n"
            "  try { $result = @(& ([scriptblock]::Create($text + \"`n`$part\"))); 'ACCEPT ' + [string]$result[-1] } catch { 'REFUSE' }\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory() as scratch:
            folder = Path(scratch)
            (folder / "guard.txt").write_text(_dispatch_guard_code(self.part_job), encoding="utf-8")
            (folder / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
            (folder / "run.ps1").write_text(script, encoding="utf-8")
            result = subprocess.run(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(folder / "run.ps1"),
                 str(folder / "guard.txt"), str(folder / "cases.json")],
                capture_output=True, text=True, encoding="utf-8", timeout=240,
            )
        self.assertEqual(result.returncode, 0, result.stderr)
        verdicts = result.stdout.splitlines()
        self.assertEqual(len(verdicts), len(cases), result.stdout[-2000:])
        wrong = []
        for case, verdict in zip(cases, verdicts):
            expected_part = int(case["index"]) + 1
            accepted = (
                int(case["total"]) == self.part_count
                and case["raw"] == str(expected_part)
                and 1 <= expected_part <= self.part_count
            )
            expected = f"ACCEPT {expected_part}" if accepted else "REFUSE"
            if verdict != expected:
                wrong.append((case, verdict, expected))
        self.assertEqual(wrong[:10], [], f"{len(wrong)} of {len(cases)} inputs disagree with the oracle")

    def test_the_guard_reads_the_raw_text_and_the_job_index(self) -> None:
        code = _dispatch_guard_code(self.part_job)
        self.assertNotIn("[int]'${{ matrix.part }}'", code)
        self.assertIn("-cnotmatch '^[1-9][0-9]*\\z'", code)
        self.assertIn("${{ strategy.job-index }}", code)


def _plan_code(part_job: str) -> str:
    """The pipeline step's run lines from `$testNames = ` to the shard-plan report: discovery, windows and coverage check."""
    lines = _ps_lines(part_job)
    _first, run, last = _step_span(lines)
    body = [line[10:] for line in lines[run + 1 : last + 1] if line.startswith("          ")]
    start = next(i for i, line in enumerate(body) if line.startswith("$testNames = "))
    end = next(i for i, line in enumerate(body) if line.startswith('Write-Output ("pipeline shard plan'))
    return "\n".join(body[start:end])


def _coverage_code(part_job: str) -> str:
    """The coverage check alone: the lines of _plan_code from `$shardedNames = `."""
    code = _plan_code(part_job)
    return code[code.index("$shardedNames = ") :]


class PipelineDiscoveryCaseTests(unittest.TestCase):
    """r13 (sol r12 blocker 1): the executable selects a test by exact case. `Sort-Object -Unique` and `Compare-Object` folded two
    names that differ only by case: one was never run. r19 (sol r18): such a pair is refused, by both names, because one of the
    two can be a comment; and every part cuts the same plan, whatever the culture of its runner."""

    # The runner's culture, and cultures that order I and i, aa, or ch and h differently from en-US.
    CULTURES = ("en-US", "tr-TR", "da-DK", "cs-CZ")
    # Runs the step's own planning lines over every row folder under every culture: one `culture|row|result` line each.
    PLAN_SCRIPT = (
        "param([string]$Root, [int]$Rows, [string]$Cultures)\n"
        "$code = [scriptblock]::Create([IO.File]::ReadAllText((Join-Path $Root 'code.txt')) + \"`n`$shards\")\n"
        "foreach ($culture in $Cultures.Split(',')) {\n"
        "  [Globalization.CultureInfo]::CurrentCulture = [Globalization.CultureInfo]::GetCultureInfo($culture)\n"
        "  for ($row = 0; $row -lt $Rows; $row++) {\n"
        "    Set-Location -LiteralPath (Join-Path $Root ('row{0:D2}' -f $row))\n"
        "    $result = try { 'PLAN ' + (@(& $code | ForEach-Object { $_.Name + '=' + $_.Filter }) -join ' ') } catch { \"REFUSED $($_.Exception.Message)\" }\n"
        "    \"$([Globalization.CultureInfo]::CurrentCulture.Name)|$row|$result\"\n"
        "  }\n"
        "}\n"
        "Set-Location -LiteralPath $Root\n"
    )

    @classmethod
    def setUpClass(cls) -> None:
        cls.part_job = _workflow_job(_read_workflow(), "windows-product-oracles-part")

    def _results(self, sources: list[str]) -> list[str]:
        """What the step makes of each source text (`PLAN ...` or `REFUSED ...`), after checking that no culture changes it."""
        files = {"code.txt": _plan_code(self.part_job)}
        files.update({f"row{number:02d}/tests/pipeline/test_row.cpp": source for number, source in enumerate(sources)})
        lines = self._run(self.PLAN_SCRIPT, files, [str(len(sources)), ",".join(self.CULTURES)])
        self.assertEqual(len(lines), len(sources) * len(self.CULTURES))
        by_culture = {culture: [] for culture in self.CULTURES}
        for line in lines:
            culture, _row, result = line.split("|", 2)
            by_culture[culture].append(result)
        for culture, results in by_culture.items():
            for number, (result, reference) in enumerate(zip(results, by_culture["en-US"], strict=True)):
                with self.subTest(culture=culture, source=sources[number][:120]):
                    self.assertEqual(result, reference)
        return by_culture["en-US"]

    def _mirrored(self, source: str) -> str:
        """The same for the mirror, in the same words."""
        with tempfile.TemporaryDirectory() as scratch:
            (Path(scratch) / "test_row.cpp").write_text(source, encoding="utf-8")
            try:
                names = plan.discover_test_names(Path(scratch))
            except ValueError as error:
                return f"REFUSED {error}"
        shards = plan.build_shards(names, _tests_per_shard(self.part_job), _solo_pattern(self.part_job))
        return "PLAN " + " ".join(f"{shard.name}={shard.filter}" for shard in shards)

    @staticmethod
    def _declared(names: list[str]) -> str:
        return "".join(f"TEST({name.replace('.', ', ')}) {{}}\n" for name in names)

    @staticmethod
    def _run(script: str, files: dict[str, str], arguments: list[str]) -> list[str]:
        with tempfile.TemporaryDirectory() as scratch:
            folder = Path(scratch)
            for name, content in files.items():
                target = folder / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(content, encoding="utf-8")
            (folder / "run.ps1").write_text(script, encoding="utf-8")
            result = subprocess.run(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(folder / "run.ps1"), str(folder), *arguments],
                capture_output=True, text=True, encoding="utf-8", timeout=240,
            )
        assert result.returncode == 0, result.stderr
        return result.stdout.splitlines()

    @staticmethod
    def _registries() -> list[list[str]]:
        rng = random.Random(20261222)
        solo = RAW_LEVELS_LOOK_ASSIST_SOLOS[0]
        fill = [f"CaseProbe.A{number:02d}" for number in range(11)]
        rows = [
            ["CaseProbe.Name", "CaseProbe.name"],  # sol's literal input (r12)
            [*fill[:6], "CaseProbe.I", "CaseProbe.i"],  # sol's literal input (r18)
            ["CaseProbe.Name", "caseprobe.Name", "CASEPROBE.NAME"],
            [solo, solo.lower(), solo.upper()],
            ["Shell.A", "Shell.A", "Shell.a"],
            ["Shell.A", "Shell.A"],  # declared twice: one test, as before
            [*fill, "CaseProbe.IB", "CaseProbe.ia"],  # no twins: tr-TR alone puts IB first, in the window of the 11
        ]
        # Half of the generated rows leave out the twins, so that both outcomes are common.
        for number in range(60):
            names: list[str] = []
            for _ in range(rng.randint(1, 30)):
                name = ".".join("".join(rng.choice("aAbBcChHiI19_") for _ in range(rng.randint(1, 4))) for _ in range(2))
                if number % 2 == 0 and name not in names and name.lower() in {other.lower() for other in names}:
                    continue
                names.append(name)
                if number % 2 == 1 and rng.random() < 0.3:
                    names.append("".join(rng.choice((char.lower(), char.upper())) for char in name))
            rows.append(names)
        return rows

    def _check(self, sources: list[str], found: list[list[str]]) -> tuple[int, int]:
        """Exact oracle, `found` being the names each source holds: a registry with case twins is refused by two of their names,
        and any other is planned with every name once. The mirror says the same. Returns the counts of both outcomes."""
        planned = refused = 0
        for source, names, result in zip(sources, found, self._results(sources), strict=True):
            with self.subTest(source=source[:120]):
                if len({name.lower() for name in names}) < len(set(names)):
                    refused += 1
                    match = re.fullmatch(r"REFUSED pipeline test names differ only by letter case: (\S+) and (\S+)", result)
                    self.assertIsNotNone(match, result)
                    pair = set(match.groups())
                    self.assertEqual((len(pair), len({name.lower() for name in pair})), (2, 1), result)
                    self.assertLessEqual(pair, set(names))
                else:
                    planned += 1
                    self.assertTrue(result.startswith("PLAN "), result)
                    self.assertEqual(sorted(name for entry in result.split(" ")[1:] for name in entry.split("=", 1)[1].split(":")), sorted(set(names)))
                mirrored = self._mirrored(source)
                self.assertEqual(mirrored.split(" ", 1)[0], result.split(" ", 1)[0])
                if os.name == "nt":  # the step runs on windows-latest; the collation data is the host's
                    self.assertEqual(mirrored, result)
        return planned, refused

    @unittest.skipUnless(PWSH, "pwsh is required to run the workflow's discovery")
    def test_case_twins_are_refused_and_every_other_registry_has_one_plan_in_every_culture(self) -> None:
        registries = self._registries()
        planned, refused = self._check([self._declared(names) for names in registries], registries)
        self.assertGreater(min(planned, refused), 20)

    @unittest.skipUnless(PWSH, "pwsh is required to run the workflow's discovery")
    def test_a_comment_that_misspells_a_test_name_by_case_is_refused(self) -> None:
        # sol r18 blocker 2: discovery reads comments too, so the comment's name was planned as a test that does not exist.
        found = ["CaseProbe.Name", "CaseProbe.name"]
        test = "TEST(CaseProbe, Name) {}\n"
        sources = [test + "// TEST(CaseProbe, name)\n", "// TEST(CaseProbe, name)\n" + test, test + "/* TEST_F(CaseProbe, name) */\n"]
        self.assertEqual(self._check(sources, [found] * len(sources)), (0, len(sources)))

    @unittest.skipUnless(PWSH and os.name == "nt", "the step's sort order is pinned on Windows, where it runs")
    def test_the_real_registry_is_cut_as_the_mirror_cuts_it(self) -> None:
        shards = plan.build_shards(plan.discover_test_names(), _tests_per_shard(self.part_job), _solo_pattern(self.part_job))
        for culture in ("en-US", "tr-TR"):
            with self.subTest(culture=culture):
                lines = self._run(
                    "param([string]$Root, [string]$Repo, [string]$Culture)\nSet-Location -LiteralPath $Repo\n"
                    "[Globalization.CultureInfo]::CurrentCulture = [Globalization.CultureInfo]::GetCultureInfo($Culture)\n"
                    "$code = [scriptblock]::Create([IO.File]::ReadAllText((Join-Path $Root 'code.txt')) + \"`n`$shards\")\n"
                    "& $code | ForEach-Object { $_.Name + '=' + $_.Filter }\n",
                    {"code.txt": _plan_code(self.part_job)}, [str(plan.REPO_ROOT), culture],
                )
                self.assertEqual(lines, [f"{shard.name}={shard.filter}" for shard in shards])

    @unittest.skipUnless(PWSH, "pwsh is required to run the workflow's coverage check")
    def test_the_coverage_check_compares_names_by_exact_case(self) -> None:
        # Exact oracle: accepted iff the sharded names are the discovered names, each exactly once, compared as Python compares them.
        rng = random.Random(1126)
        pool = ["S.Foo", "S.foo", "s.Foo", "S.Bar", "S.BAR", "T.x"]
        cases = [(["S.Foo", "S.foo"], ["S.Foo", "S.foo"]), (["S.Foo", "S.foo"], ["S.Foo", "S.Foo"]), (["S.Foo"], ["S.foo"])]
        for _ in range(300):
            names = rng.sample(pool, rng.randint(1, len(pool)))
            sharded = rng.sample(names, len(names))
            if rng.random() < 0.6:
                sharded[rng.randrange(len(sharded))] = rng.choice(pool)
            if rng.random() < 0.2:
                sharded.append(rng.choice(pool))
            cases.append((names, sharded))
        lines = self._run(
            "param([string]$Root)\n"
            "$code = [scriptblock]::Create([IO.File]::ReadAllText((Join-Path $Root 'code.txt')))\n"
            "foreach ($case in [IO.File]::ReadAllLines((Join-Path $Root 'cases.txt'))) {\n"
            "  $testNames = @($case.Split('|')[0].Split(':')); $shards = @(@{ Filter = $case.Split('|')[1] })\n"
            "  try { & $code; 'ACCEPT' } catch { 'REFUSE' }\n"
            "}\n",
            {"code.txt": _coverage_code(self.part_job), "cases.txt": "\n".join(":".join(names) + "|" + ":".join(sharded) for names, sharded in cases)}, [],
        )
        expected = ["ACCEPT" if sorted(names) == sorted(sharded) else "REFUSE" for names, sharded in cases]
        wrong = [(case, got) for case, got, want in zip(cases, lines, expected) if got != want]
        self.assertEqual(len(lines), len(cases))
        self.assertEqual(wrong[:5], [], f"{len(wrong)} of {len(cases)} cases disagree with the oracle")
        self.assertGreater(min(expected.count("ACCEPT"), expected.count("REFUSE")), 50)


class PartJobStructureTests(unittest.TestCase):
    """r2, adversary pass 3 A1 and A2: owned work and the part-naming lines are found by YAML value and position."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.part_job = _workflow_job(_read_workflow(), "windows-product-oracles-part")
        cls.part_count = int(re.findall(r"(?m)^\s*\$partCount = (\d+)$", cls.part_job)[0])

    def _refused(self, job: str) -> bool:
        return (
            plan.once_per_run_owners(job) != plan.ONCE_PER_RUN_OWNERS
            or plan.stray_matrix_part_lines(job, self.part_count) != []
        )

    def test_the_real_job_is_accepted(self) -> None:
        self.assertFalse(self._refused(self.part_job))

    def _parity_step(self) -> str:
        start = self.part_job.index(PARITY_STEP)
        end = self.part_job.index("      - name: Upload pipeline crash forensics\n")
        return self.part_job[start:end]

    def test_a_quoted_or_renamed_copy_of_an_owned_step_is_refused(self) -> None:
        # pass 3 A1: the copy's YAML name equals the original's, and its `if:` names no part.
        step = self._parity_step()
        ungated = step.replace("&& matrix.part == 2", "", 1)
        upload = "      - name: Upload pipeline crash forensics\n"
        for label, copy in (
            ("double-quoted", ungated.replace(PARITY_STEP, '      - name: "Display parity (software GL required, never skipped)"\n', 1)),
            ("single-quoted", ungated.replace(PARITY_STEP, "      - name: 'Display parity (software GL required, never skipped)'\n", 1)),
            ("trailing comment", ungated.replace(PARITY_STEP, PARITY_STEP.rstrip("\n") + "  # copy\n", 1)),
            ("renamed", ungated.replace(PARITY_STEP, "      - name: Display parity again\n", 1)),
            ("lowercase env", ungated.replace(PARITY_STEP, "      - name: Parity copy\n", 1).replace(
                "MLVAPP_REQUIRE_DISPLAY_PARITY_GL", "mlvapp_require_display_parity_gl")),
        ):
            with self.subTest(copy=label):
                self.assertTrue(self._refused(self.part_job.replace(upload, copy + upload, 1)))
        for label, original, copy in (
            ("provenance gate", "          & tools\\profiling\\test-gui-smoke-screenshot-provenance.ps1\n",
             "      - name: Extra\n        run: |\n          & tools/profiling/TEST-gui-smoke-screenshot-provenance.ps1\n"),
            ("color scan", "          & tools\\profiling\\test-gui-smoke-color-artifact-scan.ps1\n",
             "      - name: Extra\n        run: |\n          & tools\\profiling\\test-gui-smoke-color-artifact-scan.ps1\n"),
            ("console golden", "          & \"tests\\build-ci-console\\release\\console_tests.exe\" --check-golden\n",
             "      - name: Extra\n        run: |\n          & \"tests\\build-ci-console\\release\\console_tests.exe\" --check-golden\n"),
            ("console build", "          & \"$env:QT_ROOT_DIR\\bin\\qmake.exe\" \"..\\console\\console_tests.pro\"\n",
             "      - name: Extra\n        run: |\n          & \"$env:QT_ROOT_DIR\\bin\\qmake.exe\" \"..\\console\\console_tests.pro\"\n"),
        ):
            with self.subTest(work=label):
                self.assertIn(original, self.part_job)
                self.assertTrue(self._refused(self.part_job.replace(upload, copy + upload, 1)))

    def test_the_part_naming_lines_count_only_at_their_yaml_position(self) -> None:
        # pass 3 A2: the real job and artifact names lose the part; copies sit in an unused env scalar.
        job_name = f"    name: Windows Product Oracles part ${{{{ matrix.part }}}}/{self.part_count}\n"
        self.assertIn(job_name, self.part_job)
        self.assertIn(UPLOAD_NAME, self.part_job)
        hidden = (
            "      ORACLE_UNUSED: |\n"
            f"        {job_name.strip()}\n"
            f"          {UPLOAD_NAME.strip()}\n"
        )
        env_anchor = "    env:\n      QT_VERSION: 6.10.2\n"
        self.assertIn(env_anchor, self.part_job)
        mutated = (
            self.part_job.replace(job_name, "    name: Windows Product Oracles part\n", 1)
            .replace(UPLOAD_NAME, "          name: windows-product-oracles-pipeline-crash-forensics-shared\n", 1)
            .replace(env_anchor, env_anchor + hidden, 1)
        )
        self.assertTrue(self._refused(mutated))
        for label, job in (
            ("job name only", self.part_job.replace(job_name, "    name: Windows Product Oracles part\n", 1).replace(env_anchor, env_anchor + hidden, 1)),
            ("artifact only", self.part_job.replace(UPLOAD_NAME, "          name: shared\n", 1).replace(env_anchor, env_anchor + hidden, 1)),
            ("job name moved down", self.part_job.replace(job_name, "", 1).replace("    runs-on: windows-latest\n", "    runs-on: windows-latest\n" + job_name, 1)),
            ("artifact name under path", self.part_job.replace(UPLOAD_NAME, "          name: shared\n", 1).replace(
                "          path: |\n", "          path: |\n            " + UPLOAD_NAME.strip() + "\n", 1)),
            ("guard line nested", self.part_job.replace(
                "          $partText = '${{ matrix.part }}'\n",
                "          if ($true) {\n            $partText = '${{ matrix.part }}'\n          }\n", 1)),
        ):
            with self.subTest(case=label):
                self.assertNotEqual(job, self.part_job)
                self.assertTrue(self._refused(job))

    def test_parts_over_budget_reads_an_iterator_once(self) -> None:
        # pass 3 A4: validation consumed the iterator, so the over-budget part went unreported.
        self.assertEqual(parts_over_budget(iter([PART_BUDGET_SECONDS * 1000 + 1])), [1])
        # pass 4 A8: a mapping was read as its keys, so {1: over budget} priced part 1 at 1 ms.
        for bad in ({1: PART_BUDGET_SECONDS * 1000 + 1}, {PART_BUDGET_SECONDS * 1000 + 1}, "1"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                parts_over_budget(bad)

        # pass 5 A4: an int subclass answering `>` its own way is still priced by its value.
        class NeverGreater(int):
            def __gt__(self, other: object) -> bool:
                return False

        self.assertEqual(parts_over_budget([NeverGreater(PART_BUDGET_SECONDS * 1000 + 1)]), [1])

    def test_parts_over_budget_ignores_an_overridden_int_conversion(self) -> None:
        # sol r1b B2: int() calls a subclass's own __int__, so an __int__ returning 0 priced a stored
        # 1,560,001 ms as 0 and the over-budget part went unreported ([] instead of [1]).
        class UnderpricedMillis(int):
            def __int__(self) -> int:
                return 0

        self.assertEqual(parts_over_budget([UnderpricedMillis(PART_BUDGET_SECONDS * 1000 + 1)]), [1])

    def test_parts_over_budget_matches_an_exact_oracle_on_generated_loads(self) -> None:
        # Differential property test (FIX-ROUND-CLASS-SWEEP-1 item 4): generated loads around the budget,
        # some wrapped in subclasses whose every conversion and comparison hook lies, against an exact
        # Fraction oracle over the stored values. Any hook the helper trusts shows up as a mismatch.
        budget = PART_BUDGET_SECONDS * 1000

        def liar(name: str, answer: object) -> type:
            hooks = ("__int__", "__index__", "__gt__", "__lt__", "__ge__", "__le__", "__eq__", "__ne__", "__float__")
            return type(name, (int,), {hook: (lambda self, *args, _a=answer: _a) for hook in hooks})

        liars = (liar("SaysZero", 0), liar("SaysHuge", 2**62), liar("SaysFalse", False), liar("SaysTrue", True))
        rng = random.Random(20261205)
        for case in range(400):
            count = rng.randint(1, 7)
            stored = [rng.choice((budget - 1, budget, budget + 1, 0, plan.MAX_MILLIS, rng.randint(0, plan.MAX_MILLIS)))
                      for _ in range(count)]
            loads = [rng.choice(liars)(value) if rng.random() < 0.5 else value for value in stored]
            expected = [part for part, value in enumerate(stored, start=1) if Fraction(value) > Fraction(budget)]
            with self.subTest(case=case, stored=stored):
                self.assertEqual(parts_over_budget(loads), expected)

    def test_a_comment_inside_a_keyed_block_is_not_a_child(self) -> None:
        # pass 5 A2: a nine-space comment right under `with:` or `run: |` refused the real job.
        for anchor in ("        with:\n          name: windows-product-oracles", "        run: |\n          $env:PATH"):
            key, child = anchor.split("\n", 1)
            self.assertIn(anchor, self.part_job)
            with self.subTest(anchor=key):
                job = self.part_job.replace(anchor, key + "\n         # note\n" + child, 1)
                self.assertNotEqual(job, self.part_job)
                self.assertFalse(self._refused(job))

    def _upload_step(self) -> str:
        start = self.part_job.index("      - name: Upload pipeline crash forensics\n")
        return self.part_job[start:]

    def test_pass_four_inputs_are_refused_by_the_readers(self) -> None:
        upload = self._upload_step()
        tail = upload[upload.index("        with:\n") :]
        paths = [line.strip() for line in tail.split("\n") if line.strip().startswith("${{ runner.temp }}")]
        # A1: `with:` children at 9 spaces put the `path: |` content at the 10-space key depth.
        moved = (
            "        env:\n         ORACLE_NOTE: |\n          path: |\n"
            "        with:\n         name: shared\n         if-no-files-found: ignore\n         path: |\n"
            + "".join(f"          {path}\n" for path in paths)
            + "          " + UPLOAD_NAME.strip() + "\n"
        )
        # A2: a quoted, commented duplicate name; a `.\` path segment; two invocations on one line.
        provenance = "          & tools\\profiling\\test-gui-smoke-screenshot-provenance.ps1\n"
        first_step = "      - name: Test screenshot fresh-render provenance gate\n"
        for label, job in (
            ("A1 with children at 9 spaces", self.part_job.replace(tail, moved, 1)),
            ("A1 pipeline lines under a later env scalar", self.part_job.replace(
                "          $partText = '${{ matrix.part }}'\n", "", 1).replace(
                PARITY_STEP, "        env:\n         NOTE: |\n          $partText = '${{ matrix.part }}'\n" + PARITY_STEP, 1)),
            ("A2 quoted name with a comment", self.part_job.replace(first_step, (
                '      - name: "Test screenshot fresh-render provenance gate" # duplicate\n'
                "        if: needs.protected-check-route.outputs.product == 'true'\n"
                "        run: |\n          & tools\\profiling\\.\\test-gui-smoke-screenshot-provenance.ps1\n"
            ) + first_step, 1)),
            ("A2 two invocations on one line", self.part_job.replace(
                provenance, provenance.rstrip("\n") + "; " + provenance.strip() + "\n", 1)),
            ("A7 quoted owner name with a comment", self.part_job.replace(
                PARITY_STEP, '      - name: "Display parity (software GL required, never skipped)" # keep\n', 1)),
        ):
            with self.subTest(case=label):
                self.assertNotEqual(job, self.part_job)
                self.assertTrue(self._refused(job) or _part_job_fingerprint(job) != PART_JOB_SHA256)
                if not label.startswith("A7"):
                    self.assertTrue(self._refused(job), "the plan readers themselves refuse it")
        # A7: a quoted, commented owner name is the same step name.
        self.assertEqual(plan._yaml_scalar('"Display parity (software GL required, never skipped)" # keep'),
                         "Display parity (software GL required, never skipped)")

    def test_the_part_job_outside_the_pinned_step_is_pinned(self) -> None:
        # pass 4 A3, A4: an early `return` in an owned step, or a new step that sleeps on every part,
        # changes what a part does without touching a part reference or a weight.
        self.assertEqual(_part_job_fingerprint(self.part_job), PART_JOB_SHA256, (
            "the Windows Product Oracles part job changed outside the pinned pipeline step. If the change "
            "adds work to a part, re-measure the seeds in tools/testing/pipeline_test_weights.json (the "
            "command is above the job's timeout-minutes), then set PART_JOB_SHA256 to the value shown"
        ))
        run_line = "        run: |\n"
        parity_run = self.part_job.index(run_line, self.part_job.index(PARITY_STEP)) + len(run_line)
        for label, job in (
            ("A3 early return in parity", self.part_job[:parity_run] + "          return\n" + self.part_job[parity_run:]),
            ("A4 a new step on every part", self.part_job.replace(PARITY_STEP, (
                "      - name: Extra runner wait\n"
                "        if: needs.protected-check-route.outputs.product == 'true'\n"
                "        run: Start-Sleep -Seconds 330\n"
            ) + PARITY_STEP, 1)),
            ("sleep in a shared step", self.part_job.replace(
                "          python -m pip check\n", "          python -m pip check\n          Start-Sleep 330\n", 1)),
        ):
            with self.subTest(case=label):
                self.assertNotEqual(job, self.part_job)
                self.assertNotEqual(_part_job_fingerprint(job), PART_JOB_SHA256)
        # A comment or a blank line alone does not move the pin.
        commented = self.part_job.replace(PARITY_STEP, "      # a note\n\n" + PARITY_STEP, 1)
        self.assertEqual(_part_job_fingerprint(commented), _part_job_fingerprint(self.part_job))


# CI-ORACLE-PART-SEEDS-HEAD-SKEW-1: on pull_request the part job runs the merge ref's workflow against a
# checkout of the PR head (EXPECTED_ROUTE_HEAD), so a head older than #1004 (5373a3de, 3 parts -> 5) reads
# a 3-entry seed table under `$partCount = 5`. PR 999 run 47540902733 job 145741214778 and PR 1016 run
# 47540713892 threw "pipeline part seeds must have one entry per part (seeds=3 parts=5)". A table with
# fewer seeds than parts (at least one) is extended with its last seed, the rule #1004 itself applied
# (parts 4 and 5 carry what part 3 carries), so that 3-entry table prices exactly the 5-entry one.
FIVE_PARTS_COMMIT = "5373a3dee72d0fa234d365b6ce7b3da3de3212d6"
SEEDS_BEFORE_FIVE_PARTS = [847515, 622750, 379445]  # FIVE_PARTS_COMMIT^:tools/testing/pipeline_test_weights.json


def _seed_read_code(part_job: str) -> str:
    """The pipeline step's top-level run lines from `$weightTable = ` up to `$defaultTestMillis = `: the seed read."""
    lines = _ps_lines(part_job)
    _first, run, last = _step_span(lines)
    body = [line[10:] for line in lines[run + 1 : last + 1] if line.startswith("          ")]
    start = next(i for i, line in enumerate(body) if line.startswith("$weightTable = "))
    end = next(i for i, line in enumerate(body) if line.startswith("$defaultTestMillis = "))
    return "\n".join(body[start:end])


_DROP = object()


def _table_text(seeds: object, drop_seeds: bool = False, **fields: object) -> str:
    """The live weight table with its partSeedMillis replaced (or removed) and any other field set, as JSON text.

    A field set to _DROP is removed; `test_weight=<n>` sets one listed test's weight.
    """
    table = json.loads(plan.WEIGHTS_PATH.read_text(encoding="utf-8"))
    if drop_seeds:
        del table["partSeedMillis"]
    else:
        table["partSeedMillis"] = seeds
    if "test_weight" in fields:
        table["testMillis"][next(iter(table["testMillis"]))] = fields.pop("test_weight")
    for key, value in fields.items():
        if value is _DROP:
            del table[key]
        else:
            table[key] = value
    return json.dumps(table, indent=1)


def _pre_split_bytes() -> str | None:
    """The exact weight table one commit before #1004, or None when the history is not available."""
    git = shutil.which("git")
    if not git:
        return None
    result = subprocess.run(
        [git, "-C", str(plan.REPO_ROOT), "show", f"{FIVE_PARTS_COMMIT}^:tools/testing/pipeline_test_weights.json"],
        capture_output=True, text=True, encoding="utf-8", timeout=60,
    )
    return result.stdout if result.returncode == 0 else None


class PartSeedHeadSkewTests(unittest.TestCase):
    """An older head's seed table does not fail the part plan; the plan's checks for the current shape stay."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.part_job = _workflow_job(_read_workflow(), "windows-product-oracles-part")
        cls.part_count = int(re.findall(r"(?m)^\s*\$partCount = (\d+)$", cls.part_job)[0])
        cls.weights = plan.load_weights()
        cls.shards = plan.build_shards(plan.discover_test_names(), _tests_per_shard(cls.part_job), _solo_pattern(cls.part_job))

    def test_a_three_seed_table_is_padded_with_its_last_seed_and_prices_the_five_part_plan(self) -> None:
        self.assertEqual(self.part_count, 8)
        self.assertEqual(
            self.weights["partSeedMillis"],
            SEEDS_BEFORE_FIVE_PARTS + [SEEDS_BEFORE_FIVE_PARTS[-1]] * (self.part_count - len(SEEDS_BEFORE_FIVE_PARTS)),
        )
        older = plan.load_weights_from_text(_table_text(SEEDS_BEFORE_FIVE_PARTS))
        self.assertEqual(plan.part_seeds(older, self.part_count), self.weights["partSeedMillis"])
        self.assertEqual(
            plan.assign_parts(self.shards, older, self.part_count),
            plan.assign_parts(self.shards, self.weights, self.part_count),
        )

    def test_the_exact_table_before_the_split_plans_as_it_does_with_every_seed_written_out(self) -> None:
        # CI-FLAKE-PIPELINE-SHARD-EXACT69-BUDGET-1: this compared the older table's plan with the current table's, so no test weight
        # could ever be refitted. What the padding promises is about the seeds: the same table, seeds padded or written out, is one plan.
        text = _pre_split_bytes()
        if text is None:
            self.skipTest(f"git history with {FIVE_PARTS_COMMIT}^ is not available")
        older = plan.load_weights_from_text(text)
        self.assertEqual(older["partSeedMillis"], SEEDS_BEFORE_FIVE_PARTS)
        self.assertEqual(plan.part_seeds(older, self.part_count), self.weights["partSeedMillis"])
        padded_part_of, padded_load = plan.assign_parts(self.shards, older, self.part_count)
        self.assertEqual(
            (padded_part_of, padded_load),
            plan.assign_parts(self.shards, dict(older, partSeedMillis=self.weights["partSeedMillis"]), self.part_count),
        )
        # A head that still carries the older table runs every shard, on every part, inside the budget.
        self.assertEqual(set(padded_part_of), {shard.name for shard in self.shards})
        self.assertEqual(set(padded_part_of.values()), set(range(1, self.part_count + 1)))
        self.assertEqual(parts_over_budget(padded_load), [])

    def test_a_table_with_no_seed_too_many_seeds_or_a_negative_seed_is_still_refused(self) -> None:
        base = {"defaultTestMillis": 1, "testMillis": {}}
        for seeds in ([], [1] * (self.part_count + 1), [1, -1, 3], [1, 2.5, 3], [1, True, 3], ["7"], [1, 2**63, 3], [2**63 - 1], [1, plan.MAX_MILLIS + 1, 3], 5, None):
            with self.subTest(seeds=seeds), self.assertRaises(ValueError):
                plan.part_seeds(dict(base, partSeedMillis=seeds), self.part_count)
            with self.subTest(seeds=seeds, via="assign_parts"), self.assertRaises(ValueError):
                plan.assign_parts(self.shards, dict(base, partSeedMillis=seeds), self.part_count)
        for seeds in ([], [1, -1, 3]):
            with self.subTest(seeds=seeds, via="load"), self.assertRaises(ValueError):
                plan.load_weights_from_text(_table_text(seeds))
        # The rows the five-part table already had keep their plan: a full table is used as it is.
        self.assertEqual(plan.part_seeds(self.weights, self.part_count), self.weights["partSeedMillis"])
        self.assertEqual(plan.part_seeds(dict(base, partSeedMillis=[7]), 3), [7, 7, 7])

    @unittest.skipUnless(PWSH, "pwsh is required to run the workflow's seed read")
    def test_the_workflow_seed_read_matches_the_mirror_on_every_row(self) -> None:
        # Each row runs the workflow's own lines (from `$weightTable = ` up to `$defaultTestMillis = `) in
        # pwsh over a weight table holding those seeds, and compares with plan.part_seeds.
        cap = plan.MAX_MILLIS
        int64_max = 2**63 - 1
        # (label, table text, does the workflow accept it)
        rows: list[tuple[str, str, bool]] = [
            ("three seeds, the exact table before #1004", _pre_split_bytes() or _table_text(SEEDS_BEFORE_FIVE_PARTS), True),
            ("three seeds before CI-TESTS-WALL-TIME-1", _table_text([1010000, 630000, 330000]), True),
            ("the live five seeds", plan.WEIGHTS_PATH.read_text(encoding="utf-8"), True),
            ("one seed", _table_text([379445]), True),
            ("four seeds", _table_text([4, 3, 2, 1]), True),
            ("one seed at the job cap", _table_text([cap]), True),
            ("a test weight at the job cap", _table_text([1, 2, 3], test_weight=cap), True),
            ("zero seeds", _table_text([]), False),
            ("six seeds", _table_text([1, 2, 3, 4, 5, 6]), True),
            ("nine seeds", _table_text([1, 2, 3, 4, 5, 6, 7, 8, 9]), False),
            ("a negative seed", _table_text([847515, -1, 379445]), False),
            ("a fractional seed", _table_text([847515, 622750.5, 379445]), False),
            ("a string seed", _table_text([847515, "622750", 379445]), False),
            ("a boolean seed", _table_text([847515, True, 379445]), False),
            ("a null seed", _table_text([847515, None, 379445]), False),
            ("a nested list", _table_text([[847515, 622750, 379445]]), False),
            ("a seed past Int64", _table_text([847515, 2**63, 379445]), False),
            ("a scalar, not a list", _table_text(379445), False),
            ("no partSeedMillis key", _table_text(None, drop_seeds=True), False),
            # adversary-348e3eed.json A1: one Int64.MaxValue seed, padded, overflowed the part loads to Double
            # and every shard landed on part 1. Every number the loads add up is capped at the job cap.
            ("adversary A1: one Int64-max seed", _table_text([int64_max]), False),
            ("five Int64-max seeds", _table_text([int64_max] * 5), False),
            ("a seed one past the job cap", _table_text([1, cap + 1, 3]), False),
            ("a test weight one past the job cap", _table_text([1, 2, 3], test_weight=cap + 1), False),
            ("an Int64-max test weight", _table_text([1, 2, 3], test_weight=int64_max), False),
            ("a negative test weight", _table_text([1, 2, 3], test_weight=-1), False),
            ("a string test weight", _table_text([1, 2, 3], test_weight="3000"), False),
            ("an Int64-max default", _table_text([1, 2, 3], defaultTestMillis=int64_max), False),
            ("a fractional default", _table_text([1, 2, 3], defaultTestMillis=0.5), False),
            ("no defaultTestMillis", _table_text([1, 2, 3], defaultTestMillis=_DROP), False),
            ("testMillis a list", _table_text([1, 2, 3], testMillis=[]), False),
            ("no testMillis", _table_text([1, 2, 3], testMillis=_DROP), False),
            # adversary-ff1c7b97.json A1: a test named `Values` made `.Values` read that one weight, so the
            # Int64-max weights beside it were never checked and the part loads overflowed to Double.
            ("adversary A1: a test named Values hides the other weights", _table_text(
                [7], defaultTestMillis=717,
                testMillis={"Values": 0, "Shell.A": int64_max, "Shell.B": int64_max}), False),
            ("a test named Keys or Count", _table_text([7], testMillis={"Keys": 1, "Count": 2, "Shell.A": cap + 1}), False),
            # adversary-ff1c7b97.json A2: an array default was flattened into the checked list.
            ("adversary A2: an empty-list default", _table_text([7], defaultTestMillis=[]), False),
            ("adversary A2: a one-item-list default", _table_text([7], defaultTestMillis=[1]), False),
        ]
        script = (
            "$code = [IO.File]::ReadAllText($args[0])\n"
            "foreach ($dir in [IO.File]::ReadAllLines($args[1])) {\n"
            "  Set-Location -LiteralPath $dir\n"
            "  try {\n"
            "    $out = @(& ([scriptblock]::Create(\"`$partCount = \" + $args[2] + \"`n\" + $code + \"`n'SEEDS ' + (`$partLoad -join ',')\")))\n"
            "    'ACCEPT ' + ($out -join ' | ')\n"
            "  } catch { 'REFUSE' }\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory() as scratch:
            folder = Path(scratch)
            dirs = []
            for number, (_label, text, _accepted) in enumerate(rows):
                table = folder / f"row{number}" / "tools" / "testing" / "pipeline_test_weights.json"
                table.parent.mkdir(parents=True)
                table.write_text(text, encoding="utf-8")
                dirs.append(str(folder / f"row{number}"))
            (folder / "seed-read.txt").write_text(_seed_read_code(self.part_job), encoding="utf-8")
            (folder / "dirs.txt").write_text("\n".join(dirs), encoding="utf-8")
            (folder / "run.ps1").write_text(script, encoding="utf-8")
            result = subprocess.run(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(folder / "run.ps1"),
                 str(folder / "seed-read.txt"), str(folder / "dirs.txt"), str(self.part_count)],
                capture_output=True, text=True, encoding="utf-8", timeout=240,
            )
        self.assertEqual(result.returncode, 0, result.stderr)
        verdicts = result.stdout.splitlines()
        self.assertEqual(len(verdicts), len(rows), result.stdout[-2000:])
        for (label, text, accepted), verdict in zip(rows, verdicts):
            with self.subTest(row=label):
                # The mirror's oracle: the loader the budget tests use, then the seed rule.
                try:
                    seeds = plan.part_seeds(plan.load_weights_from_text(text), self.part_count)
                except ValueError:
                    self.assertFalse(accepted, "the mirror refuses a row the test expects accepted")
                    self.assertEqual(verdict, "REFUSE")
                    continue
                self.assertTrue(accepted, "the mirror accepts a row the test expects refused")
                given = len(json.loads(text)["partSeedMillis"])
                padded = [f"pipeline part seeds padded seeds={given} parts={self.part_count}"] if given < self.part_count else []
                expected = "ACCEPT " + " | ".join(padded + ["SEEDS " + ",".join(str(seed) for seed in seeds)])
                self.assertEqual(verdict, expected)


# CI-ORACLE-PART-SEEDS-HEAD-SKEW-1 r2: GitHub reads a scalar that holds `${{ }}` as ONE expression,
# format('<literal>', <expr0>, <expr1>, ...) with `'` written `''`, `{` and `}` doubled and `{n}` where each
# expression stood, and refuses the whole workflow file when that expression is over 21000 characters. PR 1017
# head 54cb65f7 grew the pipeline step's body to 21596 characters (21962 as the expression) and run 47549835310
# said "Invalid workflow file: (Line: 738, Col: 14): Exceeded max expression length 21000". A refused file starts
# no job, so no pull_request Tests run was created at all and nothing else here could see it.
MAX_EXPRESSION_LENGTH = 21000
EXPRESSION_OPEN = "${{"
EXPRESSION_CLOSE = "}}"
# r3 (adversary-ff1c7b97.json A3-A5): every scalar is measured, not only `key: |` blocks: plain, '...' and "..."
# values (over several lines too), quoted keys, sequence items, an indentation indicator and keep chomping. An
# expression ends at the first `}}` outside an Actions '...' string, a scalar that is one expression and nothing
# else is that expression (no format() around it), and lengths are UTF-16 code units, which GitHub's .NET counts.
_KEY_VALUE = re.compile(
    r"""(?P<key>"(?:[^"\\]|\\.)*"|'(?:[^']|'')*'|[^\s'"#{}\[\],|>&*!%@`][^#]*?)[ \t]*:(?:[ \t]+(?P<value>.*)|[ \t]*)$"""
)
_BLOCK_HEADER = re.compile(r"^[|>](?:(?P<i1>[1-9])(?P<c1>[-+])?|(?P<c2>[-+])(?P<i2>[1-9])?)?[ \t]*(?:#.*)?$")
# Anchors and tags in front of a node; a line that holds only them (`key: &a`) leaves the value to the next line.
_NODE_PROPERTIES = re.compile(r"^(?:[&!]\S*(?:[ \t]+|$))+")
_DOUBLE_QUOTED_ESCAPES = {
    "0": "\0", "a": "\a", "b": "\b", "t": "\t", "\t": "\t", "n": "\n", "v": "\v", "f": "\f", "r": "\r",
    "e": "\x1b", " ": " ", '"': '"', "/": "/", "\\": "\\", "N": "\x85", "_": "\xa0", "L": " ", "P": " ",
}


def _utf16_length(text: str) -> int:
    return len(text.encode("utf-16-le")) // 2


def _indent(line: str) -> int:
    return len(line) - len(line.lstrip(" "))


def _fold(pieces: list[str], escapes: bool) -> str:
    """YAML flow folding: a line break between text is one space, each empty line one newline."""
    result = pieces[0]
    pending = 0
    for number, piece in enumerate(pieces[1:], 1):
        last = number == len(pieces) - 1
        trailing = len(result) - len(result.rstrip("\\"))
        if escapes and pending == 0 and trailing % 2 == 1:
            result = result[:-1] + piece.lstrip(" \t")  # an escaped line break joins with nothing
            continue
        text = piece.lstrip(" \t") if last else piece.strip(" \t")
        if not text and not last:
            pending += 1
            continue
        result = result.rstrip(" \t") + ("\n" * pending if pending else " ") + text
        pending = 0
    return result


def _unescape(raw: str) -> str:
    out: list[str] = []
    index = 0
    while index < len(raw):
        char = raw[index]
        if char != "\\":
            out.append(char)
            index += 1
            continue
        code = raw[index + 1 : index + 2]
        width = {"x": 2, "u": 4, "U": 8}.get(code)
        if width:
            out.append(chr(int(raw[index + 2 : index + 2 + width], 16)))
            index += 2 + width
        elif code in _DOUBLE_QUOTED_ESCAPES:
            out.append(_DOUBLE_QUOTED_ESCAPES[code])
            index += 2
        else:
            raise ValueError(f"invalid escape {raw[index:index + 2]!r} in a double-quoted scalar")
    return "".join(out)


def _closing_quote(text: str, quote: str) -> int | None:
    index = 0
    while index < len(text):
        if quote == '"' and text[index] == "\\":
            index += 2
            continue
        if text[index] == quote:
            if quote == "'" and text[index + 1 : index + 2] == "'":
                index += 2
                continue
            return index
        index += 1
    return None


def _quoted_value(lines: list[str], index: int, first: str) -> tuple[str, int]:
    quote = first[0]
    pieces = [first[1:]]
    while (end := _closing_quote(pieces[-1], quote)) is None:
        if index >= len(lines):
            raise ValueError("unclosed quoted scalar")
        pieces.append(lines[index])
        index += 1
    pieces[-1] = pieces[-1][:end]
    if quote == "'":
        return _fold(pieces, escapes=False).replace("''", "'"), index
    return _unescape(_fold(pieces, escapes=True)), index


def _cut_comment(text: str) -> str:
    found = re.search(r"[ \t]#", text)
    return text[: found.start()].rstrip(" \t") if found else text


def _plain_value(lines: list[str], index: int, first: str, parent: int) -> tuple[str, int]:
    """A block-context plain scalar and its more-indented continuation lines."""
    head = _cut_comment(first)
    pieces = [head]
    ended = head != first
    while not ended and index < len(lines):
        line = lines[index]
        text = line.strip(" \t")
        if text and (_indent(line) <= parent or text.startswith("#")):
            break
        cut = _cut_comment(text)
        pieces.append(cut)
        index += 1
        ended = cut != text
    while len(pieces) > 1 and pieces[-1] == "":
        pieces.pop()
    pieces.append("")  # _fold strips every piece but the last
    return _fold(pieces, escapes=False).rstrip(" \t"), index


_FLOW_INDICATORS = ",[]{}"
_FLOW_BLANKS = " \t\n"


def _key_text(raw: str) -> str:
    """A mapping key as YAML decodes it (a key that does not decode is kept as written)."""
    if raw[:1] == '"' and raw[-1:] == '"' and len(raw) > 1:
        try:
            return _unescape(raw[1:-1])
        except ValueError:
            return raw
    if raw[:1] == "'" and raw[-1:] == "'" and len(raw) > 1:
        return raw[1:-1].replace("''", "'")
    return raw.strip()


def _flow_scalars(lines: list[str], index: int, first: str) -> tuple[list[tuple[int, str | None, str]], int]:
    """(line offset, key, value) for every scalar, key or value, of the flow collection that starts `first`, and the next line.

    The collection runs until its brackets balance, over as many lines as that takes. Each quoted scalar is decoded as in
    block context, and each plain scalar ends at a flow indicator, at `: `, or at ` #`, so one scalar is never joined to its
    neighbour and an escaped opener (`\\u0024{{`) reaches github_expression as the `${{` YAML decodes it to. Anchors and tags
    are skipped. A value carries the key written before its `:`, a key and a sequence item carry None.
    """
    text = first
    found: list[tuple[int, str | None, str]] = []
    key: str | None = None
    previous: str | None = None  # the scalar just before this token, when the last token was one

    def more() -> bool:
        nonlocal text, index
        if index >= len(lines):
            return False
        text += "\n" + lines[index]
        index += 1
        return True

    def blank_before(at: int) -> bool:
        return at == 0 or text[at - 1] in _FLOW_BLANKS

    depth = 0
    pos = 0
    quoted_end = -1  # where the last quoted scalar ended: a `:` right after it is a JSON-like separator
    while True:
        if pos >= len(text):
            if not more():
                raise ValueError("unclosed flow collection")
            continue
        char = text[pos]
        if char in "[{":
            depth += 1
            pos += 1
            key = previous = None
        elif char in "]}":
            depth -= 1
            pos += 1
            key = previous = None
            if depth == 0:
                return found, index
        elif char in _FLOW_BLANKS:
            pos += 1
        elif char == ",":
            pos += 1
            key = previous = None
        elif char == "#" and blank_before(pos):
            newline = text.find("\n", pos)
            pos = len(text) if newline < 0 else newline
        elif char in "&!" and (blank_before(pos) or text[pos - 1] in _FLOW_INDICATORS or text[pos - 1] == ":"):
            while pos < len(text) and text[pos] not in _FLOW_BLANKS + _FLOW_INDICATORS:
                pos += 1
        elif char in "\"'":
            while (end := _closing_quote(text[pos + 1 :], char)) is None:
                if not more():
                    raise ValueError("unclosed quoted scalar")
            pieces = text[pos + 1 : pos + 1 + end].split("\n")
            value = _fold(pieces, escapes=False).replace("''", "'") if char == "'" else _unescape(_fold(pieces, escapes=True))
            found.append((text.count("\n", 0, pos), key, value))
            pos += end + 2
            quoted_end = pos
            key, previous = None, value
        elif char == ":" and (pos == quoted_end or pos + 1 >= len(text) or text[pos + 1] in _FLOW_BLANKS + _FLOW_INDICATORS):
            pos += 1
            key, previous = previous, None
        else:
            end = pos
            while True:
                if end >= len(text):
                    if not more():
                        raise ValueError("unclosed flow collection")
                    continue
                here = text[end]
                if here in _FLOW_INDICATORS or (here == "#" and blank_before(end)):
                    break
                if here == ":" and (end + 1 >= len(text) or text[end + 1] in _FLOW_BLANKS + _FLOW_INDICATORS):
                    break
                end += 1
            plain = _fold(text[pos:end].rstrip(_FLOW_BLANKS).split("\n") + [""], escapes=False).strip(" \t")
            if plain:
                found.append((text.count("\n", 0, pos), key, plain))
                key, previous = None, plain
            pos = end


def _block_value(lines: list[str], index: int, header: str, parent: int) -> tuple[str, int]:
    found = _BLOCK_HEADER.match(header)
    assert found is not None
    indicator = found.group("i1") or found.group("i2")
    chomp = found.group("c1") or found.group("c2") or ""
    content = parent + int(indicator) if indicator else None
    body: list[str] = []
    while index < len(lines):
        line = lines[index]
        if not line.strip(" "):
            body.append(line[content:] if content is not None else "")
            index += 1
            continue
        if content is None:
            if _indent(line) <= parent:
                break
            content = _indent(line)
        if _indent(line) < content:
            break
        body.append(line[content:])
        index += 1
    trailing = 0
    while body and body[-1] == "":
        body.pop()
        trailing += 1
    text = "\n".join(body)
    if chomp == "-":
        return text, index
    if chomp == "+":
        return text + ("\n" if body else "") + "\n" * trailing, index
    return (text + "\n" if body else ""), index


def _workflow_nodes(text: str) -> Iterator[tuple[int, str | None, str]]:
    """(1-based line, key, value) for every scalar of a workflow, decoded as YAML decodes it (`>` read as `|`, an upper bound).

    The key is the mapping key the value sits under, decoded, or None for a sequence item and for a key itself.
    """
    lines = [line[:-1] if line.endswith("\r") else line for line in text.split("\n")]
    if lines and lines[-1] == "":
        lines.pop()
    index = 0
    carry: int | None = None  # the column a value that waits on the next line belongs to (`key: &anchor`, then the value)
    while index < len(lines):
        line = lines[index]
        start = index
        index += 1
        stripped = line.strip(" \t")
        if not stripped or stripped.startswith(("#", "%")) or stripped in ("---", "..."):
            continue
        column = parent = _indent(line)
        rest = line[column:]
        dashed = False
        while rest.startswith("-") and (len(rest) == 1 or rest[1] in " \t"):
            dashed = True
            parent = column
            after = rest[1:].lstrip(" \t")
            column += len(rest) - len(after)
            rest = after
        rest = _NODE_PROPERTIES.sub("", rest)
        key: str | None = None
        mapping = _KEY_VALUE.match(rest)
        if mapping:
            parent = column
            key = _key_text(mapping.group("key"))
            rest = mapping.group("value") or ""
        elif carry is not None and not dashed:
            parent = carry
        waiting, carry = carry, None
        value = _NODE_PROPERTIES.sub("", rest)
        if not value or value.startswith(("#", "*")):
            if not value and (mapping or dashed):
                carry = parent
            elif not value and waiting is not None:
                carry = waiting
            continue
        if value[0] in "|>" and _BLOCK_HEADER.match(value):
            scalar, index = _block_value(lines, index, value, parent)
        elif value[0] in "\"'":
            scalar, index = _quoted_value(lines, index, value)
        elif value[0] in "[{":
            flow, index = _flow_scalars(lines, index, value)
            for offset, flow_key, scalar in flow:
                yield start + 1 + offset, flow_key, scalar
            continue
        else:
            scalar, index = _plain_value(lines, index, value, parent)
        yield start + 1, key, scalar


def _workflow_scalars(text: str) -> Iterator[tuple[int, str]]:
    """(1-based line, value) for every scalar of a workflow."""
    for line, _key, value in _workflow_nodes(text):
        yield line, value


def _expression_end(value: str, index: int) -> int:
    """Where `}}` closes the expression that starts at `index`: the first one outside an Actions '...' string."""
    in_string = False
    while index < len(value):
        if value[index] == "'":
            in_string = not in_string  # '' inside a string toggles twice
        elif not in_string and value.startswith(EXPRESSION_CLOSE, index):
            return index
        index += 1
    raise ValueError("unclosed expression")


def github_expression(value: str) -> str | None:
    """The expression GitHub builds from a scalar that holds `${{ }}`, or None when it holds none (no cap applies)."""
    if EXPRESSION_OPEN not in value:
        return None
    literal: list[str] = []
    args: list[str] = []
    position = 0
    while (start := value.find(EXPRESSION_OPEN, position)) >= 0:
        literal.append(value[position:start])
        end = _expression_end(value, start + len(EXPRESSION_OPEN))
        args.append(value[start + len(EXPRESSION_OPEN) : end].strip())
        position = end + len(EXPRESSION_CLOSE)
    literal.append(value[position:])
    if len(args) == 1 and not "".join(literal):
        return args[0]
    parts = [literal[0].replace("'", "''").replace("{", "{{").replace("}", "}}")]
    for number, text in enumerate(literal[1:]):
        parts.append("{%d}" % number + text.replace("'", "''").replace("{", "{{").replace("}", "}}"))
    return "format('" + "".join(parts) + "'" + "".join(", " + arg for arg in args) + ")"


def workflow_expressions_over_cap(text: str) -> list[str]:
    """`line N: <UTF-16 length>` for each scalar whose GitHub expression is over MAX_EXPRESSION_LENGTH.

    Known limits (narrow ruling, ledger `HUB RULING ROUND_TAIL CI-ORACLE-PART-SEEDS-HEAD-SKEW-1: narrow`):
    this measures `run:` bodies and same-line `if:` conditions. Next-line, explicit-key and alias `if:`
    values, and the other cases listed in r5's adversary-46facb0a.json (findings A1-A7), are out of scope
    here and are tracked by the successor card CI-WORKFLOW-EXPR-CHECKER-YAML-LIMITS-1.
    """
    over = []
    for line, key, value in _workflow_nodes(text):
        expression = github_expression(value)
        if expression is None and key == "if":
            expression = value  # an `if:` condition is an expression with no `${{ }}` around it
        if expression is not None and _utf16_length(expression) > MAX_EXPRESSION_LENGTH:
            over.append(f"line {line}: {_utf16_length(expression)}")
    return over


_FLOW_ALPHABET = ["a", "Z", "7", " ", "$", "{", "}", "[", "]", ",", ":", "#", "'", '"', "\\", "é", "\U0001F600", "\t", "\n", "-"]
_PLAIN_ALPHABET = "abcXYZ0129_.-"


def _double_quoted(rng: random.Random, value: str) -> str:
    out = []
    for char in value:
        if char in '\\"':
            out.append("\\" + char)
        elif char == "\n":
            out.append("\\n")
        elif rng.random() < 0.3:  # the same character written as an escape, as YAML decodes it
            code = ord(char)
            out.append("\\x%02x" % code if code < 0x100 else "\\u%04x" % code if code < 0x10000 else "\\U%08x" % code)
        else:
            out.append(char)
    return '"' + "".join(out) + '"'


def _flow_node(rng: random.Random, depth: int) -> tuple[str, list[str]]:
    """A random flow collection and the scalars (keys and values, in order) that YAML decodes from it."""
    mapping = rng.random() < 0.5
    sep = rng.choice([", ", ",\n  ", ", # a ] } , comment\n  "])
    items: list[str] = []
    expected: list[str] = []

    def scalar() -> str:
        style = rng.choice(["double", "single", "plain"])
        properties = rng.choice(["", "", "&a1 ", "!!str ", "&b2 !!str "])
        if style == "plain":
            token = "".join(rng.choice(_PLAIN_ALPHABET) for _ in range(rng.randint(1, 6)))
            expected.append(token)
            return properties + token
        value = "".join(rng.choice(_FLOW_ALPHABET) for _ in range(rng.randint(0, 8)))
        expected.append(value)
        if style == "single" and "\n" not in value:
            return properties + "'" + value.replace("'", "''") + "'"
        return properties + _double_quoted(rng, value)

    for _ in range(rng.randint(1, 4)):
        if mapping:
            key = scalar()
            value = _flow_value(rng, depth, scalar, expected)
            glue = ":" if key.startswith('"') and value[:1] not in "&!" and rng.random() < 0.4 else ": "
            items.append(key + glue + value)
        else:
            items.append(_flow_value(rng, depth, scalar, expected))
    open_, close = ("{", "}") if mapping else ("[", "]")
    return open_ + rng.choice(["", "\n  "]) + sep.join(items) + rng.choice(["", "\n"]) + close, expected


def _flow_value(rng: random.Random, depth: int, scalar: Callable[[], str], expected: list[str]) -> str:
    if depth < 2 and rng.random() < 0.3:
        text, inner = _flow_node(rng, depth + 1)
        expected.extend(inner)
        return text
    return scalar()


class WorkflowExpressionLengthTests(unittest.TestCase):
    """No workflow scalar is longer, as GitHub's expression, than the 21000 characters GitHub accepts."""

    def test_the_expression_model_matches_githubs_format(self) -> None:
        self.assertIsNone(github_expression("echo plain {braces} and 'quotes'\n"))
        self.assertEqual(
            github_expression("$p = '${{ matrix.part }}'; if ($x) { throw \"${{strategy.job-total}}\" }\n"),
            "format('$p = ''{0}''; if ($x) {{ throw \"{1}\" }}\n', matrix.part, strategy.job-total)",
        )

    def test_scalars_end_where_yaml_ends_them(self) -> None:
        text = (
            "jobs:\n  a:\n    steps:\n      - name: one\n        run: |\n          first ${{ x }}\n\n"
            "            nested\n        shell: pwsh # a comment\n      - run: >-\n          second\n"
            "      - with: { a: 1 }\n        \"key\": 'it''s'\n        env: \"a\\x41\\\n          b\"\n"
        )
        self.assertEqual(list(_workflow_scalars(text)), [
            (4, "one"), (5, "first ${{ x }}\n\n  nested\n"), (9, "pwsh"), (10, "second"),
            (12, "a"), (12, "1"), (13, "it's"), (14, "aAb"),
        ])

    def test_the_cap_is_measured_at_the_boundary(self) -> None:
        fixed = len(github_expression("${{ x }}\n"))
        at_cap = "run: |\n  " + "a" * (MAX_EXPRESSION_LENGTH - fixed) + "${{ x }}\n"
        self.assertEqual(workflow_expressions_over_cap(at_cap), [])
        self.assertEqual(workflow_expressions_over_cap(at_cap.replace("a", "aa", 1)), [f"line 1: {MAX_EXPRESSION_LENGTH + 1}"])
        # Braces and quotes are doubled in the expression, so they count twice.
        self.assertEqual(workflow_expressions_over_cap(at_cap.replace("a", "{", 1)), [f"line 1: {MAX_EXPRESSION_LENGTH + 1}"])

    def test_the_length_is_counted_in_utf16_units(self) -> None:
        # adversary-ff1c7b97.json A3: GitHub's .NET parser counts UTF-16 code units; one U+1F600 is two.
        fixed = len(github_expression("${{ x }}\n"))
        emoji = 1000
        text = "run: |\n  " + "\U0001F600" * emoji + "a" * (MAX_EXPRESSION_LENGTH - fixed - 2 * emoji + 1) + "${{ x }}\n"
        self.assertEqual(workflow_expressions_over_cap(text), [f"line 1: {MAX_EXPRESSION_LENGTH + 1}"])

    def test_every_scalar_style_and_key_form_is_measured(self) -> None:
        # adversary-ff1c7b97.json A4: a flow scalar, a quoted key, an indentation indicator and keep chomping.
        big = "a" * MAX_EXPRESSION_LENGTH
        cases = (
            ("double-quoted value", "steps:\n  - run: \"mkdir ${{ env.SOURCE_DIR }}/build # " + big + "\"\n", "line 2"),
            ("single-quoted value", "steps:\n  - run: 'echo ${{ env.X }} " + big + "'\n", "line 2"),
            ("plain value", "steps:\n  - run: echo ${{ env.X }} " + big + "\n", "line 2"),
            ("plain value over two lines", "steps:\n  - run: echo ${{ env.X }}\n      " + big + "\n", "line 2"),
            ("double-quoted key", "steps:\n  - \"run\": |\n      echo ${{ env.X }} " + big + "\n", "line 2"),
            ("single-quoted key", "steps:\n  - 'run': |\n      echo ${{ env.X }} " + big + "\n", "line 2"),
            ("indentation indicator", "run: |2\n    x\n  y " + big + " ${{ github.run_id }}\n", "line 1"),
            ("a sequence item block", "args:\n  - |\n    echo ${{ env.X }} " + big + "\n", "line 2"),
        )
        for label, text, where in cases:
            with self.subTest(case=label):
                over = workflow_expressions_over_cap(text)
                self.assertEqual(len(over), 1, over)
                self.assertTrue(over[0].startswith(where + ": "), over)
        # |+ keeps the trailing blank line: the value is one character longer than with |, which sits at the cap.
        keep = "run: |+\n  x" + "a" * 20969 + " ${{ github.run_id }}\n\n"
        self.assertEqual(workflow_expressions_over_cap(keep), [f"line 1: {MAX_EXPRESSION_LENGTH + 1}"])
        self.assertEqual(workflow_expressions_over_cap(keep.replace("|+", "|", 1)), [])

    def test_an_expression_ends_at_the_first_close_outside_a_quoted_string(self) -> None:
        # adversary-ff1c7b97.json A5: `}}` inside an Actions string does not end the expression.
        quoted = "run: |\n  # ${{ '}}${{ " + " " * MAX_EXPRESSION_LENGTH + "x }}' }}\n"
        self.assertEqual(len(workflow_expressions_over_cap(quoted)), 1)
        # A scalar that is one expression and nothing else is that expression, with no format() around it.
        inner = "'" + "a" * (MAX_EXPRESSION_LENGTH - 2) + "'"
        self.assertEqual(workflow_expressions_over_cap("run: |-\n  ${{ " + inner + " }}\n"), [])
        self.assertEqual(github_expression("${{ " + inner + " }}"), inner)
        self.assertEqual(workflow_expressions_over_cap("run: |-\n  ${{ " + inner + "a }}\n"), [f"line 1: {MAX_EXPRESSION_LENGTH + 1}"])

    def test_flow_collections_are_decoded_and_measured_per_scalar(self) -> None:
        # adversary-f8436ef7.json A1: a flow node was read whole and undecoded, so an escaped `${{` hid its expression.
        big = "a" * MAX_EXPRESSION_LENGTH
        cases = (
            ("escaped dollar, flow mapping", 'env: {"X": "\\u0024{{ github.run_id }} ' + big + '"}\n', "line 1"),
            ("escaped opening brace", 'env: {"X": "$\\x7b{ github.run_id }} ' + big + '"}\n', "line 1"),
            ("both opening braces escaped", 'env: {"X": "$\\x7b\\x7b github.run_id }} ' + big + '"}\n', "line 1"),
            ("flow sequence", 'env: ["\\u0024{{ github.run_id }} ' + big + '"]\n', "line 1"),
            ("flow mapping as a sequence item", 'steps:\n  - {run: "\\u0024{{ x }} ' + big + '"}\n', "line 2"),
            ("flow mapping in a flow sequence", 'steps: [{"run": "\\u0024{{ x }} ' + big + '"}]\n', "line 1"),
            ("flow over several lines", 'steps: [\n  {\n    "run": "\\u0024{{ x }} ' + big + '"\n  }\n]\n', "line 3"),
            ("single-quoted in a flow mapping", "env: {X: 'echo ${{ x }} " + big + "'}\n", "line 1"),
            ("a literal opener", 'env: {"X": "${{ x }} ' + big + '"}\n', "line 1"),
        )
        for label, text, where in cases:
            with self.subTest(case=label):
                over = workflow_expressions_over_cap(text)
                self.assertEqual(len(over), 1, over)
                self.assertTrue(over[0].startswith(where + ": "), over)

    def test_node_properties_do_not_hide_a_scalar(self) -> None:
        # adversary-810d5a90.json A1: an anchor or tag in a flow collection, on its own line, or on a key was read as text.
        big = "a" * MAX_EXPRESSION_LENGTH
        hidden = '"\\u0024{{ github.run_id }} ' + big + '"'
        cases = (
            ("anchor in a flow mapping", "env: {X: &v " + hidden + "}\n", "line 1"),
            ("tag in a flow sequence", "env: [!!str " + hidden + "]\n", "line 1"),
            ("anchored flow key", "env: {&k " + hidden + ": x}\n", "line 1"),
            ("anchor on its own line", "run: &v\n  " + hidden + "\n", "line 2"),
            ("anchor on its own line before a block scalar", "run: &v\n  |\n  x ${{ y }} " + big + "\n", "line 2"),
            ("anchored key", "- &k run: " + hidden + "\n", "line 1"),
            ("anchored quoted key", '- &k "run": ' + hidden + "\n", "line 1"),
            ("tagged key", "- !!str run: " + hidden + "\n", "line 1"),
        )
        for label, text, where in cases:
            with self.subTest(case=label):
                over = workflow_expressions_over_cap(text)
                self.assertEqual(len(over), 1, over)
                self.assertTrue(over[0].startswith(where + ": "), over)

    def test_an_if_condition_is_an_expression_without_the_opener(self) -> None:
        # adversary-810d5a90.json A2: `if:` takes an expression with no `${{ }}` around it, and GitHub measures it too.
        condition = "github.run_id == '" + "a" * MAX_EXPRESSION_LENGTH + "'"
        cases = (
            ("step if", "steps:\n  - if: " + condition + "\n    run: echo ok\n", "line 2"),
            ("job if", "jobs:\n  a:\n    if: " + condition + "\n", "line 3"),
            ("quoted key", 'steps:\n  - "if": ' + condition + "\n", "line 2"),
            ("quoted value", 'steps:\n  - if: "' + condition + '"\n', "line 2"),
            ("flow step", 'steps: [{if: "' + condition + '", run: x}]\n', "line 1"),
            ("block scalar", "steps:\n  - if: >-\n      " + condition + "\n", "line 2"),
            ("anchored key", "- &k if: " + condition + "\n", "line 1"),
        )
        for label, text, where in cases:
            with self.subTest(case=label):
                over = workflow_expressions_over_cap(text)
                self.assertEqual(len(over), 1, over)
                self.assertTrue(over[0].startswith(where + ": "), over)
        self.assertEqual(workflow_expressions_over_cap("steps:\n  - if: github.run_id == 'x'\n"), [])
        self.assertEqual(workflow_expressions_over_cap("if: " + "a" * MAX_EXPRESSION_LENGTH + "\n"), [])
        self.assertEqual(workflow_expressions_over_cap("if: " + "a" * (MAX_EXPRESSION_LENGTH + 1) + "\n"), [f"line 1: {MAX_EXPRESSION_LENGTH + 1}"])
        # Only `if` is an implicit expression: the same text under another key is a plain string.
        self.assertEqual(workflow_expressions_over_cap("run: " + condition + "\n"), [])

    def test_small_expressions_in_one_flow_collection_are_not_summed(self) -> None:
        # adversary-f8436ef7.json A1 notes: two valid 11029-unit expressions were measured as one 22068-unit expression.
        half = "a" * 11000
        for text in (
            'env: ["${{ x }} ' + half + '", "${{ y }} ' + half + '"]\n',
            "env: {A: '${{ x }} " + half + "', B: '${{ y }} " + half + "'}\n",
            'env: [\n  "${{ x }} ' + half + '",\n  "${{ y }} ' + half + '"\n]\n',
        ):
            self.assertEqual(workflow_expressions_over_cap(text), [])

    def test_flow_scalars_round_trip_through_every_style(self) -> None:
        # Exact oracle: render known scalars into flow collections in every style (plain, single- and double-quoted,
        # escapes, JSON-like adjacent values, nesting, line breaks, comments) and require the same scalars back, in order.
        rng = random.Random(0xF8436EF7)
        for case in range(300):
            node, expected = _flow_node(rng, 0)
            for prefix in ("key: ", "- ", "steps:\n  - run: "):
                with self.subTest(case=case, prefix=prefix):
                    text = prefix + node + "\nafter: end\n"
                    got = [value for _, value in _workflow_scalars(text)]
                    self.assertEqual(got, expected + ["end"], text)

    def test_every_workflow_scalar_fits_githubs_expression_cap(self) -> None:
        workflows = sorted((plan.REPO_ROOT / ".github" / "workflows").glob("*.y*ml"))
        self.assertIn(plan.WORKFLOW_PATH.resolve(), [path.resolve() for path in workflows])
        for path in workflows:
            with self.subTest(workflow=path.name):
                text = path.read_text(encoding="utf-8").replace("\r\n", "\n")
                self.assertEqual(
                    workflow_expressions_over_cap(text), [],
                    f"GitHub refuses {path.name} ('Exceeded max expression length {MAX_EXPRESSION_LENGTH}') and runs none of its jobs; "
                    "move notes out of the run body into YAML comments above `run:`, or move code to a script",
                )


if __name__ == "__main__":
    unittest.main()
