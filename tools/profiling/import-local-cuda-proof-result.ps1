param(
    [string]$RepoRoot = ".",
    [Parameter(Mandatory = $true)]
    [string]$PacketPath,
    [string]$DestinationRoot = "",
    [string]$ExpectedHostName = "",
    [switch]$AllowRepoHeadMismatch,
    [switch]$StrictQuotable
)

$ErrorActionPreference = "Stop"
# ENVELOPE-PREEMPT-R1-RESIDUE-1 r1 (adversary 835a5faf A6): the speed-authority predicate the packager shares
Import-Module (Join-Path $PSScriptRoot "FpsArmGate.psm1") -Force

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

function Write-JsonFile {
    param(
        [Parameter(Mandatory = $true)]$Value,
        [Parameter(Mandatory = $true)][string]$Path
    )
    $dir = Split-Path -Parent $Path
    if ($dir) {
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
    }
    $Value | ConvertTo-Json -Depth 32 | Set-Content -LiteralPath $Path -Encoding UTF8
}

function Get-FileSha256 {
    param([Parameter(Mandatory = $true)][string]$Path)
    (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

function Get-FileArtifact {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) {
        return [pscustomobject]@{
            path = $Path
            exists = $false
            length = $null
            lastWriteTime = $null
            sha256 = $null
        }
    }
    $item = Get-Item -LiteralPath $Path
    [pscustomobject]@{
        path = $item.FullName
        exists = $true
        length = $item.Length
        lastWriteTime = $item.LastWriteTime
        sha256 = Get-FileSha256 -Path $item.FullName
    }
}

function Add-Message {
    param(
        [System.Collections.Generic.List[string]]$List,
        [string]$Message
    )
    if (-not [string]::IsNullOrWhiteSpace($Message)) {
        [void]$List.Add($Message)
    }
}

function Get-GitScalar {
    param(
        [Parameter(Mandatory = $true)][string]$Repo,
        [Parameter(Mandatory = $true)][string[]]$Args
    )
    $value = & git -C $Repo @Args 2>$null
    if ($LASTEXITCODE -ne 0) {
        return $null
    }
    [string]$value
}

function Get-ManifestReportEntry {
    # r18 (adversary 34750aa4 A1): WHICH file of the packet is the report. Only the manifest's own proofReport entry says so, never a default file name: a packet built with a custom -ReportPath also carries any
    # old proof-report.json left in the run folder, hash-listed like every other file, and the default name read that one, so a failed run could import as an approved speed result.
    # Returns name + path + sha256, or problem = "<CODE>: <why>". The entry must be one object with one name (its relativePath; in a packet from before that field, its path below the recorded run
    # root), and that exact name must be listed once in files and lie inside the packet.
    param(
        $Manifest,
        [AllowNull()][string]$ManifestRaw,
        [Parameter(Mandatory = $true)][ValidateSet("json", "markdown")][string]$Kind,
        [Parameter(Mandatory = $true)][string]$ExtractRoot
    )
    $label = "manifest proofReport.$Kind"
    $refusal = { param([string]$Code, [string]$Why) [pscustomobject]@{ problem = "PROOF_REPORT_${Code}: $label $Why"; name = $null; path = $null; sha256 = $null } }
    $repeated = Get-FpsJsonRepeatedKeyProblem $ManifestRaw -ParseLevelOnly
    if ($null -ne $repeated) { return (& $refusal "ENTRY_AMBIGUOUS" "cannot be read as one entry: $repeated") }
    if ($Manifest -isnot [System.Management.Automation.PSCustomObject]) { return (& $refusal "ENTRY_MISSING" "is missing (the manifest is not one object).") }
    $section = $Manifest.proofReport
    if ($section -is [array]) { return (& $refusal "ENTRY_AMBIGUOUS" "is inside a list, not one object.") }
    if ($section -isnot [System.Management.Automation.PSCustomObject]) { return (& $refusal "ENTRY_MISSING" "is missing.") }
    $entry = $section.$Kind
    if ($entry -is [array]) { return (& $refusal "ENTRY_AMBIGUOUS" "is a list, not one entry.") }
    if ($entry -isnot [System.Management.Automation.PSCustomObject]) { return (& $refusal "ENTRY_MISSING" "is missing.") }
    if ($null -ne $entry.PSObject.Properties["relativePath"]) {
        $name = $entry.relativePath
    }
    else {
        $name = $null
        $oldRoot = [string]$Manifest.outputs.runRoot
        $oldPath = [string]$entry.path
        if ($oldRoot.Length -gt 0 -and $oldPath.Length -gt ($oldRoot.Length + 1) -and $oldPath.StartsWith($oldRoot, [StringComparison]::Ordinal)) {
            $separator = [string]$oldPath[$oldRoot.Length]
            if ($separator -eq "/") { $name = $oldPath.Substring($oldRoot.Length + 1) }
            elseif ($separator -eq "\") { $name = $oldPath.Substring($oldRoot.Length + 1).Replace("\", "/") }
        }
    }
    if ($name -is [array]) { return (& $refusal "ENTRY_AMBIGUOUS" "names a list of files, not one.") }
    if ($name -isnot [string] -or [string]::IsNullOrWhiteSpace($name)) { return (& $refusal "ENTRY_MISSING" "names no file in the packet.") }
    $listed = @($Manifest.files | Where-Object { [string]::Equals([string]$_.relativePath, $name, [StringComparison]::Ordinal) })
    if ($listed.Count -eq 0) { return (& $refusal "ENTRY_MISSING" "names '$name', which the manifest does not list.") }
    if ($listed.Count -gt 1) { return (& $refusal "ENTRY_AMBIGUOUS" "names '$name', which the manifest lists $($listed.Count) times.") }
    $rootFull = [System.IO.Path]::TrimEndingDirectorySeparator([System.IO.Path]::GetFullPath($ExtractRoot)) + [System.IO.Path]::DirectorySeparatorChar
    $full = [System.IO.Path]::GetFullPath([System.IO.Path]::Combine($rootFull, $name.Replace("/", [string][System.IO.Path]::DirectorySeparatorChar)))
    if (-not $full.StartsWith($rootFull, [StringComparison]::Ordinal)) { return (& $refusal "ENTRY_OUTSIDE" "names '$name', which is outside the packet.") }
    # this import writes its own summary at that name, over the report it would have judged
    if ([string]::Equals($full, $rootFull + "import-summary.json", [StringComparison]::OrdinalIgnoreCase)) { return (& $refusal "ENTRY_RESERVED" "names '$name', the name this import writes its own summary at.") }
    if (!(Test-Path -LiteralPath $full -PathType Leaf)) { return (& $refusal "FILE_MISSING" "names '$name', which is not in the packet.") }
    [pscustomobject]@{ problem = $null; name = $name; path = $full; sha256 = [string]$entry.sha256 }
}

$root = (Resolve-Path -LiteralPath $RepoRoot).Path
$packetFullPath = Resolve-RepoPath -Root $root -Path $PacketPath
if (!(Test-Path -LiteralPath $packetFullPath -PathType Leaf)) {
    throw "Packet not found: $packetFullPath"
}
$packetItem = Get-Item -LiteralPath $packetFullPath

if ([string]::IsNullOrWhiteSpace($DestinationRoot)) {
    $DestinationRoot = Join-Path $root ".claude-state/profiling/local-cuda-proof-packets/imported"
}
else {
    $DestinationRoot = Resolve-RepoPath -Root $root -Path $DestinationRoot
}
New-Item -ItemType Directory -Force -Path $DestinationRoot | Out-Null

$packetBase = [System.IO.Path]::GetFileNameWithoutExtension($packetItem.Name)
$stamp = (Get-Date).ToUniversalTime().ToString("yyyyMMdd-HHmmss")
$extractRoot = Join-Path $DestinationRoot "$packetBase-$stamp"
if (Test-Path -LiteralPath $extractRoot) {
    Remove-Item -LiteralPath $extractRoot -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $extractRoot | Out-Null
Expand-Archive -LiteralPath $packetItem.FullName -DestinationPath $extractRoot -Force

$failures = [System.Collections.Generic.List[string]]::new()
$warnings = [System.Collections.Generic.List[string]]::new()
$manifestPath = Join-Path $extractRoot "local-cuda-proof-packet-manifest.json"
$summaryPath = Join-Path $extractRoot "summary.json"

if (!(Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
    Add-Message $failures "Packet is missing local-cuda-proof-packet-manifest.json."
}
if (!(Test-Path -LiteralPath $summaryPath -PathType Leaf)) {
    Add-Message $failures "Packet is missing summary.json."
}

$manifest = $null
$summary = $null
$proofReport = $null
$proofReportName = $null
$proofReportJsonPath = $null
$proofReportRaw = $null
$proofReportJudgedSha256 = $null
if ($failures.Count -eq 0) {
    try {
        $manifestRaw = Get-Content -LiteralPath $manifestPath -Raw
        $manifest = $manifestRaw | ConvertFrom-Json -Depth 100
        $summary = Get-Content -LiteralPath $summaryPath -Raw | ConvertFrom-Json -Depth 100
        $markdownEntry = Get-ManifestReportEntry -Manifest $manifest -ManifestRaw $manifestRaw -Kind "markdown" -ExtractRoot $extractRoot
        Add-Message $warnings $markdownEntry.problem
        $jsonEntry = Get-ManifestReportEntry -Manifest $manifest -ManifestRaw $manifestRaw -Kind "json" -ExtractRoot $extractRoot
        if ($null -ne $jsonEntry.problem) {
            Add-Message $failures $jsonEntry.problem
        }
        else {
            # (sol c29f8dc1 A3, importer sibling: the report is read ONCE, as bytes, and the hash of those very bytes is kept, so the manifest check below can be bound to the report that was judged and not to
            # whatever is at the path when the file is hashed later)
            $proofReportBytes = [System.IO.File]::ReadAllBytes($jsonEntry.path)
            $judgedSha256 = [Convert]::ToHexString([System.Security.Cryptography.SHA256]::HashData($proofReportBytes))
            if (-not [string]::Equals($judgedSha256, $jsonEntry.sha256, [StringComparison]::OrdinalIgnoreCase)) {
                Add-Message $failures "PROOF_REPORT_HASH_MISMATCH: manifest proofReport.json records '$($jsonEntry.sha256)' for '$($jsonEntry.name)', actual $judgedSha256."
            }
            else {
                $proofReportName = $jsonEntry.name
                $proofReportJsonPath = $jsonEntry.path
                $proofReportJudgedSha256 = $judgedSha256
                # r7 (adversary 55acb091 A3, sibling): decoded by its BOM (UTF-8, UTF-16 LE/BE, UTF-32), as the Get-Content this one read replaced did; no BOM reads UTF-8
                $proofReportRaw = [System.IO.StreamReader]::new([System.IO.MemoryStream]::new($proofReportBytes), [System.Text.UTF8Encoding]::new($false), $true).ReadToEnd().TrimStart([char]0xFEFF)
                $proofReport = $proofReportRaw | ConvertFrom-Json -Depth 100
            }
        }
    }
    catch {
        Add-Message $failures "Failed to parse packet JSON: $($_.Exception.Message)"
    }
}

$fileChecks = @()
if ($manifest) {
    if ([string]$manifest.schema -ne "mlvapp-local-cuda-proof-packet.v1") {
        Add-Message $failures "Unexpected packet manifest schema: $($manifest.schema)"
    }
    if ([string]$manifest.summary.schema -ne "mlvapp-local-cuda-playback-dng-smoke.v1") {
        Add-Message $warnings "Unexpected summary schema in manifest: $($manifest.summary.schema)"
    }
    if ($summary -and [string]$summary.schema -ne "mlvapp-local-cuda-playback-dng-smoke.v1") {
        Add-Message $failures "Unexpected summary schema: $($summary.schema)"
    }
    if ($proofReport -and [string]$proofReport.schema -ne "mlvapp-local-cuda-proof-report.v1") {
        Add-Message $failures "Unexpected proof report schema: $($proofReport.schema)"
    }

    $currentHead = Get-GitScalar -Repo $root -Args @("rev-parse", "HEAD")
    if (!$AllowRepoHeadMismatch -and
        -not [string]::IsNullOrWhiteSpace([string]$manifest.source.repoHead) -and
        -not [string]::IsNullOrWhiteSpace([string]$currentHead) -and
        [string]$manifest.source.repoHead -ne [string]$currentHead) {
        Add-Message $failures "Current repo HEAD $currentHead does not match packet repo HEAD $($manifest.source.repoHead)."
    }
    if (-not [string]::IsNullOrWhiteSpace($ExpectedHostName) -and
        [string]$manifest.source.host -ine $ExpectedHostName) {
        Add-Message $failures "Packet host was '$($manifest.source.host)'; expected '$ExpectedHostName'."
    }

    foreach ($file in @($manifest.files)) {
        $relative = [string]$file.relativePath
        if ([string]::IsNullOrWhiteSpace($relative)) {
            Add-Message $failures "Manifest contains a file entry without relativePath."
            continue
        }
        $candidate = Join-Path $extractRoot ($relative -replace '/', [System.IO.Path]::DirectorySeparatorChar)
        if (!(Test-Path -LiteralPath $candidate -PathType Leaf)) {
            $fileChecks += [pscustomobject]@{
                relativePath = $relative
                ok = $false
                reason = "missing"
                expectedSha256 = $file.sha256
                actualSha256 = $null
            }
            Add-Message $failures "Packet missing artifact listed in manifest: $relative"
            continue
        }
        $actualHash = Get-FileSha256 -Path $candidate
        $ok = ([string]$actualHash -eq [string]$file.sha256)
        $fileChecks += [pscustomobject]@{
            relativePath = $relative
            ok = $ok
            reason = if ($ok) { "ok" } else { "sha256_mismatch" }
            expectedSha256 = $file.sha256
            actualSha256 = $actualHash
            length = (Get-Item -LiteralPath $candidate).Length
        }
        if (-not $ok) {
            Add-Message $failures "Artifact hash mismatch for ${relative}: expected $($file.sha256), actual $actualHash."
        }
    }
}

$proofReportStatus = if ($proofReport) { [string]$proofReport.status } else { $null }
if ($StrictQuotable -and $proofReportStatus -ne "QUOTABLE_PASS") {
    Add-Message $failures "Strict quotable import required QUOTABLE_PASS; packet proof report status was '$proofReportStatus'."
}
# adversary 1ce472bc A8: a speed claim is quotable only from a report this import verified: no failure, and a manifest hash check that passed for the very report that was read
# (a manifest with no files, or one that does not list it, verified nothing)
# (sol c29f8dc1 A3: and the hash that check verified is the hash of the bytes that were parsed: a report replaced between the read and the hash makes the two differ, and no speed claim is bound)
# r18 (adversary 34750aa4 A1): the report is the file the manifest's proofReport entry names, compared letter for letter with the listed name (both come from the packager, so a report named Proof-Report.json
# is listed and named the same way: sol 5add23cf A9 holds without asking the volume); any other name (another file, a path below it, a suffix, another case) never gains its authority
$speedHashBound = ($failures.Count -eq 0) -and (-not [string]::IsNullOrEmpty([string]$proofReportJudgedSha256)) -and (@($fileChecks | Where-Object { [bool]$_.ok -and [string]::Equals([string]$_.relativePath, [string]$proofReportName, [StringComparison]::Ordinal) -and [string]::Equals([string]$_.actualSha256, [string]$proofReportJudgedSha256, [StringComparison]::OrdinalIgnoreCase) }).Count -eq 1)
$proofDiagnostics = if ($proofReport) { @($proofReport.diagnostics) } else { @() }
$proofDiagnosticSummary = if ($proofReport) { $proofReport.diagnosticSummary } else { $null }
$proofActionPlan = if ($proofReport) { $proofReport.actionPlan } else { $null }

$status = if ($failures.Count -eq 0) { "imported" } else { "failed" }
$importSummaryPath = Join-Path $extractRoot "import-summary.json"
$result = [ordered]@{
    schema = "mlvapp-local-cuda-proof-packet-import.v1"
    importedAtUtc = (Get-Date).ToUniversalTime().ToString("o")
    status = $status
    packet = Get-FileArtifact -Path $packetItem.FullName
    extractRoot = $extractRoot
    manifest = if ($manifest) {
        [ordered]@{
            path = $manifestPath
            schema = $manifest.schema
            status = $manifest.status
            source = $manifest.source
            fileCount = @($manifest.files).Count
        }
    } else { $null }
    proofReport = if ($proofReport) {
        [ordered]@{
            path = $proofReportJsonPath
            status = $proofReport.status
            # r15 (adversary r14 pass 18 A6): speed authority is the report's claimAuthority.speed (exactly $true), never the support status; a report without it grants none
            # ENVELOPE-PREEMPT-R1-RESIDUE-1 r1 (adversary 835a5faf A6): one predicate with the packager (Test-FpsProofReportSpeedQuotable): the PASS playbackSpeed section, no singleton arrays, no repeated key
            speedQuotable = ($speedHashBound -and (Test-FpsProofReportSpeedQuotable -Report $proofReport -RawText $proofReportRaw))
            speedHashBound = $speedHashBound
            claimAuthority = $proofReport.claimAuthority
            topLevelStatus = $proofReport.topLevelStatus
            blockers = @($proofReport.blockers)
            warnings = @($proofReport.warnings)
            diagnosticSummary = $proofDiagnosticSummary
            diagnosticCodes = @($proofDiagnostics | ForEach-Object { [string]$_.code } | Where-Object {
                    -not [string]::IsNullOrWhiteSpace($_)
                } | Select-Object -Unique)
            diagnostics = $proofDiagnostics
            actionPlan = $proofActionPlan
        }
    } else { $null }
    summary = if ($summary) {
        [ordered]@{
            path = $summaryPath
            schema = $summary.schema
            status = $summary.status
            dryRun = [bool]$summary.dryRun
            host = $summary.host.name
        }
    } else { $null }
    fileChecks = [ordered]@{
        checked = @($fileChecks).Count
        failed = @($fileChecks | Where-Object { -not [bool]$_.ok }).Count
        files = @($fileChecks)
    }
    boundaries = @(
        "Import validates packet structure and artifact hashes only.",
        "Hardware support remains quotable only when proofReport.status is QUOTABLE_PASS for the same host being claimed; playback speed only when proofReport.speedQuotable is also true.",
        "A NOT_QUOTABLE packet is an actionable diagnostic packet, not a success proof."
    )
    warnings = @($warnings)
    failures = @($failures)
}
Write-JsonFile -Value ([pscustomobject]$result) -Path $importSummaryPath
$result["importSummary"] = $importSummaryPath
Write-JsonFile -Value ([pscustomobject]$result) -Path $importSummaryPath
$result | ConvertTo-Json -Depth 16

if ($failures.Count -gt 0) {
    exit 1
}
