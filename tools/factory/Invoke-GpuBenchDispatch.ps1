# A queued slot reservation is not proof that earlier venue jobs are stopped.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Repo,
    [string]$StateDir,
    [Parameter(Mandatory)][string]$Request,
    [Parameter(Mandatory)][string]$RequestSha256,
    [Parameter(Mandatory)][string]$Card,
    [Parameter(Mandatory)][string]$RunDir,
    [Parameter(Mandatory)][int]$TimeoutSec,
    [Parameter(Mandatory)][ValidateSet('measured-objective')][string]$Profile
)
$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrWhiteSpace($StateDir)) { $StateDir = Join-Path $Repo '.claude-state\gpu-evidence' }
& py -3 -B (Join-Path $PSScriptRoot 'gpu_evidence.py') --admit-bench $Request $RequestSha256 $Card --admit-state $StateDir
if ($LASTEXITCODE -ne 0) { throw "GPU bench admission withheld for $Card. Reconcile the request." }
$dispatcher = Join-Path $Repo '.claude-state\hub-autopilot\dispatch-perf-lane.ps1'
& pwsh -NoProfile -NonInteractive -File $dispatcher -Card $Card -RunDir $RunDir -TimeoutSec $TimeoutSec -Profile $Profile
exit $LASTEXITCODE
