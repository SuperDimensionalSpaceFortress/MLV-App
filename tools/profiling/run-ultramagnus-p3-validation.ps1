param(
    [string]$RepoRoot = ".",
    [string]$ExpectedHostName = "ULTRA-MAGNUS",
    [string]$RequiredGpuNamePattern = "4090",
    [string]$ClipRoot = "G:\Temp\mlv-gpu-profile\clips",
    [string[]]$ClipNames = @("M16-1327.MLV"),
    [string[]]$ClipPaths = @(),
    [string]$Receipt = "receipts\FastProxy.marxml",
    [string]$OutputRoot = ".claude-state\profiling\ultramagnus-p3-texture-present",
    [int]$Seconds = 30,
    [int]$SettleMs = 1000,
    [ValidateSet("persisted", "on", "off")]
    [string]$DropFrameMode = "on",
    [string]$QualityMode = "4",
    [string]$ScaleFactor = "1",
    [int]$ValidationSampleEvery = 10,
    [switch]$SpeedLeg,
    [double]$MinPresentedFps = 24.0,
    [double]$TargetPresentedFps = 30.0,
    [string]$GpuPlaybackReconBackend = "",
    [int]$CudaAmazeLiveTileStreams = 0,
    [switch]$CudaAmazeFastLaunchChecks,
    [switch]$CudaAmazeLiveDirectRgbaStore,
    [switch]$GpuPlaybackReconRetainDeviceOutput,
    [switch]$GpuTexNrAcquireLatestReady,
    [switch]$GpuTexNrImmediateDrainReady,
    [int]$GpuTexNrImmediateDrainMax = 0,
    [int]$Phase3FrameSlots = 0,
    [int]$PlaybackTimerPollMs = 0,
    [int]$PlaybackRenderLookaheadFrames = 0,
    [string]$QtBin = "",
    [string]$MingwBin = "",
    [switch]$SkipBuild,
    [switch]$AllowNonUltraMagnus,
    [switch]$AllowGpuNameMismatch,
    [switch]$DryRun,
    [string]$EvidencePacketPath = "",
    [string]$ImportEvidencePacket = "",
    [string]$ImportOutputRoot = ".claude-state\profiling\ultramagnus-p3-texture-present\imported",
    [switch]$AllowRepoHeadMismatch,
    [string]$EvidenceRepoHead = "",
    [string]$EvidenceBranch = "",
    [string[]]$EvidenceGitStatus = @()
)

$ErrorActionPreference = "Stop"
# -File passes ONE string per argument, so the evidence job sends the status lines newline-joined; split them back.
$EvidenceGitStatus = @($EvidenceGitStatus | ForEach-Object { ([string]$_) -split "`r?`n" } | Where-Object { $_ })

# Build tool fallback order:
#   1. explicit -QtBin / -MingwBin
#   2. MLVAPP_QT_BIN / MLVAPP_MINGW_BIN
#   3. QT_BIN / MINGW_BIN
#   4. the current Ultra-Magnus defaults under C:\Qt

# The no-readback P3 validation always runs with the heavy per-frame GL-readback + CPU-replay +
# SHA256 parity instrumentation, which perturbs PRESENT cadence (it is absent from real,
# uninstrumented playback whose purpose is to AVOID readback). Opt the downstream playback-artifact
# detector into CADENCE-ADVISORY mode so the JITTER/cadence component is advisory (not fatal) while
# the CORRECTNESS components -- real stall, flicker, FROZEN CONTENT -- stay fatal. Inherited by the
# smoke runner and the detector subprocess. See detect-playback-artifacts.ps1.
$env:MLVAPP_PLAYBACK_ARTIFACT_CADENCE_ADVISORY = "1"

if ($CudaAmazeLiveTileStreams -lt 0) {
    throw "-CudaAmazeLiveTileStreams must be >= 0. Use 0 for backend default."
}
if ($GpuTexNrImmediateDrainMax -lt 0) {
    throw "-GpuTexNrImmediateDrainMax must be >= 0. Use 0 for default."
}
if ($Phase3FrameSlots -lt 0) {
    throw "-Phase3FrameSlots must be >= 0. Use 0 for renderer default."
}
if ($PlaybackTimerPollMs -lt 0) {
    throw "-PlaybackTimerPollMs must be >= 0. Use 0 for renderer default."
}
if ($PlaybackRenderLookaheadFrames -lt 0 -or $PlaybackRenderLookaheadFrames -gt 3) {
    throw "-PlaybackRenderLookaheadFrames must be between 0 and 3. Use 0 for renderer default."
}

# GUI-SMOKE-COUNTER-EXACT-READ-SIBLINGS-1: the one exact counter reader (Get-GuiSmokeExactCounter). This script's own
# Convert-PlaybackLogLineToObject, defined below, replaces the gate's.
. (Join-Path $PSScriptRoot 'gui-smoke-length-gate.ps1')

function Resolve-RepoPath {
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [Parameter(Mandatory = $true)][string]$Path
    )
    if ([System.IO.Path]::IsPathRooted($Path)) {
        return $Path
    }
    return (Join-Path $Root $Path)
}

function Resolve-BinDirectory {
    param(
        [Parameter(Mandatory = $true)][string]$Label,
        [string]$ExplicitPath = "",
        [string[]]$EnvironmentVariableNames = @(),
        [Parameter(Mandatory = $true)][string]$DefaultPath,
        [string]$RequiredTool = ""
    )

    $candidates = [System.Collections.Generic.List[object]]::new()
    if (![string]::IsNullOrWhiteSpace($ExplicitPath)) {
        [void]$candidates.Add([pscustomobject]@{ source = "parameter"; path = $ExplicitPath })
    }
    foreach ($envName in $EnvironmentVariableNames) {
        $value = [Environment]::GetEnvironmentVariable($envName)
        if (![string]::IsNullOrWhiteSpace($value)) {
            [void]$candidates.Add([pscustomobject]@{ source = "env:$envName"; path = $value })
        }
    }
    [void]$candidates.Add([pscustomobject]@{ source = "default"; path = $DefaultPath })

    $seen = @{}
    foreach ($candidate in $candidates) {
        $candidatePath = [Environment]::ExpandEnvironmentVariables([string]$candidate.path)
        if ([string]::IsNullOrWhiteSpace($candidatePath) -or $seen.ContainsKey($candidatePath)) {
            continue
        }
        $seen[$candidatePath] = $true
        if (!(Test-Path -LiteralPath $candidatePath -PathType Container)) {
            continue
        }
        if (![string]::IsNullOrWhiteSpace($RequiredTool)) {
            $toolPath = Join-Path $candidatePath $RequiredTool
            if (!(Test-Path -LiteralPath $toolPath -PathType Leaf)) {
                continue
            }
        }
        return [pscustomobject]@{
            label = $Label
            path = (Resolve-Path -LiteralPath $candidatePath).Path
            source = [string]$candidate.source
            requiredTool = $RequiredTool
            candidates = @($candidates)
        }
    }

    return [pscustomobject]@{
        label = $Label
        path = $null
        source = $null
        requiredTool = $RequiredTool
        candidates = @($candidates)
    }
}

function Convert-PlaybackLogLineToObject {
    param([string]$Line)

    $result = [ordered]@{}
    $matches = [regex]::Matches($Line, '(?<key>[A-Za-z0-9_]+)=(?<value>"[^"]*"|\S+)')
    foreach ($match in $matches) {
        $key = $match.Groups["key"].Value
        $rawValue = $match.Groups["value"].Value.Trim('"')

        $longValue = 0L
        $doubleValue = 0.0
        if ([long]::TryParse($rawValue, [ref]$longValue)) {
            $result[$key] = $longValue
        }
        elseif ([double]::TryParse(
            $rawValue,
            [System.Globalization.NumberStyles]::Float,
            [System.Globalization.CultureInfo]::InvariantCulture,
            [ref]$doubleValue)) {
            # GUI-SMOKE-COUNTER-EXACT-READ-SIBLINGS-1: an integer too large for Int64, or a fraction the double parser rounded to a whole
            # number, stays TEXT: the double has lost its digits, and Get-GuiSmokeExactCounter can only refuse what it can still see.
            if ([regex]::IsMatch($rawValue, '^[+-]?[0-9]+\z') -or
                ([Math]::Floor($doubleValue) -eq $doubleValue -and [Math]::Abs($doubleValue) -lt 9007199254740992.0 -and
                 -not (Test-GuiSmokeIntegerLiteral -Text $rawValue))) { $result[$key] = $rawValue }
            else { $result[$key] = $doubleValue }
        }
        else {
            $result[$key] = $rawValue
        }
    }
    return [pscustomobject]$result
}

function Add-Failure {
    param(
        [System.Collections.Generic.List[string]]$Failures,
        [string]$Message
    )
    [void]$Failures.Add($Message)
}

function Read-ExactCounter {
    # GUI-SMOKE-COUNTER-EXACT-READ-SIBLINGS-1: one receipt or log counter, read by the gate's exact reader. A plain [int] cast rounded 1.5 to 2
    # and threw an untyped error on text or past Int32, which lost the clip row or the import result. A value that is not an exact integer adds a
    # failure that names it and reads $null. A missing field reads 0, as the cast did, unless -Required: there 0 would pass, so it is a failure.
    param(
        [AllowNull()][object]$Value,
        [string]$Name,
        [string]$Label,
        [System.Collections.Generic.List[string]]$Failures,
        [switch]$Required
    )
    $Value = Get-GuiSmokeCounterScalar -Value $Value    # adversary 69828b64 A1: [0] is no count
    $read = Get-GuiSmokeExactCounter -Value $Value
    if (-not $read.present) {
        if (-not $Required) { return [int64]0 }
        Add-Failure $Failures "$Label $Name is missing; a missing counter is never read as 0."
        return $null
    }
    if (-not $read.ok) {
        Add-Failure $Failures "$Label $Name=$Value is not an exact integer ($($read.reason))."
        return $null
    }
    return $read.value
}

function Test-FrameFlagSet {
    # GUI-SMOKE-COUNTER-EXACT-READ-SIBLINGS-1: is one 0/1 field of a gpu_frame record exactly 1? A present value that is not an exact integer (or,
    # with -Required, an absent field) is recorded in -Refusals once per field and does not count; an absent field is otherwise not set, as before.
    # (the app prints these fields as 0 or 1 only, so any other number is refused too: base threw past Int32, adversary 69828b64 A3)
    param(
        [object]$Frame,
        [string]$Name,
        [System.Collections.Specialized.OrderedDictionary]$Refusals,
        [switch]$Required
    )
    $value = $Frame.$Name
    $read = Get-GuiSmokeExactCounter -Value $value -Min 0 -Max 1
    if (-not $read.ok -or ($Required -and -not $read.present)) {
        if (-not $Refusals.Contains($Name)) {
            $Refusals[$Name] = if ($read.present) { "playback_smoke.gpu_frame $Name=$value is not an exact integer 0 or 1 ($($read.reason))." }
                else { "playback_smoke.gpu_frame $Name is missing; a missing flag is never read as 0." }
        }
        return $false
    }
    return ($read.present -and $read.value -eq 1)
}

function Get-AdapterCheckVerdict {
    # Decides the "adapter actually used" assertion from the renderer names the app itself reported (read-only).
    #   matched  -- some renderer matches the required pattern.
    #   mismatch -- failed: renderers were reported and none matches, or a non-speed run reported none (fails closed).
    #   skipped-speedleg-no-renderer-evidence -- NOT a failure: -SpeedLeg sets MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT=0,
    #       and the GL_RENDERER the wrapper collects comes only from the gl_probe lines the app emits inside output
    #       validation, so a successful speed run legitimately has an empty renderer list. The skip is recorded, never silent.
    param(
        [AllowEmptyCollection()][AllowNull()][string[]]$AdapterUsed = @(),
        [Parameter(Mandatory = $true)][string]$RequiredGpuNamePattern,
        [bool]$SpeedLeg = $false
    )
    $used = @($AdapterUsed | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
    if (@($used | Where-Object { $_ -match $RequiredGpuNamePattern }).Count -gt 0) {
        return [pscustomobject]@{ adapterCheck = "matched"; failed = $false; reason = $null }
    }
    if ($SpeedLeg -and $used.Count -eq 0) {
        return [pscustomobject]@{
            adapterCheck = "skipped-speedleg-no-renderer-evidence"
            failed = $false
            reason = "-SpeedLeg disables output validation, the only source of the app's GL_RENDERER probe lines; no read-only renderer evidence exists for this run, so the adapter assertion was skipped."
        }
    }
    return [pscustomobject]@{
        adapterCheck = "mismatch"
        failed = $true
        reason = "Adapter actually used (GL_RENDERER from the app's own log) did not match '$RequiredGpuNamePattern': [$($used -join '; ')]. The app requests the discrete GPU through its own exports; this script no longer pins it in the registry."
    }
}

# adversary-ac6205bd.json A2: each smoke result's TEXT is also judged by the venue reader (a repeated member or a singleton root array), and an imported
# packet's summary.json is refused when it repeats a member
Import-Module (Join-Path $PSScriptRoot 'dual-venue\VenueChain.psm1') -Function ConvertFrom-VenueSmokeResultText, Find-VenueJsonDuplicateMember -DisableNameChecking

function Get-SmokeSummaryHostLoadFields {
    # PLAYBACK-MEASURE-HOST-LOAD-GATE-1 round 3: this script invokes run-release-gui-smoke.ps1
    # per clip and already parses its JSON output ($result below) for presentedFps etc; that JSON
    # carries a hostLoad block. Same fail-toward-provisional logic as
    # run-release-cuda-playback-ab.ps1's Get-SmokeSummaryHostLoadFields (this script is a separate
    # standalone .ps1 with no shared module, hence the duplicate rather than an import).
    param([object]$HostLoad)

    if ($null -eq $HostLoad -or $HostLoad -is [System.Collections.IList] -or $HostLoad -is [string] -or $HostLoad -is [ValueType]) {
        return [pscustomobject]@{
            provisional = $true
            state = "unknown"
            collected = $false
            reason = "no hostLoad telemetry recorded in the smoke result"
        }
    }
    # round 4 (sol major): "provisional" and "state" used to be derived independently, so a block
    # carrying an explicit provisional=false alongside a missing/blank state read as
    # state=unknown PROVISIONAL=false -- an inconsistent, clean-reading combination that let
    # UNKNOWN enter an fps comparison unrefused. state=unknown now always forces provisional=true.
    # round 8 (sol MAJOR item 3): that fix only special-cased state=="unknown" -- a leg with
    # state="exceeded" and an inconsistent/fabricated provisional=false still read clean. THE
    # CANONICAL PREDICATE (identical at every one of this card's six sites -- see
    # compare-machine-perf.ps1's Get-PlaybackAbLegHostLoadProvisional for the full cross-file
    # note): clean iff state=="quiet" AND provisional==false; every other combination is
    # provisional.
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r1 (sol r6 B1): THE ONE STRICT PREDICATE (VenueChain.psm1 Get-VenueReferenceHostLoadRefusal's rule):
    # clean iff state is exactly 'quiet' (ordinal), provisional a real [bool] $false, and before.collected and after.collected both a real [bool] $true.
    # Values are assigned directly from PSObject.Properties (never through a function return or an if-expression, which unroll a one-element array).
    $provisionalRaw = $null; $stateRaw = $null; $beforeCollectedRaw = $null; $afterCollectedRaw = $null
    $provisionalProperty = $HostLoad.PSObject.Properties["provisional"]
    if ($null -ne $provisionalProperty) { $provisionalRaw = $provisionalProperty.Value }
    $stateProperty = $HostLoad.PSObject.Properties["state"]
    if ($null -ne $stateProperty) { $stateRaw = $stateProperty.Value }
    foreach ($side in 'before', 'after') {
        $snapProperty = $HostLoad.PSObject.Properties[$side]
        $snap = $null; if ($null -ne $snapProperty) { $snap = $snapProperty.Value }
        if ($null -eq $snap -or $snap -is [System.Collections.IList] -or $snap -is [string] -or $snap -is [ValueType]) { continue }
        $collectedProperty = $snap.PSObject.Properties["collected"]
        if ($null -eq $collectedProperty) { continue }
        if ($side -eq 'before') { $beforeCollectedRaw = $collectedProperty.Value } else { $afterCollectedRaw = $collectedProperty.Value }
    }
    $collectedRaw = ($beforeCollectedRaw -is [bool] -and $beforeCollectedRaw -and $afterCollectedRaw -is [bool] -and $afterCollectedRaw)
    # adversary-ac6205bd.json A1: every interior (during) sample must be collected too (a present during, null included, must be a list of collected samples)
    $duringProperty = $HostLoad.PSObject.Properties["during"]
    if ($null -ne $duringProperty) {
        $duringRaw = $duringProperty.Value
        if ($null -eq $duringRaw -or $duringRaw -is [string] -or $duringRaw -isnot [System.Collections.IList]) { $collectedRaw = $false }
        else {
            foreach ($duringSample in $duringRaw) {
                $duringCollected = $null
                if ($null -ne $duringSample -and $duringSample -isnot [System.Collections.IList] -and $duringSample -isnot [string] -and $duringSample -isnot [ValueType]) {
                    $duringCollectedProperty = $duringSample.PSObject.Properties["collected"]
                    if ($null -ne $duringCollectedProperty) { $duringCollected = $duringCollectedProperty.Value }
                }
                if (-not ($duringCollected -is [bool] -and $duringCollected)) { $collectedRaw = $false }
            }
        }
    }
    $provisional = -not ($provisionalRaw -is [bool] -and -not $provisionalRaw -and $stateRaw -is [string] -and [string]::Equals($stateRaw, 'quiet', [StringComparison]::Ordinal) -and $collectedRaw -is [bool] -and $collectedRaw)
    $state = if ($stateRaw -is [string] -and -not [string]::IsNullOrWhiteSpace($stateRaw)) { $stateRaw } else { "unknown" }
    $reasonProperty = $HostLoad.PSObject.Properties["reason"]
    $reason = if ($null -eq $reasonProperty) { $null } else { [string]$reasonProperty.Value }

    [pscustomobject]@{
        provisional = $provisional
        state = $state
        collected = $collectedRaw
        reason = $reason
    }
}

function Add-NullableDouble {
    param(
        [System.Collections.Generic.List[double]]$Values,
        [AllowNull()]$Value
    )

    if ($null -eq $Value) {
        return
    }

    $parsed = 0.0
    if ([double]::TryParse(
        [string]$Value,
        [System.Globalization.NumberStyles]::Float,
        [System.Globalization.CultureInfo]::InvariantCulture,
        [ref]$parsed)) {
        [void]$Values.Add($parsed)
    }
}

function Get-AverageOrNull {
    param([System.Collections.Generic.List[double]]$Values)

    if ($null -eq $Values -or $Values.Count -eq 0) {
        return $null
    }

    return [Math]::Round(($Values | Measure-Object -Average).Average, 3)
}

function Get-MaxOrNull {
    param([System.Collections.Generic.List[double]]$Values)

    if ($null -eq $Values -or $Values.Count -eq 0) {
        return $null
    }

    return [Math]::Round(($Values | Measure-Object -Maximum).Maximum, 3)
}

function Write-JsonFile {
    param(
        [Parameter(Mandatory = $true)]$Value,
        [Parameter(Mandatory = $true)][string]$Path
    )
    $dir = Split-Path -Parent $Path
    if ($dir) {
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
    }
    $Value | ConvertTo-Json -Depth 24 | Set-Content -LiteralPath $Path -Encoding UTF8
}

function Get-FileSha256 {
    param([Parameter(Mandatory = $true)][string]$Path)
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

function Get-GitScalar {
    param(
        [Parameter(Mandatory = $true)][string]$Repo,
        [Parameter(Mandatory = $true)][string[]]$Args
    )
    $git = Resolve-GitExecutable
    if (-not $git) {
        return $null
    }
    $output = & $git -C $Repo @Args 2>$null
    if ($LASTEXITCODE -ne 0) {
        return $null
    }
    return ([string]($output | Select-Object -First 1)).Trim()
}

function Get-GitStatusLines {
    param([Parameter(Mandatory = $true)][string]$Repo)
    $git = Resolve-GitExecutable
    if (-not $git) {
        return @()
    }
    $output = & $git -C $Repo status --short --branch 2>$null
    if ($LASTEXITCODE -ne 0) {
        return @()
    }
    return @($output | ForEach-Object { [string]$_ })
}

function Resolve-GitExecutable {
    $git = Get-Command git.exe -ErrorAction SilentlyContinue
    if ($git) {
        return $git.Source
    }

    $candidateRoots = @(
        ${env:ProgramFiles},
        ${env:ProgramFiles(x86)},
        "C:\Program Files",
        "C:\Program Files (x86)"
    ) | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -Unique

    foreach ($root in $candidateRoots) {
        foreach ($relative in @("Git\cmd\git.exe", "Git\bin\git.exe")) {
            $candidate = Join-Path $root $relative
            if (Test-Path -LiteralPath $candidate) {
                return $candidate
            }
        }
    }

    return $null
}

function Get-RelativeArtifactPath {
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [Parameter(Mandatory = $true)][string]$Path
    )
    return ([System.IO.Path]::GetRelativePath($Root, $Path) -replace '\\', '/')
}

function Get-ArtifactFileEntries {
    param([Parameter(Mandatory = $true)][string]$Root)
    $rootPath = (Resolve-Path -LiteralPath $Root).Path
    return @(Get-ChildItem -LiteralPath $rootPath -Recurse -File | Sort-Object FullName | ForEach-Object {
        [pscustomobject]@{
            relativePath = Get-RelativeArtifactPath -Root $rootPath -Path $_.FullName
            length = $_.Length
            sha256 = Get-FileSha256 -Path $_.FullName
        }
    })
}

function New-EvidencePacket {
    param(
        [Parameter(Mandatory = $true)][string]$RunRoot,
        [Parameter(Mandatory = $true)][string]$PacketPath,
        [Parameter(Mandatory = $true)]$Summary,
        [Parameter(Mandatory = $true)][string]$Repo,
        [Parameter(Mandatory = $true)][string]$ExpectedHostName,
        [Parameter(Mandatory = $true)][string]$RequiredGpuNamePattern,
        [string]$EvidenceRepoHead = "",
        [string]$EvidenceBranch = "",
        [string[]]$EvidenceGitStatus = @()
    )

    $runRootResolved = (Resolve-Path -LiteralPath $RunRoot).Path
    $packetFullPath = Resolve-RepoPath -Root $Repo -Path $PacketPath
    $packetParent = Split-Path -Parent $packetFullPath
    if ($packetParent) {
        New-Item -ItemType Directory -Force -Path $packetParent | Out-Null
    }

    $manifestPath = Join-Path $runRootResolved "evidence-packet-manifest.json"
    if (Test-Path -LiteralPath $manifestPath) {
        Remove-Item -LiteralPath $manifestPath -Force
    }

    $clipProof = @($Summary.clipResults | ForEach-Object {
        [pscustomobject]@{
            clip = $_.clip
            status = $_.status
            gpuTextureNoReadbackFrames = $_.gpuTextureNoReadbackFrames
            activeNoReadbackFrameCount = $_.activeNoReadbackFrameCount
            cudaTextureSourceFrameCount = $_.cudaTextureSourceFrameCount
            cudaAmazeTextureSourceFrameCount = $_.cudaAmazeTextureSourceFrameCount
            cudaAmazeDirectTextureSourceFrameCount = $_.cudaAmazeDirectTextureSourceFrameCount
            cudaAmazeRetainedTextureSourceFrameCount = $_.cudaAmazeRetainedTextureSourceFrameCount
            cudaAmazeAcceptedTextureSourceFrameCount = $_.cudaAmazeAcceptedTextureSourceFrameCount
            borrowedNoReadbackInputFrameCount = $_.borrowedNoReadbackInputFrameCount
            ownedNoReadbackInputFrameCount = $_.ownedNoReadbackInputFrameCount
            earlyReleasedNoReadbackInputFrameCount = $_.earlyReleasedNoReadbackInputFrameCount
            fallbackFrameCount = $_.fallbackFrameCount
            avgTextureUploadMs = $_.avgTextureUploadMs
            avgTextureKernelMs = $_.avgTextureKernelMs
            avgTextureInteropMs = $_.avgTextureInteropMs
            avgTextureTotalMs = $_.avgTextureTotalMs
            maxTextureTotalMs = $_.maxTextureTotalMs
            avgTextureWallMs = $_.avgTextureWallMs
            avgTextureHostGapMs = $_.avgTextureHostGapMs
            avgTextureContextMs = $_.avgTextureContextMs
            avgTextureSetupMs = $_.avgTextureSetupMs
            avgTextureReconWallMs = $_.avgTextureReconWallMs
            avgTextureAmazeWallMs = $_.avgTextureAmazeWallMs
            avgTexturePostMs = $_.avgTexturePostMs
            glProbeActiveCount = $_.glProbeActiveCount
            glTextureReadbackOkCount = $_.glTextureReadbackOkCount
            glParityCheckedCount = $_.glParityCheckedCount
            glParityMatchCount = $_.glParityMatchCount
            glMismatchTotal = $_.glMismatchTotal
            glDistinctTextureHashes = $_.glDistinctTextureHashes
            glRendererDescriptions = $_.glRendererDescriptions
            glBackendArtifacts = $_.glBackendArtifacts
            glScreenshotMethod = $_.glScreenshotMethod
            validationOk = $_.validationOk
        }
    })
    $sourceRepoHead =
        if (![string]::IsNullOrWhiteSpace($EvidenceRepoHead)) { $EvidenceRepoHead }
        else { Get-GitScalar -Repo $Repo -Args @("rev-parse", "HEAD") }
    $sourceBranch =
        if (![string]::IsNullOrWhiteSpace($EvidenceBranch)) { $EvidenceBranch }
        else { Get-GitScalar -Repo $Repo -Args @("rev-parse", "--abbrev-ref", "HEAD") }
    $sourceGitStatus =
        if (@($EvidenceGitStatus).Count -gt 0) { @($EvidenceGitStatus | ForEach-Object { [string]$_ }) }
        else { @(Get-GitStatusLines -Repo $Repo) }

    $manifest = [pscustomobject]@{
        schema = "mlvapp-ultramagnus-p3-evidence-packet.v1"
        createdAtUtc = (Get-Date).ToUniversalTime().ToString("o")
        source = [pscustomobject]@{
            host = [Environment]::MachineName
            expectedHost = $ExpectedHostName
            requiredGpuNamePattern = $RequiredGpuNamePattern
            repoRoot = $Repo
            repoHead = $sourceRepoHead
            branch = $sourceBranch
            gitStatus = $sourceGitStatus
        }
        proof = [pscustomobject]@{
            summaryStatus = $Summary.status
            dryRun = [bool]$Summary.dryRun
            releaseSha256 = $Summary.release.sha256
            clipCount = @($Summary.clipResults).Count
            totalGpuTextureNoReadbackFrames = (@($Summary.clipResults | ForEach-Object { [int64]$_.gpuTextureNoReadbackFrames }) | Measure-Object -Sum).Sum
            totalBorrowedNoReadbackInputFrames = (@($Summary.clipResults | ForEach-Object { [int]$_.borrowedNoReadbackInputFrameCount }) | Measure-Object -Sum).Sum
            totalOwnedNoReadbackInputFrames = (@($Summary.clipResults | ForEach-Object { [int]$_.ownedNoReadbackInputFrameCount }) | Measure-Object -Sum).Sum
            totalEarlyReleasedNoReadbackInputFrames = (@($Summary.clipResults | ForEach-Object { [int]$_.earlyReleasedNoReadbackInputFrameCount }) | Measure-Object -Sum).Sum
            totalFallbackFrames = (@($Summary.clipResults | ForEach-Object { [int]$_.fallbackFrameCount }) | Measure-Object -Sum).Sum
            correctnessValidated = [bool]$Summary.proof.correctnessValidated
            totalGlProbeActiveFrames = (@($Summary.clipResults | ForEach-Object { [int64]$_.glProbeActiveCount }) | Measure-Object -Sum).Sum
            totalGlParityMismatches = (@($Summary.clipResults | ForEach-Object { [long]$_.glMismatchTotal }) | Measure-Object -Sum).Sum
            clips = $clipProof
        }
        files = @()
    }

    Write-JsonFile -Value $manifest -Path $manifestPath
    $manifest.files = @(Get-ArtifactFileEntries -Root $runRootResolved | Where-Object {
        $_.relativePath -ne "evidence-packet-manifest.json"
    })
    Write-JsonFile -Value $manifest -Path $manifestPath

    if (Test-Path -LiteralPath $packetFullPath) {
        Remove-Item -LiteralPath $packetFullPath -Force
    }
    Compress-Archive -Path (Join-Path $runRootResolved "*") -DestinationPath $packetFullPath -Force
    $packetItem = Get-Item -LiteralPath $packetFullPath

    return [pscustomobject]@{
        path = $packetItem.FullName
        length = $packetItem.Length
        sha256 = Get-FileSha256 -Path $packetItem.FullName
        manifest = $manifestPath
        manifestSha256 = Get-FileSha256 -Path $manifestPath
    }
}

function Import-EvidencePacket {
    param(
        [Parameter(Mandatory = $true)][string]$PacketPath,
        [Parameter(Mandatory = $true)][string]$DestinationRoot,
        [Parameter(Mandatory = $true)][string]$Repo,
        [Parameter(Mandatory = $true)][string]$ExpectedHostName,
        [Parameter(Mandatory = $true)][string]$RequiredGpuNamePattern,
        [Parameter(Mandatory = $true)][bool]$AllowRepoHeadMismatch
    )

    $importFailures = [System.Collections.Generic.List[string]]::new()
    $importWarnings = [System.Collections.Generic.List[string]]::new()
    $packetResolved = Resolve-RepoPath -Root $Repo -Path $PacketPath
    $destinationRootResolved = Resolve-RepoPath -Root $Repo -Path $DestinationRoot
    New-Item -ItemType Directory -Force -Path $destinationRootResolved | Out-Null

    if (!(Test-Path -LiteralPath $packetResolved)) {
        Add-Failure $importFailures "Missing evidence packet: $packetResolved"
    }

    $packetItem = $null
    $extractRoot = Join-Path $destinationRootResolved ("packet-" + (Get-Date -Format "yyyyMMddTHHmmss"))
    if ($importFailures.Count -eq 0) {
        $packetItem = Get-Item -LiteralPath $packetResolved
        New-Item -ItemType Directory -Force -Path $extractRoot | Out-Null
        Expand-Archive -LiteralPath $packetItem.FullName -DestinationPath $extractRoot -Force
    }

    $manifestPath = Join-Path $extractRoot "evidence-packet-manifest.json"
    $summaryPath = Join-Path $extractRoot "summary.json"
    $manifest = $null
    $summary = $null

    if ($importFailures.Count -eq 0) {
        if (!(Test-Path -LiteralPath $manifestPath)) {
            Add-Failure $importFailures "Packet is missing evidence-packet-manifest.json."
        }
        if (!(Test-Path -LiteralPath $summaryPath)) {
            Add-Failure $importFailures "Packet is missing summary.json."
        }
    }

    if ($importFailures.Count -eq 0) {
        # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A9 sibling): a manifest the parser refuses is a recorded import failure, never a throw
        $manifest = $null
        # GUI-SMOKE-COUNTER-EXACT-READ-SIBLINGS-1 (adversary 69828b64 A2): a fraction the parser rounded to a whole number reads as its own text
        try {
            $manifestText = Get-Content -LiteralPath $manifestPath -Raw
            $manifest = $manifestText | ConvertFrom-Json
            Restore-GuiSmokeJsonNumberText -Object $manifest -Text $manifestText
        }
        catch { $manifest = $null; Add-Failure $importFailures ("evidence-packet-manifest.json could not be parsed: " + ($_.Exception.Message -replace '\s+', ' ')) }
        # adversary-c2bbe5f8.json A5: a summary that cannot be read is a recorded import failure (the scanner below then reads '' as unparsable)
        $summaryText = ''
        try { $summaryText = [string](Get-Content -LiteralPath $summaryPath -Raw) }
        catch { Add-Failure $importFailures ("summary.json could not be read: " + ($_.Exception.Message -replace '\s+', ' ')) }
        # adversary-ac6205bd.json A2: a repeated member anywhere (e.g. "hostLoadCollected":false,"hostLoadCollected":true in a clip record) keeps the last
        # value in the parsed object, so the packet is refused rather than read
        # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A9): the scanner adjudicates BEFORE the object parse, and a parse refusal
        # (case-variant keys: KeysWithDifferentCasingInJsonString) is a recorded import failure, never a throw that loses the import result.
        $summaryDuplicate = try { Find-VenueJsonDuplicateMember -Text $summaryText -All } catch { '<unparsable>' }
        if ($summaryDuplicate) { Add-Failure $importFailures "summary.json repeats the member $summaryDuplicate; a repeated member is never read as evidence." }
        $summary = $null
        try { $summary = $summaryText | ConvertFrom-Json }
        catch { Add-Failure $importFailures ("summary.json could not be parsed: " + ($_.Exception.Message -replace '\s+', ' ')) }
        try { Restore-GuiSmokeJsonNumberText -Object $summary -Text $summaryText }
        catch { $summary = $null; Add-Failure $importFailures ("summary.json could not be read exactly: " + ($_.Exception.Message -replace '\s+', ' ')) }

        if ($manifest.schema -ne "mlvapp-ultramagnus-p3-evidence-packet.v1") {
            Add-Failure $importFailures "Unexpected evidence manifest schema: $($manifest.schema)"
        }
        if ([string]$manifest.source.host -ine $ExpectedHostName) {
            Add-Failure $importFailures "Evidence source host was '$($manifest.source.host)'; expected '$ExpectedHostName'."
        }
        $gpuNames = @($summary.gpu.devices | ForEach-Object { [string]$_.name })
        $matchedGpu = $false
        foreach ($gpuName in $gpuNames) {
            if ($gpuName -match $RequiredGpuNamePattern) {
                $matchedGpu = $true
                break
            }
        }
        if (!$matchedGpu) {
            Add-Failure $importFailures "Evidence packet has no GPU matching '$RequiredGpuNamePattern': $($gpuNames -join '; ')"
        }

        $currentHead = Get-GitScalar -Repo $Repo -Args @("rev-parse", "HEAD")
        if (!$AllowRepoHeadMismatch -and $currentHead -and $manifest.source.repoHead -and $currentHead -ne $manifest.source.repoHead) {
            Add-Failure $importFailures "Current repo HEAD $currentHead does not match evidence repo HEAD $($manifest.source.repoHead)."
        }
        $sourceGitStatus = @()
        if ($null -ne $manifest.source.gitStatus) {
            $sourceGitStatus = @($manifest.source.gitStatus | Where-Object { ![string]::IsNullOrWhiteSpace([string]$_) })
        }
        $sourceDirtyEntries = @($sourceGitStatus | Where-Object { !([string]$_).StartsWith("## ") })
        if ($sourceDirtyEntries.Count -gt 0) {
            Add-Failure $importFailures "Evidence source worktree was dirty: $($sourceDirtyEntries -join '; ')"
        }

        # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-88890049.json A2): a manifest that did not parse (null) lists no artifact (@($null) is one null
        # entry, whose empty relativePath named the extraction directory and threw at the hash), and an entry with no relativePath, or one that names a
        # directory, is a recorded failure, never a throw that loses the import result
        # adversary-c2bbe5f8.json A3: skipping a null entry must never let a packet with no checked artifact succeed: a null entry is a recorded failure,
        # and a manifest that lists no artifact at all is refused (the base could never succeed on one either: its null entry threw at the hash)
        $manifestFiles = @($manifest.files)
        if (@($manifestFiles | Where-Object { $null -eq $_ }).Count -gt 0) { Add-Failure $importFailures "The manifest lists a null artifact entry." }
        if (@($manifestFiles | Where-Object { $null -ne $_ }).Count -eq 0) { Add-Failure $importFailures "The manifest lists no artifact; a packet with no checked artifact is not proof." }
        foreach ($file in @(@($manifest.files) | Where-Object { $null -ne $_ })) {
            if ([string]::IsNullOrWhiteSpace([string]$file.relativePath)) {
                Add-Failure $importFailures "The manifest lists an artifact with no relativePath."
                continue
            }
            $artifactPath = Join-Path $extractRoot ([string]$file.relativePath)
            if (!(Test-Path -LiteralPath $artifactPath -PathType Leaf)) {
                Add-Failure $importFailures "Packet missing artifact listed in manifest: $($file.relativePath)"
                continue
            }
            $artifact = Get-Item -LiteralPath $artifactPath
            if ($artifact.Length -ne (Read-ExactCounter -Value $file.length -Name 'length' -Label "Artifact $($file.relativePath)" -Failures $importFailures -Required)) {
                Add-Failure $importFailures "Artifact length mismatch for $($file.relativePath): expected $($file.length), got $($artifact.Length)."
            }
            $actualHash = Get-FileSha256 -Path $artifact.FullName
            if ($actualHash -ne [string]$file.sha256) {
                Add-Failure $importFailures "Artifact hash mismatch for $($file.relativePath): expected $($file.sha256), got $actualHash."
            }
        }

        if ($summary.status -ne "success") {
            Add-Failure $importFailures "Evidence summary status was '$($summary.status)'; expected success."
        }
        if ([bool]$summary.dryRun) {
            Add-Failure $importFailures "Evidence summary is a dry run; dry-run packets are not proof."
        }
        if (@($summary.failures).Count -gt 0) {
            Add-Failure $importFailures "Evidence summary contains failures: $((@($summary.failures) | ForEach-Object { [string]$_ }) -join '; ')"
        }
        $isSpeedProof = ([string]$summary.proofMode -eq "speed") -or [bool]$summary.inputs.speedLeg
        if ($isSpeedProof) {
            if (-not [bool]$summary.proof.speedValidated) {
                Add-Failure $importFailures "Evidence summary proof.speedValidated was not true for speed proof mode."
            }
        }
        elseif (-not [bool]$summary.proof.correctnessValidated) {
            Add-Failure $importFailures "Evidence summary proof.correctnessValidated was not true."
        }
        foreach ($clip in @($summary.clipResults)) {
            $clipName = [string]$clip.clip
            if ($clip.status -ne "success") {
                Add-Failure $importFailures "$clipName status was '$($clip.status)'; expected success."
            }
            if (-not [bool]$clip.validationOk) {
                Add-Failure $importFailures "$clipName validationOk was not true."
            }
            if ((Read-ExactCounter -Value $clip.gpuTextureNoReadbackFrames -Name 'gpuTextureNoReadbackFrames' -Label $clipName -Failures $importFailures) -le 0) {
                Add-Failure $importFailures "$clipName had gpuTextureNoReadbackFrames=$($clip.gpuTextureNoReadbackFrames); expected > 0."
            }
            if ((Read-ExactCounter -Value $clip.activeNoReadbackFrameCount -Name 'activeNoReadbackFrameCount' -Label $clipName -Failures $importFailures) -le 0) {
                Add-Failure $importFailures "$clipName had activeNoReadbackFrameCount=$($clip.activeNoReadbackFrameCount); expected > 0."
            }
            $acceptedAmazeSourceFrames = if ($null -ne $clip.cudaAmazeAcceptedTextureSourceFrameCount) {
                (Read-ExactCounter -Value $clip.cudaAmazeAcceptedTextureSourceFrameCount -Name 'cudaAmazeAcceptedTextureSourceFrameCount' -Label $clipName -Failures $importFailures)
            } else {
                (Read-ExactCounter -Value $clip.cudaAmazeTextureSourceFrameCount -Name 'cudaAmazeTextureSourceFrameCount' -Label $clipName -Failures $importFailures)
            }
            if ($acceptedAmazeSourceFrames -le 0) {
                Add-Failure $importFailures "$clipName had accepted AMaZE texture source frames=$acceptedAmazeSourceFrames; expected > 0."
            }
            if ((Read-ExactCounter -Value $clip.fallbackFrameCount -Name 'fallbackFrameCount' -Label $clipName -Failures $importFailures -Required) -ne 0) {
                Add-Failure $importFailures "$clipName had fallbackFrameCount=$($clip.fallbackFrameCount); expected 0."
            }
            if ($isSpeedProof) {
                $minSpeedFps = if ($null -ne $summary.inputs.minPresentedFps) {
                    [double]$summary.inputs.minPresentedFps
                } else {
                    24.0
                }
                # round 4 (sol major): re-applying the floor is not enough on its own -- a legacy
                # or degenerate packet whose summary.proof.speedValidated was computed under an
                # older schema (before host-load provenance existed, or a future drift) could
                # still carry a presentedFps that clears the floor while its host load was
                # provisional or unrecorded. Reject independently, per clip, rather than trusting
                # speedValidated (checked above) alone -- fail toward provisional on a missing
                # property, same stance as Get-SmokeSummaryHostLoadFields.
                #
                # round 5 (sol BLOCKER): reading hostLoadProvisional alone repeats the exact
                # inconsistency round 4 closed at the producer -- a clip carrying an explicit
                # hostLoadProvisional=false alongside a missing/blank/"unknown" hostLoadState is a
                # legacy or degenerate clip, not a clean one. sol's repro: a clip with
                # hostLoadProvisional=false and hostLoadState='unknown' passed this check
                # unrefused. Combine both properties the same way Get-SmokeSummaryHostLoadFields
                # already does above in this file, so reading the flag without the state is not
                # possible here either.
                # round 8 (sol MAJOR item 3): that fix only special-cased hostLoadState=="unknown"
                # -- a clip with hostLoadState="exceeded" and an inconsistent/fabricated
                # hostLoadProvisional=false still passed unrefused. THE CANONICAL PREDICATE
                # (identical at every one of this card's readers -- see compare-machine-perf.ps1's
                # Get-PlaybackAbLegHostLoadProvisional for the full cross-file note): clean iff
                # state=="quiet" AND provisional==false; every other combination is provisional.
                # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r1 (sol r6 B1): the ONE strict predicate on the clip row (hostLoadState exactly 'quiet',
                # hostLoadProvisional a real [bool] $false, hostLoadCollected a real [bool] $true); values assigned directly, never coerced.
                $clipHostLoadProvisionalRaw = $null; $clipHostLoadStateRaw = $null; $clipHostLoadCollectedRaw = $null
                $clipHostLoadProvisionalProperty = $clip.PSObject.Properties["hostLoadProvisional"]
                if ($null -ne $clipHostLoadProvisionalProperty) { $clipHostLoadProvisionalRaw = $clipHostLoadProvisionalProperty.Value }
                $clipHostLoadStateProperty = $clip.PSObject.Properties["hostLoadState"]
                if ($null -ne $clipHostLoadStateProperty) { $clipHostLoadStateRaw = $clipHostLoadStateProperty.Value }
                $clipHostLoadCollectedProperty = $clip.PSObject.Properties["hostLoadCollected"]
                if ($null -ne $clipHostLoadCollectedProperty) { $clipHostLoadCollectedRaw = $clipHostLoadCollectedProperty.Value }
                $clipHostLoadProvisional = -not ($clipHostLoadProvisionalRaw -is [bool] -and -not $clipHostLoadProvisionalRaw -and $clipHostLoadStateRaw -is [string] -and [string]::Equals($clipHostLoadStateRaw, 'quiet', [StringComparison]::Ordinal) -and $clipHostLoadCollectedRaw -is [bool] -and $clipHostLoadCollectedRaw)
                if ($clipHostLoadProvisional) {
                    Add-Failure $importFailures "$clipName host load was PROVISIONAL or unrecorded (hostLoadProvisional=$clipHostLoadProvisional); an fps number measured under provisional host load is not proof of speed, regardless of the floor."
                }
                if ([double]$clip.presentedFps -lt $minSpeedFps) {
                    Add-Failure $importFailures "$clipName had presentedFps=$($clip.presentedFps); expected >= $minSpeedFps for speed proof mode."
                }
            }
            else {
                $clipGlProbes = Read-ExactCounter -Value $clip.glProbeActiveCount -Name 'glProbeActiveCount' -Label $clipName -Failures $importFailures
                if ($clipGlProbes -le 0) {
                    Add-Failure $importFailures "$clipName had glProbeActiveCount=$($clip.glProbeActiveCount); expected > 0."
                }
                if ((Read-ExactCounter -Value $clip.glTextureReadbackOkCount -Name 'glTextureReadbackOkCount' -Label $clipName -Failures $importFailures) -ne $clipGlProbes) {
                    Add-Failure $importFailures "$clipName had glTextureReadbackOkCount=$($clip.glTextureReadbackOkCount) for glProbeActiveCount=$($clip.glProbeActiveCount)."
                }
                if ((Read-ExactCounter -Value $clip.glParityCheckedCount -Name 'glParityCheckedCount' -Label $clipName -Failures $importFailures) -ne $clipGlProbes) {
                    Add-Failure $importFailures "$clipName had glParityCheckedCount=$($clip.glParityCheckedCount) for glProbeActiveCount=$($clip.glProbeActiveCount)."
                }
                if ((Read-ExactCounter -Value $clip.glParityMatchCount -Name 'glParityMatchCount' -Label $clipName -Failures $importFailures) -ne $clipGlProbes) {
                    Add-Failure $importFailures "$clipName had glParityMatchCount=$($clip.glParityMatchCount) for glProbeActiveCount=$($clip.glProbeActiveCount)."
                }
                if ((Read-ExactCounter -Value $clip.glMismatchTotal -Name 'glMismatchTotal' -Label $clipName -Failures $importFailures -Required) -ne 0) {
                    Add-Failure $importFailures "$clipName had glMismatchTotal=$($clip.glMismatchTotal); expected 0."
                }
                if ((Read-ExactCounter -Value $clip.glDistinctTextureHashes -Name 'glDistinctTextureHashes' -Label $clipName -Failures $importFailures) -le 1) {
                    Add-Failure $importFailures "$clipName had glDistinctTextureHashes=$($clip.glDistinctTextureHashes); expected > 1."
                }
                if ([string]$clip.glScreenshotMethod -ne "app_internal_gl_viewport_grab") {
                    Add-Failure $importFailures "$clipName had glScreenshotMethod='$($clip.glScreenshotMethod)'; expected app_internal_gl_viewport_grab."
                }
                $clipRendererMatched = $false
                foreach ($renderer in @($clip.glRendererDescriptions | ForEach-Object { [string]$_ })) {
                    if ($renderer -match $RequiredGpuNamePattern) {
                        $clipRendererMatched = $true
                        break
                    }
                }
                if (!$clipRendererMatched) {
                    Add-Failure $importFailures "$clipName had no GL renderer matching '$RequiredGpuNamePattern': $((@($clip.glRendererDescriptions) | ForEach-Object { [string]$_ }) -join '; ')"
                }
                if (@($clip.glBackendArtifacts).Count -le 0) {
                    Add-Failure $importFailures "$clipName did not include a backend DLL hash artifact."
                }
            }
        }
    }

    $packetHash = if ($packetItem) { Get-FileSha256 -Path $packetItem.FullName } else { $null }
    $status = if ($importFailures.Count -eq 0) { "success" } else { "failed" }
    $result = [pscustomobject]@{
        schema = "mlvapp-ultramagnus-p3-evidence-import.v1"
        importedAtUtc = (Get-Date).ToUniversalTime().ToString("o")
        status = $status
        packet = [pscustomobject]@{
            path = $packetResolved
            length = if ($packetItem) { $packetItem.Length } else { $null }
            sha256 = $packetHash
        }
        extractedTo = $extractRoot
        manifest = if ($manifest) { $manifestPath } else { $null }
        summary = if ($summary) { $summaryPath } else { $null }
        source = if ($manifest) { $manifest.source } else { $null }
        proof = if ($manifest) { $manifest.proof } else { $null }
        warnings = @($importWarnings)
        failures = @($importFailures)
    }

    Write-JsonFile -Value $result -Path (Join-Path $extractRoot "import-result.json")
    Write-JsonFile -Value $result -Path (Join-Path $destinationRootResolved "latest-import.json")
    $result | ConvertTo-Json -Depth 12
    if ($status -eq "success") {
        exit 0
    }
    exit 2
}

$repo = (Resolve-Path -LiteralPath $RepoRoot).Path
$smokeScript = Join-Path $repo "tools\profiling\run-release-gui-smoke.ps1"
$releaseExe = Join-Path $repo "platform\qt\build-release\release\MLVApp.exe"
$receiptPath = Resolve-RepoPath -Root $repo -Path $Receipt
$outputRootResolved = Resolve-RepoPath -Root $repo -Path $OutputRoot
$importOutputRootResolved = Resolve-RepoPath -Root $repo -Path $ImportOutputRoot

if (![string]::IsNullOrWhiteSpace($ImportEvidencePacket)) {
    Import-EvidencePacket `
        -PacketPath $ImportEvidencePacket `
        -DestinationRoot $importOutputRootResolved `
        -Repo $repo `
        -ExpectedHostName $ExpectedHostName `
        -RequiredGpuNamePattern $RequiredGpuNamePattern `
        -AllowRepoHeadMismatch ([bool]$AllowRepoHeadMismatch)
}

$stamp = Get-Date -Format "yyyyMMddTHHmmss"
$runRoot = Join-Path $outputRootResolved $stamp
$summaryPath = Join-Path $runRoot "summary.json"
$latestPath = Join-Path $outputRootResolved "latest.json"
$failures = [System.Collections.Generic.List[string]]::new()
$warnings = [System.Collections.Generic.List[string]]::new()

if (!(Test-Path -LiteralPath $smokeScript)) {
    Add-Failure $failures "Missing GUI smoke script: $smokeScript"
}
if (!(Test-Path -LiteralPath $receiptPath)) {
    Add-Failure $failures "Missing receipt: $receiptPath"
}

# The no-readback path REQUIRES raw-fix processing (and hence Dual ISO recon) to be enabled:
# rawFixesEnabled=0 sets fix_raw=0, which early-returns the entire LLRawProc apply BEFORE the Dual
# ISO recon block (src/mlv/llrawproc/llrawproc.c:1776), so there is no recon-only bayer to present
# and no-readback CORRECTLY does not arm. Parse the receipt so the per-clip assertions expect arming
# ONLY when raw fixes are on; with raw fixes off they assert the correct "not-armed" outcome instead
# of false-failing. (Default receipt FastProxy.marxml has rawFixesEnabled=1.)
$receiptRawFixesEnabled = $true
if (Test-Path -LiteralPath $receiptPath) {
    try {
        [xml]$receiptXml = Get-Content -LiteralPath $receiptPath -Raw
        $rfeNode = $receiptXml.SelectSingleNode('//rawFixesEnabled')
        if ($rfeNode -and ([string]$rfeNode.InnerText).Trim() -eq '0') { $receiptRawFixesEnabled = $false }
    } catch {
        [void]$warnings.Add("Could not parse rawFixesEnabled from receipt '$receiptPath'; assuming enabled.")
    }
}

$hostName = [Environment]::MachineName
$sessionInfo = [pscustomobject]@{
    sessionName = $env:SESSIONNAME
    processSessionId = (Get-Process -Id $PID).SessionId
    userInteractive = [Environment]::UserInteractive
}
if (!$AllowNonUltraMagnus -and $hostName -ine $ExpectedHostName) {
    $hostMessage = "Host is '$hostName'; expected '$ExpectedHostName'. Use -AllowNonUltraMagnus only for dry plumbing checks."
    if ($DryRun) {
        [void]$warnings.Add($hostMessage)
    }
    else {
        Add-Failure $failures $hostMessage
    }
}
if (!$DryRun -and [int]$sessionInfo.processSessionId -eq 0) {
    Add-Failure $failures "Validator is running in Session 0; GL no-readback validation requires an interactive console session."
}
if (!$DryRun -and [string]$sessionInfo.sessionName -match '^Services$') {
    Add-Failure $failures "Validator SESSIONNAME is '$($sessionInfo.sessionName)'; GL no-readback validation requires the console user session."
}

$nvidiaSmi = Get-Command nvidia-smi -ErrorAction SilentlyContinue
$gpuRows = @()
if ($nvidiaSmi) {
    $queryOutput = & $nvidiaSmi.Source --query-gpu=name,driver_version,memory.total --format=csv,noheader 2>&1
    if ($LASTEXITCODE -eq 0) {
        foreach ($line in $queryOutput) {
            $parts = ([string]$line).Split(",") | ForEach-Object { $_.Trim() }
            if ($parts.Count -ge 3) {
                $gpuRows += [pscustomobject]@{
                    name = $parts[0]
                    driverVersion = $parts[1]
                    memoryTotal = $parts[2]
                }
            }
        }
    }
    else {
        Add-Failure $failures "nvidia-smi failed: $($queryOutput -join ' ')"
    }
}
else {
    $gpuMessage = "nvidia-smi was not found; P3 CUDA/GL validation needs the UltraMagnus NVIDIA stack."
    if ($DryRun) {
        [void]$warnings.Add($gpuMessage)
    }
    else {
        Add-Failure $failures $gpuMessage
    }
}

if ($gpuRows.Count -gt 0 -and !$AllowGpuNameMismatch) {
    $matchedGpu = $false
    foreach ($gpu in $gpuRows) {
        if ($gpu.name -match $RequiredGpuNamePattern) {
            $matchedGpu = $true
            break
        }
    }
    if (!$matchedGpu) {
        $gpuMatchMessage = "No GPU name matched '$RequiredGpuNamePattern': $($gpuRows.name -join '; ')"
        if ($DryRun) {
            [void]$warnings.Add($gpuMatchMessage)
        }
        else {
            Add-Failure $failures $gpuMatchMessage
        }
    }
}

$resolvedClips = @()
if ($ClipPaths.Count -gt 0) {
    foreach ($clipPath in $ClipPaths) {
        $resolvedClips += Resolve-RepoPath -Root $repo -Path $clipPath
    }
}
else {
    foreach ($clipName in $ClipNames) {
        $resolvedClips += Join-Path $ClipRoot $clipName
    }
}

foreach ($clip in $resolvedClips) {
    if (!(Test-Path -LiteralPath $clip)) {
        $clipMessage = "Missing clip: $clip"
        if ($DryRun) {
            [void]$warnings.Add($clipMessage)
        }
        else {
            Add-Failure $failures $clipMessage
        }
    }
}

$releaseInfo = $null
$releaseHash = $null
$adapterUsed = @()
$qtBinResolution = $null
$mingwBinResolution = $null

if ($failures.Count -eq 0 -and !$DryRun -and !$SkipBuild) {
    $qtBinResolution = Resolve-BinDirectory `
        -Label "Qt bin" `
        -ExplicitPath $QtBin `
        -EnvironmentVariableNames @("MLVAPP_QT_BIN", "QT_BIN") `
        -DefaultPath "C:\Qt\6.10.2\mingw_64\bin" `
        -RequiredTool "qmake.exe"
    $mingwBinResolution = Resolve-BinDirectory `
        -Label "MinGW bin" `
        -ExplicitPath $MingwBin `
        -EnvironmentVariableNames @("MLVAPP_MINGW_BIN", "MINGW_BIN") `
        -DefaultPath "C:\Qt\Tools\mingw1310_64\bin" `
        -RequiredTool "mingw32-make.exe"

    if ($null -eq $qtBinResolution.path) {
        Add-Failure $failures "Could not resolve Qt bin directory with qmake.exe. Fallback order: -QtBin, MLVAPP_QT_BIN, QT_BIN, C:\Qt\6.10.2\mingw_64\bin."
    }
    if ($null -eq $mingwBinResolution.path) {
        Add-Failure $failures "Could not resolve MinGW bin directory with mingw32-make.exe. Fallback order: -MingwBin, MLVAPP_MINGW_BIN, MINGW_BIN, C:\Qt\Tools\mingw1310_64\bin."
    }

    if ($failures.Count -eq 0) {
        $env:PATH = "$($mingwBinResolution.path);$($qtBinResolution.path);" + $env:PATH
        $makeExe = Join-Path $mingwBinResolution.path "mingw32-make.exe"
        & $makeExe -C (Join-Path $repo "platform\qt\build-release") -B release -j4
        if ($LASTEXITCODE -ne 0) {
            Add-Failure $failures "Release build failed with exit code $LASTEXITCODE."
        }
    }
}

if (Test-Path -LiteralPath $releaseExe) {
    $item = Get-Item -LiteralPath $releaseExe
    $releaseInfo = [pscustomobject]@{
        fullName = $item.FullName
        lastWriteTime = $item.LastWriteTime
        length = $item.Length
    }
    $releaseHash = (Get-FileHash -LiteralPath $releaseExe -Algorithm SHA256).Hash
    # NA-8: this script never writes the owner's per-app GPU preference. MLVApp.exe requests the discrete
    # GPU itself (NvOptimusEnablement / AmdPowerXpressRequestHighPerformance in platform/qt/main.cpp); the
    # adapter it actually got is asserted after the clip loop from the app's own GL_RENDERER (read-only).
}
else {
    $exeMessage = "Missing release executable: $releaseExe"
    if ($DryRun) {
        [void]$warnings.Add($exeMessage)
    }
    else {
        Add-Failure $failures $exeMessage
    }
}

$clipResults = @()
$plannedCommands = @()
$gpuPlaybackReconBackendLiteral = "'" + (($GpuPlaybackReconBackend -replace "'", "''")) + "'"

if ($failures.Count -eq 0) {
    New-Item -ItemType Directory -Force -Path $runRoot | Out-Null

    foreach ($clip in $resolvedClips) {
        $clipItem = Get-Item -LiteralPath $clip
        $clipStem = [System.IO.Path]::GetFileNameWithoutExtension($clipItem.Name)
        $clipOutput = Join-Path $runRoot ($clipStem + "-p3-texture-present.json")
        $screenshots = Join-Path $runRoot ($clipStem + "-screenshots")
        $invokeScript = Join-Path $runRoot ("invoke-" + $clipStem + ".ps1")
        # wb-523ca500 P3: the in-app eligibility guard now ADMITS the proven HQ
        # Dual ISO config class (interp==1, alias==1, fullres==1, chroma==0) by
        # DEFAULT for arbitrary is_bright/ev/black_delta, so the real (non-base,
        # auto-corrected) live state enters the no-readback path WITHOUT the legacy
        # MLVAPP_GPU_PLAYBACK_RECON_ALLOW_ANY_HQ_STATE diagnostic env (that env is
        # now a no-op superset and is intentionally NOT set here).
        #
        # Correctness mode samples the heavy GL-vs-CPU-oracle parity check. Speed-leg mode
        # disables that oracle so cadence/FPS reflects the no-readback path itself.
        $envEntries = @(
            "MLVAPP_GPU_PLAYBACK_RECON=1",
            "MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT=1",
            "MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT=1",
            "QT_OPENGL=desktop"
        )
        if ($SpeedLeg) {
            $envEntries += "MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT=0"
        }
        else {
            $envEntries += "MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT=1"
            $envEntries += "MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT_SAMPLE_EVERY=$ValidationSampleEvery"
        }
        if ($CudaAmazeLiveTileStreams -gt 0) {
            $envEntries += "MLVAPP_CUDA_AMAZE_LIVE_TILE_STREAMS=$CudaAmazeLiveTileStreams"
        }
        if ($CudaAmazeFastLaunchChecks) {
            $envEntries += "MLVAPP_CUDA_AMAZE_LIVE_FAST_LAUNCH_CHECKS=1"
        }
        if ($CudaAmazeLiveDirectRgbaStore) {
            $envEntries += "MLVAPP_CUDA_AMAZE_LIVE_DIRECT_RGBA_STORE=1"
        }
        if ($GpuPlaybackReconRetainDeviceOutput) {
            $envEntries += "MLVAPP_GPU_PLAYBACK_RECON_RETAIN_DEVICE_OUTPUT=1"
        }
        if ($GpuTexNrAcquireLatestReady) {
            $envEntries += "MLVAPP_GPU_TEX_NR_ACQUIRE_LATEST_READY=1"
        }
        if ($GpuTexNrImmediateDrainReady) {
            $envEntries += "MLVAPP_GPU_TEX_NR_IMMEDIATE_DRAIN_READY=1"
        }
        if ($GpuTexNrImmediateDrainMax -gt 0) {
            $envEntries += "MLVAPP_GPU_TEX_NR_IMMEDIATE_DRAIN_MAX=$GpuTexNrImmediateDrainMax"
        }
        if ($Phase3FrameSlots -gt 0) {
            $envEntries += "MLVAPP_PHASE3_FRAME_SLOT_COUNT=$Phase3FrameSlots"
        }
        if ($PlaybackTimerPollMs -gt 0) {
            $envEntries += "MLVAPP_PLAYBACK_TIMER_POLL_MS=$PlaybackTimerPollMs"
        }
        if ($PlaybackRenderLookaheadFrames -gt 0) {
            $envEntries += "MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES=$PlaybackRenderLookaheadFrames"
        }
        $envListLiteral = "@(" + (($envEntries | ForEach-Object { "'" + (($_ -replace "'", "''")) + "'" }) -join ",") + ")"
        $expectedScaleRequest = -1
        [void][int]::TryParse($ScaleFactor, [ref]$expectedScaleRequest)
        $dropFrameModeLiteral = "'" + (($DropFrameMode -replace "'", "''")) + "'"
        $invokeText = @"
`$ErrorActionPreference = 'Stop'
`$envList = $envListLiteral
`$smokeParams = @{
    RepoRoot = '$repo'
    ExePath = '$releaseExe'
    ClipPath = '$($clipItem.FullName)'
    Output = '$clipOutput'
    Receipt = '$receiptPath'
    Seconds = $Seconds
    DropFrameMode = $dropFrameModeLiteral
    SettleMs = $SettleMs
    FrameTelemetry = `$true
    CaptureScreenshot = `$true
    FailOnColorArtifact = `$true
    DetectPlaybackArtifacts = `$true
    ScreenshotOutputDir = '$screenshots'
    Scope = 'none'
    PlaybackDebayer = 'amaze'
    PlaybackProcessing = 'subset'
    GpuPreviewProcessing = 'gpu'
    GpuAmazeTexturePresent = `$true
    ScaleFactor = '$ScaleFactor'
    QualityMode = '$QualityMode'
    GpuPlaybackReconBackend = $gpuPlaybackReconBackendLiteral
    ExpectedScaleRequest = $expectedScaleRequest
    ExpectedVisualScaleRequest = $expectedScaleRequest
    ExpectedQualityMode = ([int]'$QualityMode')
    RequireLookAssist = `$false
    PreserveExperimentalEnvironment = `$true
    DisableLookAssist = `$true
    EnablePhase3QualityModes = `$true
    ExtraEnvironment = `$envList
}
& '$smokeScript' @smokeParams
exit `$LASTEXITCODE
"@
        $plannedCommands += [pscustomobject]@{
            clip = $clipItem.FullName
            invokeScript = $invokeScript
            output = $clipOutput
            screenshots = $screenshots
        }

        if ($DryRun) {
            $clipResults += [pscustomobject]@{
                clip = $clipItem.FullName
                status = "planned"
                output = $clipOutput
                screenshots = $screenshots
            }
            continue
        }

        $invokeText | Set-Content -LiteralPath $invokeScript -Encoding UTF8
        & pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $invokeScript
        $smokeExit = $LASTEXITCODE

        $clipFailures = [System.Collections.Generic.List[string]]::new()
        if ($smokeExit -ne 0) {
            Add-Failure $clipFailures "GUI smoke exited with code $smokeExit."
        }
        if (!(Test-Path -LiteralPath $clipOutput)) {
            Add-Failure $clipFailures "Smoke result JSON was not written."
        }

        $result = $null
        $gpuSummary = $null
        $noReadbackFrames = 0
        $textureReadbackFrames = 0
        $noReadbackCandidateFrameCount = 0
        $readbackCandidateFrameCount = 0
        $activeNoReadbackFrameCount = 0
        $cudaTextureSourceFrameCount = 0
        $fallbackFrameCount = 0
        $cudaAmazeTextureSourceFrameCount = 0
        $cudaAmazeDirectTextureSourceFrameCount = 0
        $cudaAmazeRetainedTextureSourceFrameCount = 0
        $cudaAmazeAcceptedTextureSourceFrameCount = 0
        $borrowedNoReadbackInputFrameCount = 0
        $ownedNoReadbackInputFrameCount = 0
        $earlyReleasedNoReadbackInputFrameCount = 0
        $noReadbackFallbackReasons = [ordered]@{}
        $frameFlagRefusals = [ordered]@{}
        $logPath = $null
        $glOutputProof = $null
        $glProbeActiveCount = 0
        $glTextureReadbackOkCount = 0
        $glParityCheckedCount = 0
        $glParityMatchCount = 0
        $glMismatchTotal = 0
        $glDistinctTextureHashes = 0
        $glRendererDescriptions = @()
        $glBackendArtifacts = @()
        $glScreenshotMethod = $null
        $textureUploadMsValues = [System.Collections.Generic.List[double]]::new()
        $textureKernelMsValues = [System.Collections.Generic.List[double]]::new()
        $textureInteropMsValues = [System.Collections.Generic.List[double]]::new()
        $textureTotalMsValues = [System.Collections.Generic.List[double]]::new()
        $textureWallMsValues = [System.Collections.Generic.List[double]]::new()
        $textureHostGapMsValues = [System.Collections.Generic.List[double]]::new()
        $textureContextMsValues = [System.Collections.Generic.List[double]]::new()
        $textureSetupMsValues = [System.Collections.Generic.List[double]]::new()
        $textureReconWallMsValues = [System.Collections.Generic.List[double]]::new()
        $textureAmazeWallMsValues = [System.Collections.Generic.List[double]]::new()
        $texturePostMsValues = [System.Collections.Generic.List[double]]::new()

        $resultTextStanding = $null
        if (Test-Path -LiteralPath $clipOutput) {
            # adversary-ac6205bd.json A2/A5: one BOM-aware read, parsed with -NoEnumerate (a singleton root stays an array); the same text is judged by
            # VenueChain.psm1 ConvertFrom-VenueSmokeResultText (repeated member, root not one object, uncollected sample) below, beside the block reader
            # adversary-c2bbe5f8.json A5: a result that cannot be read is a recorded clip failure (and reads unknown below), never a throw that loses the row
            $resultText = ''
            try {
                $resultBytes = [IO.File]::ReadAllBytes($clipOutput)
                $resultText = [IO.StreamReader]::new([IO.MemoryStream]::new($resultBytes), [Text.UTF8Encoding]::new($false), $true).ReadToEnd()
            }
            catch { Add-Failure $clipFailures ("The smoke result JSON could not be read: " + ($_.Exception.Message -replace '\s+', ' ')) }
            $resultTextStanding = ConvertFrom-VenueSmokeResultText -Text $resultText
            # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A9): a text the object parser refuses (hostLoad beside HostLoad,
            # malformed JSON) is a recorded clip failure, never a throw: the object reads null and the text reader's refusal still reaches the row.
            $result = $null
            try { $result = ConvertFrom-Json -InputObject $resultText -NoEnumerate }
            catch { Add-Failure $clipFailures ("The smoke result JSON could not be parsed: " + ($_.Exception.Message -replace '\s+', ' ')) }
            # GUI-SMOKE-COUNTER-EXACT-READ-SIBLINGS-1 (adversary 69828b64 A2): a fraction the parser rounded to a whole number reads as its own text
            try { Restore-GuiSmokeJsonNumberText -Object $result -Text $resultText }
            catch { $result = $null; Add-Failure $clipFailures ("The smoke result JSON could not be read exactly: " + ($_.Exception.Message -replace '\s+', ' ')) }
            if ($result -is [System.Collections.IList]) { Add-Failure $clipFailures "The smoke result JSON is not one object."; $result = $null }
            if (-not $result.validation.ok) {
                Add-Failure $clipFailures ("Wrapper validation failed: " + (($result.validation.failures | ForEach-Object { [string]$_ }) -join "; "))
            }
            if ($result.process.exitCode -ne 0) {
                Add-Failure $clipFailures "MLVApp process exit code was $($result.process.exitCode)."
            }
            $logPath = $result.log.path
            $glOutputProof = $result.visualQuality.glOutputProof
            # adversary 69828b64 A4: with raw fixes off no active probe is the pass, so there an absent proof object is a failure, never a count of 0
            if (-not $glOutputProof -and -not $receiptRawFixesEnabled) {
                Add-Failure $clipFailures "glOutputProof activeProbeCount is missing (the smoke result has no glOutputProof); a missing counter is never read as 0."
            }
            if ($glOutputProof) {
                # with raw fixes off no active probe is the pass, so there a missing count is a failure
                $glProbeActiveCount = Read-ExactCounter -Value $glOutputProof.activeProbeCount -Name 'activeProbeCount' -Label 'glOutputProof' -Failures $clipFailures -Required:(-not $receiptRawFixesEnabled)
                $glTextureReadbackOkCount = Read-ExactCounter -Value $glOutputProof.textureReadbackOkCount -Name 'textureReadbackOkCount' -Label 'glOutputProof' -Failures $clipFailures
                $glParityCheckedCount = Read-ExactCounter -Value $glOutputProof.parityCheckedCount -Name 'parityCheckedCount' -Label 'glOutputProof' -Failures $clipFailures
                $glParityMatchCount = Read-ExactCounter -Value $glOutputProof.parityMatchCount -Name 'parityMatchCount' -Label 'glOutputProof' -Failures $clipFailures
                $glMismatchTotal = Read-ExactCounter -Value $glOutputProof.mismatchCountTotal -Name 'mismatchCountTotal' -Label 'glOutputProof' -Failures $clipFailures -Required:($receiptRawFixesEnabled -and -not $SpeedLeg)
                $glDistinctTextureHashes = Read-ExactCounter -Value $glOutputProof.distinctTextureHashes -Name 'distinctTextureHashes' -Label 'glOutputProof' -Failures $clipFailures
                $glRendererDescriptions = @($glOutputProof.rendererDescriptions | ForEach-Object { [string]$_ })
                $glScreenshotMethod = [string]$glOutputProof.screenshotMethod
                foreach ($backendPath in @($glOutputProof.backendResolvedPaths | ForEach-Object { [string]$_ })) {
                    if ([string]::IsNullOrWhiteSpace($backendPath) -or $backendPath -eq "none") {
                        continue
                    }
                    if (!(Test-Path -LiteralPath $backendPath)) {
                        Add-Failure $clipFailures "Backend DLL path from GL probe does not exist on evidence host: $backendPath"
                        continue
                    }
                    $backendItem = Get-Item -LiteralPath $backendPath
                    $glBackendArtifacts += [pscustomobject]@{
                        path = $backendItem.FullName
                        length = $backendItem.Length
                        sha256 = Get-FileSha256 -Path $backendItem.FullName
                    }
                }
            }
        }

        if ($logPath -and (Test-Path -LiteralPath $logPath)) {
            $gpuFrameLines = Select-String -LiteralPath $logPath -Pattern "playback_smoke\.gpu_frame"
            foreach ($line in $gpuFrameLines) {
                $frame = Convert-PlaybackLogLineToObject -Line $line.Line
                if (Test-FrameFlagSet -Frame $frame -Name 'texture_no_readback_candidate' -Refusals $frameFlagRefusals -Required:(-not $receiptRawFixesEnabled)) {
                    $noReadbackCandidateFrameCount++
                }
                if (Test-FrameFlagSet -Frame $frame -Name 'texture_readback_candidate' -Refusals $frameFlagRefusals) {
                    $readbackCandidateFrameCount++
                }
                if (Test-FrameFlagSet -Frame $frame -Name 'texture_no_readback_active' -Refusals $frameFlagRefusals -Required:(-not $receiptRawFixesEnabled)) {
                    $activeNoReadbackFrameCount++
                }
                if ([string]$frame.texture_source -eq "cuda_gl_r16_texture") {
                    $cudaTextureSourceFrameCount++
                }
                if ([string]$frame.texture_source -eq "cuda_gl_rgba16_amaze_texture") {
                    $cudaAmazeTextureSourceFrameCount++
                }
                if ([string]$frame.texture_source -eq "cuda_device_bayer16_rgba16_amaze_texture") {
                    $cudaAmazeDirectTextureSourceFrameCount++
                }
                if ([string]$frame.texture_source -eq "cuda_retained_device_bayer16_rgba16_amaze_texture") {
                    $cudaAmazeRetainedTextureSourceFrameCount++
                }
                if ([string]$frame.texture_source -eq "cuda_gl_rgba16_amaze_texture" -or
                    [string]$frame.texture_source -eq "cuda_device_bayer16_rgba16_amaze_texture" -or
                    [string]$frame.texture_source -eq "cuda_retained_device_bayer16_rgba16_amaze_texture") {
                    $cudaAmazeAcceptedTextureSourceFrameCount++
                }
                if (Test-FrameFlagSet -Frame $frame -Name 'r16_amaze_skip_input_borrowed' -Refusals $frameFlagRefusals) {
                    $borrowedNoReadbackInputFrameCount++
                }
                if (Test-FrameFlagSet -Frame $frame -Name 'gpu_tex_nr_owned_input' -Refusals $frameFlagRefusals) {
                    $ownedNoReadbackInputFrameCount++
                }
                if (Test-FrameFlagSet -Frame $frame -Name 'gpu_tex_nr_release_before_present' -Refusals $frameFlagRefusals) {
                    $earlyReleasedNoReadbackInputFrameCount++
                }
                Add-NullableDouble $textureUploadMsValues $frame.texture_upload_ms
                Add-NullableDouble $textureKernelMsValues $frame.texture_kernel_ms
                Add-NullableDouble $textureInteropMsValues $frame.texture_interop_ms
                Add-NullableDouble $textureTotalMsValues $frame.texture_total_ms
                Add-NullableDouble $textureWallMsValues $frame.texture_wall_ms
                Add-NullableDouble $textureHostGapMsValues $frame.texture_host_gap_ms
                Add-NullableDouble $textureContextMsValues $frame.texture_context_ms
                Add-NullableDouble $textureSetupMsValues $frame.texture_setup_ms
                Add-NullableDouble $textureReconWallMsValues $frame.texture_recon_wall_ms
                Add-NullableDouble $textureAmazeWallMsValues $frame.texture_amaze_wall_ms
                Add-NullableDouble $texturePostMsValues $frame.texture_post_ms
                if ([string]$frame.texture_source -match "fallback") {
                    $fallbackFrameCount++
                }
                $fallbackReason = [string]$frame.texture_no_readback_fallback_reason
                if (![string]::IsNullOrWhiteSpace($fallbackReason) -and $fallbackReason -ne "none") {
                    if (!$noReadbackFallbackReasons.Contains($fallbackReason)) {
                        $noReadbackFallbackReasons[$fallbackReason] = 0
                    }
                    $noReadbackFallbackReasons[$fallbackReason] = [int]$noReadbackFallbackReasons[$fallbackReason] + 1
                }
            }
            $summaryLine = Select-String -LiteralPath $logPath -Pattern "playback_smoke\.gpu_summary" | Select-Object -Last 1
            if ($summaryLine) {
                $gpuSummary = Convert-PlaybackLogLineToObject -Line $summaryLine.Line
                # with raw fixes off a count of 0 is the pass, so there a missing count is a failure
                $noReadbackFrames = Read-ExactCounter -Value $gpuSummary.gpu_texture_no_readback_frames -Name 'gpu_texture_no_readback_frames' `
                    -Label 'playback_smoke.gpu_summary' -Failures $clipFailures -Required:(-not $receiptRawFixesEnabled)
                $textureReadbackFrames = Read-ExactCounter -Value $gpuSummary.gpu_texture_readback_frames -Name 'gpu_texture_readback_frames' `
                    -Label 'playback_smoke.gpu_summary' -Failures $clipFailures
            }
            else {
                Add-Failure $clipFailures "Missing playback_smoke.gpu_summary line."
            }
            foreach ($refusal in $frameFlagRefusals.Values) { Add-Failure $clipFailures $refusal }
        }
        elseif ($logPath) {
            Add-Failure $clipFailures "Smoke log path does not exist: $logPath"
        }
        else {
            Add-Failure $clipFailures "Smoke result did not report a log path."
        }

        # round 4 (sol major): computed here, ahead of the SpeedLeg floor check below that needs
        # it -- it used to be computed only after $clipFailures was finalized, so a loaded host
        # that dragged presented_fps under the hard floor was recorded as a genuine clipFailures
        # entry, conflating "we couldn't get a clean signal" with "the build is broken", exactly
        # backwards from this card's own rule that host load MARKS, never fails, a run.
        $hostLoadFields = Get-SmokeSummaryHostLoadFields -HostLoad $(if ($result) { , $result.hostLoad } else { $null })
        # adversary-ac6205bd.json A2: the smoke result's TEXT must read clean too (a repeated member keeps the last value in the parsed object)
        if ($null -ne $resultTextStanding) {
            $textProvisionalRaw = $resultTextStanding.provisional; $textStateRaw = $resultTextStanding.state; $textCollectedRaw = $resultTextStanding.collected
            $textProvisional = -not ($textProvisionalRaw -is [bool] -and -not $textProvisionalRaw -and $textStateRaw -is [string] -and [string]::Equals($textStateRaw, 'quiet', [StringComparison]::Ordinal) -and $textCollectedRaw -is [bool] -and $textCollectedRaw)
            # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A8): collected reports snapshot collection only (both readers must see
            # every snapshot collected), never forced false because the run was provisional: an exceeded, fully collected clip keeps collected=true.
            $bothCollected = ($hostLoadFields.collected -is [bool] -and $hostLoadFields.collected -and $textCollectedRaw -is [bool] -and $textCollectedRaw)
            if ($textProvisional) {
                $hostLoadFields = [pscustomobject]@{ provisional = $true; state = $(if ([string]$textStateRaw) { [string]$textStateRaw } else { 'unknown' }); collected = $bothCollected; reason = "smoke result text: $($resultTextStanding.reason)" }
            }
            else {
                $hostLoadFields = [pscustomobject]@{ provisional = $hostLoadFields.provisional; state = $hostLoadFields.state; collected = $bothCollected; reason = $hostLoadFields.reason }
            }
        }

        if ($receiptRawFixesEnabled) {
            if ($noReadbackFrames -le 0) {
                Add-Failure $clipFailures "gpu_texture_no_readback_frames was $noReadbackFrames; expected > 0."
            }
            if ($noReadbackCandidateFrameCount -le 0) {
                Add-Failure $clipFailures "No per-frame telemetry reported texture_no_readback_candidate=1."
            }
            if ($activeNoReadbackFrameCount -le 0) {
                Add-Failure $clipFailures "No per-frame telemetry reported texture_no_readback_active=1."
            }
            if ($cudaTextureSourceFrameCount -gt 0) {
                Add-Failure $clipFailures "Observed $cudaTextureSourceFrameCount legacy texture_source=cuda_gl_r16_texture frame(s); expected AMaZE RGBA texture source only."
            }
            if ($cudaAmazeAcceptedTextureSourceFrameCount -le 0) {
                Add-Failure $clipFailures "No per-frame telemetry reported an accepted AMaZE texture source (cuda_gl_rgba16_amaze_texture, cuda_device_bayer16_rgba16_amaze_texture, or cuda_retained_device_bayer16_rgba16_amaze_texture)."
            }
            if ($activeNoReadbackFrameCount -gt 0 -and $cudaAmazeAcceptedTextureSourceFrameCount -ne $activeNoReadbackFrameCount) {
                Add-Failure $clipFailures "Only $cudaAmazeAcceptedTextureSourceFrameCount/$activeNoReadbackFrameCount active no-readback frame(s) used an accepted AMaZE texture source."
            }
            if ($fallbackFrameCount -gt 0) {
                Add-Failure $clipFailures "Observed $fallbackFrameCount fallback frame(s); P3 no-readback validation requires no fallback frames."
            }
            if ($SpeedLeg) {
                $presentedFpsValue = if ($result) { [double]$result.log.summary.presented_fps } else { 0.0 }
                if ($presentedFpsValue -lt $MinPresentedFps) {
                    if ($hostLoadFields.provisional) {
                        [void]$warnings.Add((
                            "Speed leg presented_fps={0:N3} was below hard floor {1:N3} fps, but " +
                            "host load was PROVISIONAL (state=$($hostLoadFields.state) " +
                            "reason=$($hostLoadFields.reason)); this is not evidence the build is " +
                            "slow, only that this run's fps is not a trustworthy signal. Rerun on " +
                            "a quiet host."
                        ) -f $presentedFpsValue, $MinPresentedFps)
                    }
                    else {
                        Add-Failure $clipFailures ("Speed leg presented_fps={0:N3} was below hard floor {1:N3} fps." -f $presentedFpsValue, $MinPresentedFps)
                    }
                }
                if (($borrowedNoReadbackInputFrameCount + $ownedNoReadbackInputFrameCount) -le 0) {
                    Add-Failure $clipFailures "Speed leg did not report borrowed or owned no-readback input frames; expected r16_amaze_skip_input_borrowed=1 or gpu_tex_nr_owned_input=1."
                }
            }
        }
        else {
            # rawFixesEnabled=0 -> fix_raw=0 -> the LLRawProc apply early-returns BEFORE the Dual ISO
            # recon block (src/mlv/llrawproc/llrawproc.c:1776), so there is no recon-only bayer and the
            # no-readback path CORRECTLY does not arm. Assert that correct outcome instead of failing.
            if ($noReadbackFrames -gt 0) {
                Add-Failure $clipFailures "rawFixesEnabled=0 but gpu_texture_no_readback_frames=$noReadbackFrames; no-readback must NOT arm without raw-fix recon."
            }
            if ($noReadbackCandidateFrameCount -gt 0) {
                Add-Failure $clipFailures "rawFixesEnabled=0 but texture_no_readback_candidate appeared in $noReadbackCandidateFrameCount frame(s); no-readback must NOT arm without raw-fix recon."
            }
            if ($activeNoReadbackFrameCount -gt 0) {
                Add-Failure $clipFailures "rawFixesEnabled=0 but texture_no_readback_active appeared in $activeNoReadbackFrameCount frame(s); no-readback must NOT present without raw-fix recon."
            }
            if ($cudaTextureSourceFrameCount -gt 0) {
                Add-Failure $clipFailures "rawFixesEnabled=0 but texture_source=cuda_gl_r16_texture appeared in $cudaTextureSourceFrameCount frame(s); no-readback must NOT present without raw-fix recon."
            }
            if ($glProbeActiveCount -gt 0) {
                Add-Failure $clipFailures "rawFixesEnabled=0 but GL no-readback probe rows were active ($glProbeActiveCount); no-readback must NOT present without raw-fix recon."
            }
            [void]$warnings.Add("rawFixesEnabled=0: no-readback correctly not armed (Dual ISO recon disabled); no-readback arming and GL no-readback proof assertions skipped. Use a raw-fixes-on receipt (e.g. FastProxy.marxml) to validate the no-readback path.")
        }
        if ($receiptRawFixesEnabled -and -not $SpeedLeg) {
            if ($null -eq $glOutputProof) {
                Add-Failure $clipFailures "Smoke result did not include visualQuality.glOutputProof."
            }
            else {
                if (-not [bool]$glOutputProof.requested) {
                    Add-Failure $clipFailures "GL output proof was not requested by the smoke wrapper."
                }
                if ($glProbeActiveCount -le 0) {
                    Add-Failure $clipFailures "No active GL output probe rows were logged."
                }
                if ($glProbeActiveCount -gt 0 -and $glTextureReadbackOkCount -ne $glProbeActiveCount) {
                    Add-Failure $clipFailures "GL texture readback did not succeed for every probe ($glTextureReadbackOkCount/$glProbeActiveCount)."
                }
                if ($glProbeActiveCount -gt 1 -and $glDistinctTextureHashes -le 1) {
                    Add-Failure $clipFailures "GL texture content did not advance: distinctTextureHashes=$glDistinctTextureHashes."
                }
                if ($glProbeActiveCount -gt 0 -and $glParityCheckedCount -ne $glProbeActiveCount) {
                    Add-Failure $clipFailures "GL texture parity was not checked for every probe ($glParityCheckedCount/$glProbeActiveCount)."
                }
                if ($glProbeActiveCount -gt 0 -and $glParityMatchCount -ne $glProbeActiveCount) {
                    Add-Failure $clipFailures "GL texture parity did not match the CPU oracle for every probe ($glParityMatchCount/$glProbeActiveCount; mismatches=$glMismatchTotal)."
                }
                if ($glMismatchTotal -ne 0) {
                    Add-Failure $clipFailures "GL texture parity mismatch count was $glMismatchTotal; expected 0."
                }
                if ($glScreenshotMethod -ne "app_internal_gl_viewport_grab") {
                    Add-Failure $clipFailures "Color scan screenshot method was '$glScreenshotMethod'; expected app_internal_gl_viewport_grab."
                }
                $rendererMatched = $false
                foreach ($renderer in $glRendererDescriptions) {
                    if ($renderer -match $RequiredGpuNamePattern) {
                        $rendererMatched = $true
                        break
                    }
                }
                if (!$rendererMatched) {
                    Add-Failure $clipFailures "No GL_RENDERER from playback_smoke.gl_probe matched '$RequiredGpuNamePattern': $($glRendererDescriptions -join '; ')"
                }
                if (@($glBackendArtifacts).Count -le 0) {
                    Add-Failure $clipFailures "No backend DLL artifact hash was captured from playback_smoke.gl_probe."
                }
            }
        }

        $clipStatus = if ($clipFailures.Count -eq 0) { "success" } else { "failed" }
        # MARKS, never fails: per this card's own rule, host load never fails a run by itself --
        # it only disqualifies the fps it recorded from being trusted as a regression/acceptance
        # signal. $speedValidated below is exactly that acceptance signal for the speed leg.
        # ($hostLoadFields is computed above, ahead of the SpeedLeg floor check that needs it.)
        $clipResults += [pscustomobject]@{
            clip = $clipItem.FullName
            status = $clipStatus
            failures = @($clipFailures)
            output = $clipOutput
            log = $logPath
            screenshots = $screenshots
            processExitCode = if ($result) { $result.process.exitCode } else { $null }
            validationOk = if ($result) { [bool]$result.validation.ok } else { $false }
            presentedFrames = if ($result) { $result.log.summary.presented_frames } else { $null }
            presentedFps = if ($result) { $result.log.summary.presented_fps } else { $null }
            timelineFps = if ($result) { $result.log.summary.timeline_fps } else { $null }
            hostLoadProvisional = $hostLoadFields.provisional
            hostLoadState = $hostLoadFields.state
            hostLoadCollected = $hostLoadFields.collected
            hostLoadReason = $hostLoadFields.reason
            gpuTextureNoReadbackFrames = $noReadbackFrames
            gpuTextureReadbackFrames = $textureReadbackFrames
            noReadbackCandidateFrameCount = $noReadbackCandidateFrameCount
            readbackCandidateFrameCount = $readbackCandidateFrameCount
            activeNoReadbackFrameCount = $activeNoReadbackFrameCount
            cudaTextureSourceFrameCount = $cudaTextureSourceFrameCount
            cudaAmazeTextureSourceFrameCount = $cudaAmazeTextureSourceFrameCount
            cudaAmazeDirectTextureSourceFrameCount = $cudaAmazeDirectTextureSourceFrameCount
            cudaAmazeRetainedTextureSourceFrameCount = $cudaAmazeRetainedTextureSourceFrameCount
            cudaAmazeAcceptedTextureSourceFrameCount = $cudaAmazeAcceptedTextureSourceFrameCount
            borrowedNoReadbackInputFrameCount = $borrowedNoReadbackInputFrameCount
            ownedNoReadbackInputFrameCount = $ownedNoReadbackInputFrameCount
            earlyReleasedNoReadbackInputFrameCount = $earlyReleasedNoReadbackInputFrameCount
            fallbackFrameCount = $fallbackFrameCount
            avgTextureUploadMs = Get-AverageOrNull $textureUploadMsValues
            avgTextureKernelMs = Get-AverageOrNull $textureKernelMsValues
            avgTextureInteropMs = Get-AverageOrNull $textureInteropMsValues
            avgTextureTotalMs = Get-AverageOrNull $textureTotalMsValues
            maxTextureTotalMs = Get-MaxOrNull $textureTotalMsValues
            avgTextureWallMs = Get-AverageOrNull $textureWallMsValues
            avgTextureHostGapMs = Get-AverageOrNull $textureHostGapMsValues
            avgTextureContextMs = Get-AverageOrNull $textureContextMsValues
            avgTextureSetupMs = Get-AverageOrNull $textureSetupMsValues
            avgTextureReconWallMs = Get-AverageOrNull $textureReconWallMsValues
            avgTextureAmazeWallMs = Get-AverageOrNull $textureAmazeWallMsValues
            avgTexturePostMs = Get-AverageOrNull $texturePostMsValues
            noReadbackFallbackReasons = [pscustomobject]$noReadbackFallbackReasons
            glOutputProof = $glOutputProof
            glProbeActiveCount = $glProbeActiveCount
            glTextureReadbackOkCount = $glTextureReadbackOkCount
            glParityCheckedCount = $glParityCheckedCount
            glParityMatchCount = $glParityMatchCount
            glMismatchTotal = $glMismatchTotal
            glDistinctTextureHashes = $glDistinctTextureHashes
            glRendererDescriptions = $glRendererDescriptions
            glBackendArtifacts = $glBackendArtifacts
            glScreenshotMethod = $glScreenshotMethod
            gpuSummary = $gpuSummary
        }

        if ($clipFailures.Count -gt 0) {
            foreach ($failure in $clipFailures) {
                Add-Failure $failures "$($clipItem.Name): $failure"
            }
        }
    }
}

$adapterUsed = @($clipResults | ForEach-Object { @($_.glRendererDescriptions) } | ForEach-Object { [string]$_ } |
    Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -Unique)
$adapterCheck = "not-run"
$adapterCheckReason = $null
if (!$DryRun -and @($clipResults).Count -gt 0) {
    $adapterVerdict = Get-AdapterCheckVerdict -AdapterUsed $adapterUsed -RequiredGpuNamePattern $RequiredGpuNamePattern -SpeedLeg ([bool]$SpeedLeg)
    $adapterCheck = $adapterVerdict.adapterCheck
    $adapterCheckReason = $adapterVerdict.reason
    if ($adapterVerdict.failed) {
        Add-Failure $failures $adapterVerdict.reason
    }
    elseif ($adapterCheck -ne "matched") {
        [void]$warnings.Add($adapterVerdict.reason)
    }
}

$status =
    if ($failures.Count -eq 0) {
        if ($DryRun) { "planned" } else { "success" }
    }
    else {
        "failed"
    }

$correctnessValidated =
    $receiptRawFixesEnabled -and
    (-not [bool]$SpeedLeg) -and
    ($status -eq "success") -and
    (-not [bool]$DryRun) -and
    (@($clipResults).Count -gt 0) -and
    (@($clipResults | Where-Object {
        $_.status -ne "success" -or
        [int64]$_.glProbeActiveCount -le 0 -or
        [int64]$_.glTextureReadbackOkCount -ne [int64]$_.glProbeActiveCount -or
        [int64]$_.glParityCheckedCount -ne [int64]$_.glProbeActiveCount -or
        [int64]$_.glParityMatchCount -ne [int64]$_.glProbeActiveCount -or
        [long]$_.glMismatchTotal -ne 0 -or
        [int64]$_.glDistinctTextureHashes -le 1 -or
        [string]$_.glScreenshotMethod -ne "app_internal_gl_viewport_grab"
    }).Count -eq 0)

$speedValidated =
    $receiptRawFixesEnabled -and
    [bool]$SpeedLeg -and
    ($status -eq "success") -and
    (-not [bool]$DryRun) -and
    (@($clipResults).Count -gt 0) -and
    (@($clipResults | Where-Object {
        $acceptedAmazeFrameCount = if ($null -ne $_.cudaAmazeAcceptedTextureSourceFrameCount) {
            [int]$_.cudaAmazeAcceptedTextureSourceFrameCount
        } else {
            [int]$_.cudaAmazeTextureSourceFrameCount
        }
        $_.status -ne "success" -or
        [double]$_.presentedFps -lt $MinPresentedFps -or
        [int64]$_.gpuTextureNoReadbackFrames -le 0 -or
        [int]$_.fallbackFrameCount -ne 0 -or
        $acceptedAmazeFrameCount -ne [int]$_.activeNoReadbackFrameCount -or
        # PLAYBACK-MEASURE-HOST-LOAD-GATE-1: speedValidated is exactly the "acceptance signal"
        # this card's own rule names -- a presentedFps that cleared $MinPresentedFps only
        # because a loaded/uncollectable host happened not to drag it far enough below the
        # floor is not proof the build is fast; it is proof the floor was generous enough.
        [bool]$_.hostLoadProvisional
    }).Count -eq 0)

$summary = [pscustomobject]@{
    schema = "mlvapp-ultramagnus-p3-validation.v1"
    capturedAtUtc = (Get-Date).ToUniversalTime().ToString("o")
    status = $status
    proofMode = if ($SpeedLeg) { "speed" } else { "correctness" }
    dryRun = [bool]$DryRun
    repoRoot = $repo
    host = [pscustomobject]@{
        actual = $hostName
        expected = $ExpectedHostName
        allowNonUltraMagnus = [bool]$AllowNonUltraMagnus
        session = $sessionInfo
    }
    gpu = [pscustomobject]@{
        requiredNamePattern = $RequiredGpuNamePattern
        allowGpuNameMismatch = [bool]$AllowGpuNameMismatch
        devices = $gpuRows
    }
    release = [pscustomobject]@{
        exe = $releaseInfo
        sha256 = $releaseHash
        buildSkipped = [bool]$SkipBuild
        adapterUsed = $adapterUsed
        adapterRequiredPattern = $RequiredGpuNamePattern
        adapterCheck = $adapterCheck
        adapterCheckReason = $adapterCheckReason
    }
    inputs = [pscustomobject]@{
        clipRoot = $ClipRoot
        clipNames = $ClipNames
        clipPaths = $resolvedClips
        receipt = $receiptPath
        receiptRawFixesEnabled = [bool]$receiptRawFixesEnabled
        seconds = $Seconds
        settleMs = $SettleMs
        qualityMode = $QualityMode
        scaleFactor = $ScaleFactor
        validationSampleEvery = $ValidationSampleEvery
        speedLeg = [bool]$SpeedLeg
        minPresentedFps = $MinPresentedFps
        targetPresentedFps = $TargetPresentedFps
        qtBin = if ($qtBinResolution) { $qtBinResolution.path } else { $QtBin }
        qtBinSource = if ($qtBinResolution) { $qtBinResolution.source } else { $null }
        mingwBin = if ($mingwBinResolution) { $mingwBinResolution.path } else { $MingwBin }
        mingwBinSource = if ($mingwBinResolution) { $mingwBinResolution.source } else { $null }
        gpuPlaybackReconBackend = $GpuPlaybackReconBackend
        cudaAmazeLiveTileStreams = if ($CudaAmazeLiveTileStreams -gt 0) { $CudaAmazeLiveTileStreams } else { $null }
        cudaAmazeFastLaunchChecks = [bool]$CudaAmazeFastLaunchChecks
        cudaAmazeLiveDirectRgbaStore = [bool]$CudaAmazeLiveDirectRgbaStore
        gpuPlaybackReconRetainDeviceOutput = [bool]$GpuPlaybackReconRetainDeviceOutput
        gpuTexNrAcquireLatestReady = [bool]$GpuTexNrAcquireLatestReady
        gpuTexNrImmediateDrainReady = [bool]$GpuTexNrImmediateDrainReady
        gpuTexNrImmediateDrainMax = if ($GpuTexNrImmediateDrainMax -gt 0) { $GpuTexNrImmediateDrainMax } else { $null }
        phase3FrameSlots = if ($Phase3FrameSlots -gt 0) { $Phase3FrameSlots } else { $null }
        playbackTimerPollMs = if ($PlaybackTimerPollMs -gt 0) { $PlaybackTimerPollMs } else { $null }
        playbackRenderLookaheadFrames = if ($PlaybackRenderLookaheadFrames -gt 0) { $PlaybackRenderLookaheadFrames } else { $null }
    }
    outputs = [pscustomobject]@{
        runRoot = $runRoot
        summary = $summaryPath
        latest = $latestPath
        plannedCommands = $plannedCommands
        evidencePacket = $null
    }
    proof = [pscustomobject]@{
        correctnessValidated = [bool]$correctnessValidated
        speedValidated = [bool]$speedValidated
        noReadbackValidationApplicable = [bool]$receiptRawFixesEnabled
        minPresentedFps = $MinPresentedFps
        targetPresentedFps = $TargetPresentedFps
        validationSurface = "gl_texture_r16_readback_vs_cpu_dual_iso_recon_frame"
        frameAdvanceSurface = "playback_smoke.gl_probe texture_hash parsed by detect-playback-artifacts.ps1"
        colorScanSurface = "app_internal_gl_viewport_grab"
    }
    clipResults = $clipResults
    warnings = @($warnings)
    failures = @($failures)
}

Write-JsonFile -Value $summary -Path $summaryPath

if ($status -eq "success" -or $status -eq "planned") {
    $packetPath =
        if (![string]::IsNullOrWhiteSpace($EvidencePacketPath)) {
            Resolve-RepoPath -Root $repo -Path $EvidencePacketPath
        }
        else {
            Join-Path $outputRootResolved ("mlvapp-p3-evidence-$stamp.zip")
        }
    $summary.outputs.evidencePacket = New-EvidencePacket `
        -RunRoot $runRoot `
        -PacketPath $packetPath `
        -Summary $summary `
        -Repo $repo `
        -ExpectedHostName $ExpectedHostName `
        -RequiredGpuNamePattern $RequiredGpuNamePattern `
        -EvidenceRepoHead $EvidenceRepoHead `
        -EvidenceBranch $EvidenceBranch `
        -EvidenceGitStatus $EvidenceGitStatus
    Write-JsonFile -Value $summary -Path $summaryPath
}

Write-JsonFile -Value $summary -Path $latestPath
$summary | ConvertTo-Json -Depth 8

if ($status -eq "success" -or $status -eq "planned") {
    exit 0
}
exit 2
