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
# r3: only a route record counts, so a path that holds the same text does not. A record begins the line:
#   [<tag>] test=<name> avx2=<n> route<N>=RUN|SKIPPED ...
# test_hosted_windows_skips.py pins every writer of it (ROUTE_WRITERS). A line that may be a skipped route
# but is not a whole record also fails and is printed: one that begins with a [<tag>-routes] tag, or one that
# holds [<tag>] test= avx2= further along and then a route that did not RUN (the workflow joins stdout and
# stderr, so a record can follow text that has no line end). A path whose name holds all of that reads the same.
if ($env:RUNNER_ENVIRONMENT -eq 'self-hosted') {
    $routeRecord = '^\s*\[[\w.-]+\]\s+test=\S+\s+avx2=\d+(?:\s+route\d+=(?:RUN|SKIPPED))+\s*$'
    $unclearRoute = '^\s*\[[\w.-]+-routes\]|\[[\w.-]+\]\s+test=\S+\s+avx2=\S*(?:\s+route\d+=RUN\b)*\s+route\d+(?!\d|=RUN\b)'
    $rawLines = Get-Content -LiteralPath $SuiteOutput
    $avxSkips = @()
    $routeSkips = @()
    $unclearRoutes = @()
    foreach ($line in $rawLines) {
        $clean = $line -replace '\x1b\[[0-9;:]*m', ''
        if ($clean -match '\[SKIP\]\s+(\S+)\s+-.*AVX2') {
            $avxSkips += $Matches[1]
        }
        if ($clean -match $routeRecord) {
            if ($clean -match '\sroute\d+=SKIPPED') {
                $routeSkips += $clean.Trim()
            }
        } elseif ($clean -match $unclearRoute) {
            $unclearRoutes += $clean.Trim()
        }
    }
    $avxSkips = @($avxSkips | Select-Object -Unique)
    $routeSkips = @($routeSkips | Select-Object -Unique)
    $unclearRoutes = @($unclearRoutes | Select-Object -Unique)
    $avxSwitches = @(Get-ChildItem Env: |
        Where-Object { $_.Name -like 'MLVAPP_DISABLE_AVX2_*' -and -not [string]::IsNullOrEmpty($_.Value) } |
        ForEach-Object { $_.Name } | Sort-Object)
    if ($avxSkips.Count -gt 0) {
        Write-Host "  FORBIDDEN AVX2 CAPABILITY SKIPS (self-hosted runner lacks AVX2/FMA or env override set):"
        $avxSkips | ForEach-Object { Write-Host "    ! $_" }
    }
    if ($routeSkips.Count -gt 0) {
        Write-Host "  FORBIDDEN SKIPPED ROUTES (a self-hosted runner must run every route):"
        $routeSkips | ForEach-Object { Write-Host "    ! $_" }
    }
    if ($unclearRoutes.Count -gt 0) {
        Write-Host "  FORBIDDEN UNCLEAR ROUTE LINES (each may be a skipped route; none is a whole route record):"
        $unclearRoutes | ForEach-Object { Write-Host "    ! $_" }
    }
    if ($avxSwitches.Count -gt 0) {
        Write-Host "  FORBIDDEN AVX2 KILL SWITCHES (set in this environment; unset them on the runner):"
        $avxSwitches | ForEach-Object { Write-Host "    ! $_" }
    }
    if (($avxSkips.Count + $routeSkips.Count + $unclearRoutes.Count + $avxSwitches.Count) -gt 0) {
        exit 1
    }
}
exit 0
