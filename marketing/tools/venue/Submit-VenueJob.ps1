# Submit one marketing-capture job to a venue agent under that venue's claim (VenueChain.psm1), then release the claim.
# Never runs MLVApp on this machine: the job script runs on the venue.
param(
    [Parameter(Mandatory)][string]$ScriptPath,
    [Parameter(Mandatory)][string]$JobId,
    [string]$Venue = 'ultra-magnus',
    [int]$TimeoutSec = 900,
    [string[]]$SideFile = @(),
    [string]$RunDir = 'C:\mlvtmp\marketing-guide-capture'
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
Import-Module (Join-Path $repo 'tools\profiling\dual-venue\VenueChain.psm1') -Force -DisableNameChecking
$venues = Get-Content (Join-Path $repo 'tools\profiling\dual-venue\venues.json') -Raw | ConvertFrom-Json
$share = $venues.venues.$Venue.agentShare
New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$req = Request-VenueClaim -Venue $Venue -RunDir $RunDir -Purpose "marketing guide screenshots $JobId" -TtlSec ([Math]::Max(600, $TimeoutSec + 600))
if (-not $req.granted) { "CLAIM_REFUSED venue=$Venue state=$($req.state) holder=$($req.claim.ownerPid) purpose=$($req.claim.purpose)"; exit 4 }
"CLAIM_TAKEN venue=$Venue path=$($req.path)"
try {
    $umArgs = @{ ScriptPath = $ScriptPath; JobId = $JobId; AgentShare = $share; TimeoutSec = $TimeoutSec }
    if ($SideFile.Count) { $umArgs.SideFile = $SideFile }
    & (Join-Path $repo 'tools\profiling\um-run.ps1') @umArgs
    "UMRUN_EXIT=$LASTEXITCODE"
} finally {
    "CLAIM_RELEASE " + (Release-VenueClaim -Venue $Venue -Nonce $req.claim.nonce)
}
