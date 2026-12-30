# Machine-checked TESTS gate: compares a pipeline-suite output (the raw text
# captured from run-windows-test.ps1) against tests/pipeline/expected-failures.txt.
# Exit 0 = observed failures are a subset of the manifest (newly-passing names
# are listed for pruning). Exit 1 = NEW failure names (regression), or, on a
# self-hosted runner only, an AVX2 capability skip, a skipped or unclear route,
# or a set MLVAPP_DISABLE_AVX2_* switch. Exit 2 = usage/input error.
param(
    [Parameter(Mandatory = $true)][string]$SuiteOutput,
    [string]$Manifest = ""
)
$ErrorActionPreference = 'Stop'
if (-not (Test-Path -LiteralPath $SuiteOutput)) { Write-Error "suite output not found: $SuiteOutput"; exit 2 }
if ([string]::IsNullOrWhiteSpace($Manifest)) {
    $Manifest = Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) "tests\pipeline\expected-failures.txt"
}
if (-not (Test-Path -LiteralPath $Manifest)) { Write-Error "manifest not found: $Manifest"; exit 2 }

$expected = Get-Content -LiteralPath $Manifest |
    ForEach-Object { ($_ -replace '#.*$', '').Trim() } |
    Where-Object { $_ -ne '' }

$failMatches = Select-String -LiteralPath $SuiteOutput -Pattern '\[FAIL\] (\S+)'
$observed = @()
foreach ($m in $failMatches.Matches) {
    $observed += ($m.Groups[1].Value -replace '\x1b\[[0-9;]*m', '')
}
$observed = @($observed | Select-Object -Unique)

$new = @($observed | Where-Object { $_ -notin $expected })
$cleared = @($expected | Where-Object { $_ -notin $observed })

Write-Host ("EXPECTED-FAILURES-CHECK observed={0} expected={1} new={2} newly_passing={3}" -f `
    $observed.Count, $expected.Count, $new.Count, $cleared.Count)
if ($cleared.Count -gt 0) {
    Write-Host "  newly-passing (prune from the manifest or note the flake):"
    $cleared | ForEach-Object { Write-Host "    + $_" }
}
if ($new.Count -gt 0) {
    Write-Host "  NEW FAILURES (regression - not in the manifest):"
    $new | ForEach-Object { Write-Host "    ! $_" }
    exit 1
}

# CI-MQ-SELF-HOSTED-RUNNERS-1 r17: on self-hosted runners, fail closed if ANY AVX2
# capability/parity oracle skips (HQ, alias-map, debayer, rowscale, processed8, AMaZE,
# or future siblings), matching after ANSI-stripping so escape codes cannot evade it.
#
# CI-MQ-SELF-HOSTED-AVX2-ROUTE-SKIP-1: two ways an AVX2 half goes unrun while every test passes.
# A test can report one route of a parity pair as skipped (route<N>=SKIPPED), and a per-kernel
# MLVAPP_DISABLE_AVX2_* switch can turn an AVX2 path off and print nothing. This script runs in
# the step's own process, so it sees the environment the suite inherited. The plain
# MLVAPP_DISABLE_AVX2 is not listed here: the workflow steps clear it.
#
# r3: only a route record counts, so a path that holds a part of one does not. A record is
#   [<tag>-routes] test=<name> avx2=<n> route<N>=RUN|SKIPPED ...
# and test_hosted_windows_skips.py pins every writer of it (ROUTE_WRITERS). Two rules, each prints the line:
#   1. A line that begins with a [<tag>-routes] tag must be a whole record with AVX2 on and every route RUN.
#   2. [<tag>-routes] test= avx2= anywhere, then a route field, with AVX2 off or a route that did not RUN. The workflow
#      joins stdout and stderr, so a record can follow text that has no line end; it can also be cut off.
#      Only RUN itself is RUN. A slash ends a folder name: it is no state, and no route field is looked for behind it.
# A path that holds the tag, both fields and a route field cannot be told from rule 2, so it fails too, also when
# the test= value runs over folders (the real records name a clip by its path) and when every route reads RUN.
if ($env:RUNNER_ENVIRONMENT -eq 'self-hosted') {
    $routeTag = '^\s*\[[\w.-]+-routes\]'
    $allRoutesRan = $routeTag + '\s+test=\S+\s+avx2=0*[1-9]\d*(?:\s+route\d+=(?-i:RUN))+\s*$'
    $avx2Off = '0+(?:(?:\s+r(?:o(?:u(?:te?)?)?)?)?\s*$|\s(?:[^\\/]*\s)?route\d+(?:\s*$|=(?![\\/])))'
    $routeNotRun = '\d+\s(?:[^\\/]*\s)?route\d+(?:\s*$|=(?![\\/]|(?-i:RUN)(?:\s|$)))'
    $skippedRoute = '\[[\w.-]+-routes\]\s+test=\S+\s+avx2=(?:' + $avx2Off + '|' + $routeNotRun + ')'
    $rawLines = Get-Content -LiteralPath $SuiteOutput
    $avxSkips = @()
    $routeSkips = @()
    foreach ($line in $rawLines) {
        $clean = $line -replace '\x1b\[[0-9;:]*m', ''
        if ($clean -match '\[SKIP\]\s+(\S+)\s+-.*AVX2') {
            $avxSkips += $Matches[1]
        }
        if (($clean -match $routeTag -and $clean -notmatch $allRoutesRan) -or $clean -match $skippedRoute) {
            $routeSkips += $clean.Trim()
        }
    }
    $avxSkips = @($avxSkips | Select-Object -Unique)
    $routeSkips = @($routeSkips | Select-Object -Unique)
    $avxSwitches = @(Get-ChildItem Env: |
        Where-Object { $_.Name -like 'MLVAPP_DISABLE_AVX2_*' -and -not [string]::IsNullOrEmpty($_.Value) } |
        ForEach-Object { $_.Name } | Sort-Object)
    if ($avxSkips.Count -gt 0) {
        Write-Host "  FORBIDDEN AVX2 CAPABILITY SKIPS (self-hosted runner lacks AVX2/FMA or env override set):"
        $avxSkips | ForEach-Object { Write-Host "    ! $_" }
    }
    if ($routeSkips.Count -gt 0) {
        Write-Host "  FORBIDDEN SKIPPED ROUTES (a self-hosted runner must run every route; an unclear record counts as skipped):"
        $routeSkips | ForEach-Object { Write-Host "    ! $_" }
    }
    if ($avxSwitches.Count -gt 0) {
        Write-Host "  FORBIDDEN AVX2 KILL SWITCHES (set in this environment; unset them on the runner):"
        $avxSwitches | ForEach-Object { Write-Host "    ! $_" }
    }
    if (($avxSkips.Count + $routeSkips.Count + $avxSwitches.Count) -gt 0) {
        exit 1
    }
}
exit 0
