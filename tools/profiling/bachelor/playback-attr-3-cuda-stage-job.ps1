# playback-attr-3-cuda-stage-job.ps1 -- GENERATOR (runs locally / in a lane; nothing here runs
# on Bachelor). Emits a self-contained <jobId>.job.ps1 that takes the package
# tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1 built on the board host -- dropped
# into the Bachelor agent inbox as plain side-files -- and publishes it into the agent cache in
# the layout tools/profiling/bachelor/playback-attr-3-cuda-job.ps1 (the attribution job)
# verifies.
#
# WHY A JOB AND NOT A COPY. NA-7: direct hooked writes to \\bachelor\... are refused; the
# tracked submitter tools/profiling/um-run.ps1 is the route, and the agent only ever EXECUTES
# inbox\*.job.ps1 while leaving every other inbox file alone. So the hub drops the artifacts
# beside the job and this job does the publishing, on the host, with the hashes re-checked
# there. Nothing in this file hides a path in a variable to route around that boundary.
#
# WHAT IT PROVES. Every expected file name and lowercase sha256 is BAKED IN at generation time.
# On the host the job re-hashes each side-file and refuses on the first mismatch, then
# cross-checks the arriving build.json against the same baked values -- so neither a stale
# side-file nor an edited manifest can publish a package that does not match what was assembled.
#
# NAMES ARE DERIVED, NEVER TAKEN FROM THE MANIFEST (sol, PR #133 r2, BLOCKER). build.json used to
# supply the file names that were then handed to Join-Path for cache writes and inbox deletion,
# with containment checked only on the directory roots -- so a crafted `..\..\x` name produced a
# path that passed the root check and still escaped it, on an unattended host, for a Remove-Item.
# Both this generator and the emitted job now derive the expected basenames from the (baked)
# sourceCommit through Get-AttrCudaArtifactNames and require an EXACT match; the manifest is
# reduced to a source of hashes. Every name is additionally run through
# Assert-AttrCudaSafeArtifactName, and every resolved cache and inbox path through
# Assert-AttrCudaDirectChild, BEFORE any Copy-Item, Move-Item or Remove-Item. Exit 6.
#
# `<jobId>.job.ps1 -VerifyOnly` runs the whole read-only prefix -- name derivation, path
# containment, side-file presence, hashes, manifest binding -- and exits without creating,
# copying, publishing or deleting anything.
#
# ORDER. Artifacts are copied to <name>.partial in the cache, hash-verified there, renamed, and
# only then is build.json published -- LAST, exactly as the attribution job assumes: its mere
# presence means the exe, the DLL and the package zip beside it are complete and verified.
#
# NO FOOTAGE. This job moves build artifacts. It never opens, names, globs or resolves a media
# file, and it never enumerates the cache.
#
# Usage:
#   pwsh -NoProfile -File tools\profiling\bachelor\playback-attr-3-cuda-stage-job.ps1 `
#       -SourceCommit <40-hex> -BuildDir <assembler -OutDir> -OutDir <staging-dir> `
#       [-JobIdSuffix <re-stage-tag>]
# Re-staging a build whose default JobId was already used needs -JobIdSuffix: the job is then
# playback-attr-3-cuda-stage-<sha12>-<suffix>. The generator does not submit anything, so it
# cannot see an UMRUN_JOBID_IN_USE refusal; the caller of um-run.ps1 owns that.
# A suffix never replaces a SOUND staged build of the sha (VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1): the
# job reuses it when the manifest bytes are the same (STAGE_REUSED_EXISTING, exit 0) and refuses
# otherwise (STAGE_REFUSED_STAGED_OTHER_MANIFEST, exit 7), writing nothing into the cache either way.
# Sound means what the leg job accepts (Assert-AttrCudaBuildManifest plus the three artifact hashes);
# only a staged build the leg job would refuse is replaced.
# STAGE-JOB-MANIFEST-DLLPAIR-SHA-1: the INCOMING manifest is judged first, by that same rule, once the stage lock is held and before the guard reads the cache. One the leg job
# would refuse (no well-formed dllPairManifestSha256, another sourceCommit, a non-boolean pendingSymbolPresence, unparseable) prints
# STAGE_REFUSED_INCOMING_MANIFEST sha=<12> reason=<one ATTRCUDA_BUILD_MANIFEST_ reason code> and exits 8 (step incomingManifestJudge), writing nothing and leaving the cache and the inbox as they were;
# incoming bytes that are not the baked ones are STAGE_REFUSED_INCOMING_UNREADABLE (exit 7), never a pass. A manifest that is not JSON at all is refused earlier, at the arrival
# read, as manifestBinding (exit 5); the judge's "unparseable" is JSON that parses but is not a build manifest.

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidatePattern('^[0-9a-f]{40}\z')]
    [string]$SourceCommit,

    # The assembler's -OutDir: holds playback-attr-3-cuda-<sha12>-build.json and the three
    # artifacts it names.
    [Parameter(Mandatory = $true)]
    [string]$BuildDir,

    [Parameter(Mandatory = $true)]
    [string]$OutDir,

    # `~` is admitted because Windows temp roots carry 8.3 short names (RUNNER~1, OBABAL~1) and
    # the behavioural tests point -AgentRoot at one; it is inert everywhere this value is used.
    [ValidatePattern('^[A-Za-z]:\\[A-Za-z0-9 _.~\\-]+$')]
    [string]$AgentRoot = 'C:\mlvtmp\mlv-agent',

    # A JobId is single-use (UmRunDrop refuses any reused one, UMRUN_JOBID_IN_USE), and the default
    # id carries only the short sha, so a deliberate re-stage of an already-staged build needs a new
    # one. Absent: the id is exactly what it always was. Present: <default id>-<suffix>.
    [string]$JobIdSuffix = ''
)

$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot 'AttrCudaArtifacts.psm1') -Force

$names = Get-AttrCudaArtifactNames -SourceCommit $SourceCommit
if ($JobIdSuffix -ne '' -and $JobIdSuffix -cnotmatch '^[A-Za-z0-9-]{1,32}\z') {
    throw "STAGE_JOBID_SUFFIX_INVALID -JobIdSuffix must match [A-Za-z0-9-]{1,32}; got '$JobIdSuffix'"
}
$JobId = "playback-attr-3-cuda-stage-$($names.shortSha)"
if ($JobIdSuffix -ne '') { $JobId = "$JobId-$JobIdSuffix" }

if (-not (Test-Path -LiteralPath $BuildDir -PathType Container)) { throw "BuildDir is not a directory: $BuildDir" }
$BuildDir = (Resolve-Path -LiteralPath $BuildDir).Path
$buildManifestPath = Join-Path $BuildDir $names.buildManifestName
if (-not (Test-Path -LiteralPath $buildManifestPath)) {
    throw "build manifest not found: $buildManifestPath (the assembler writes it LAST; its absence means that build did not complete)"
}
$buildManifest = Get-Content -Raw -LiteralPath $buildManifestPath | ConvertFrom-Json
# r24 (adversary pass-25 A1 on 63887a9c): ordinal, never -ne/-ceq (PowerShell string operators, the case-sensitive ones too, are culture comparisons that ignore U+200B and
# other format characters): equal length and an OrdinalIgnoreCase StartsWith is ordinal equality.
$declaredBuildCommit = [string]$buildManifest.sourceCommit
if ($declaredBuildCommit.Length -ne $SourceCommit.Length -or -not $declaredBuildCommit.StartsWith($SourceCommit, [StringComparison]::OrdinalIgnoreCase)) {
    throw "build manifest sourceCommit=$($buildManifest.sourceCommit) does not match -SourceCommit $SourceCommit"
}
if ($buildManifest.pendingSymbolPresence -isnot [bool]) {
    throw "build manifest has no boolean pendingSymbolPresence; the attribution job would refuse it on the host"
}

function Get-ShaLower([string]$Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant() }

# Bake the artifact set. The NAMES come from the naming convention applied to -SourceCommit, not
# from the manifest: build.json supplies hashes and nothing else. A manifest whose names are not
# exactly the canonical three is refused outright -- that is a manifest for a different build, or
# a crafted one, and there is no third possibility worth guessing at.
$canonical = @(
    [ordered]@{ label = 'packageZip'; name = $names.packageZipName; claim = $buildManifest.packageZip },
    [ordered]@{ label = 'exe'; name = $names.exeName; claim = $buildManifest.exe },
    [ordered]@{ label = 'dll'; name = $names.reconName; claim = $buildManifest.dll }
)
$expected = @()
foreach ($item in $canonical) {
    [void](Assert-AttrCudaSafeArtifactName -Name ([string]$item.name))
    $claimedName = if ($null -eq $item.claim) { '' } else { [string]$item.claim.name }
    if ($claimedName -cne [string]$item.name) {
        throw "build manifest names $($item.label) '$claimedName'; the canonical name for $SourceCommit is '$($item.name)'. Names are derived, never taken from the manifest."
    }
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3: through the ONE claim-shape predicate the leg job reads with, so nothing is staged that a leg refuses
    $sha = Get-AttrCudaBuildManifestClaimSha256 $buildManifest ([string]$item.label)
    if ($sha -notmatch '^[0-9a-f]{64}$') { throw "build manifest sha256 for $($item.name) is not a lowercase sha256 of the one accepted claim shape" }
    $expected += [ordered]@{ name = [string]$item.name; sha256 = $sha }
}
# Verify each one HERE first: a side-file that does not match on this machine can never match on
# the host, and failing now costs a generator run instead of an agent round trip.
foreach ($item in $expected) {
    $localPath = Assert-AttrCudaDirectChild -Root $BuildDir -Path (Join-Path $BuildDir ([string]$item.name)) -Label "BuildDir/$($item.name)"
    if (-not (Test-Path -LiteralPath $localPath)) { throw "artifact named by the build manifest is missing from BuildDir: $localPath" }
    $actual = Get-ShaLower $localPath
    if ($actual -ne [string]$item.sha256) { throw "sha256 mismatch in BuildDir for $($item.name): manifest $($item.sha256), on disk $actual" }
}
$manifestSha256 = Get-ShaLower $buildManifestPath

$embeddedFunctions = Get-AttrCudaEmbeddedFunctionSource -Name @(
    'Get-AttrCudaArtifactNames',
    'Assert-AttrCudaSafeArtifactName',
    'Assert-AttrCudaDirectChild',
    'Assert-AttrCudaWritableFileSlot',
    'Publish-AttrCudaText',
    'Publish-AttrCudaFileCopy',
    'Publish-AttrCudaFileMove',
    'New-AttrCudaDirectory',
    'Remove-AttrCudaPartialFile',
    'Assert-AttrCudaNoLinkBelowRoot',
    'Remove-AttrCudaTree',
    # OWNER-FOOTAGE-NO-HARDLINK-1: Remove-AttrCudaTree refuses a tree holding a file with a second
    # name (Get-AttrCudaFileId reads the live link count); these three are what it stands on.
    'Initialize-AttrCudaFileIdNative',
    'ConvertTo-AttrCudaFileIdObject',
    'Get-AttrCudaFileId',
    'Remove-AttrCudaFileByProof',
    'Remove-AttrCudaFileById',
    # OWNER-FOOTAGE-NO-HARDLINK-2: the creator journal and the proofs every delete stands on.
    'Add-AttrCudaOwnedRecord',
    'Read-AttrCudaOwnedJournal',
    'Get-AttrCudaOwnershipProof',
    'New-AttrCudaOwnedRoot',
    'New-AttrCudaOwnedFileStream',
    'Remove-AttrCudaInputFileByContent',
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1: a staged build is "sound" exactly when the leg job's own
    # manifest check (playback-attr-3-cuda-job.ps1) accepts it.
    'Assert-AttrCudaBuildManifest',
    # r3 (adversary A1 on ce5a0380): and its artifact claims are read through the ONE claim-shape predicate the leg job reads them with.
    'Get-AttrCudaBuildManifestClaimSha256',
    # r3 (adversary A3 on ce5a0380, A1 on 3bec2622): the one stage lock of a sha in a physical agent root, and the test-only hold seam.
    'Enter-AttrCudaStageLock',
    'Wait-AttrCudaTestHold'
)

if (-not (Test-Path -LiteralPath $OutDir)) { New-Item -ItemType Directory -Path $OutDir -Force | Out-Null }
$OutDir = (Resolve-Path -LiteralPath $OutDir).Path
$jobPath = Join-Path $OutDir "$JobId.job.ps1"

# --- job body template (placeholders are substituted below) ------------------------------------
$template = @'
# -VerifyOnly runs the read-only prefix (name derivation and safety, path containment, side-file
# presence, hashes, manifest binding) and exits without creating, copying, publishing or deleting
# anything. The agent never passes it; the behavioural tests do.
# -TestHoldAfterPartialsPath / -TestLockWaitMarkerPath (VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3): test-only seams for the two-stager
# interleaving test (test_playback_attr_3_cuda_behaviour.py). The agent runs a job with no arguments, so production passes neither.
# -TestHoldBeforeRetirePath (r9, Grok G8 on #814): the same hold between the never-replace guard's read of an unsound staged manifest and its
# retirement by content proof (r9 fix iteration 3: before the other-commit re-read too), so a test can put other bytes at the name meanwhile.
# Production passes none.
param([switch]$VerifyOnly, [string]$TestHoldAfterPartialsPath = '', [string]$TestLockWaitMarkerPath = '', [string]$TestHoldBeforeRetirePath = '')

$ErrorActionPreference = 'Stop'
$SourceCommit = '__SOURCE_COMMIT__'
$JobId = '__JOB_ID__'
$AgentRoot = '__AGENT_ROOT__'
$ManifestName = '__MANIFEST_NAME__'
$ManifestSha256 = '__MANIFEST_SHA256__'
$Expected = __EXPECTED_LITERAL__
$Cache = Join-Path $AgentRoot 'cache'
$Inbox = Join-Path $AgentRoot 'inbox'
# $Work is assigned once, after the stage lock, on the locked root (r16); nothing before the lock uses it.
$Pub = Join-Path $AgentRoot "outbox\$JobId.artifacts"
# OWNER-FOOTAGE-NO-HARDLINK-2: the creator record of everything this job makes under $AgentRoot. No
# delete below ever adopts a name because it looks like this job's.
$OwnedJournal = Join-Path $AgentRoot '.attrcuda-owned.jsonl'

function Say([string]$Message) { Write-Output "[$JobId] $Message" }
function Get-ShaLower([string]$Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant() }

# --- verifiers, embedded VERBATIM from tools/profiling/bachelor/AttrCudaArtifacts.psm1 --------
__EMBEDDED_FUNCTIONS__
# --- end embedded verifiers -------------------------------------------------------------------

$StepLog = [System.Collections.Specialized.OrderedDictionary]::new()
# Set only once this run owns a freshly created outbox. Until then a failure must not write into
# a previous run's artifacts directory -- and -VerifyOnly must not write at all.
$PubReady = $false

function Complete-Failed([int]$Code, [string]$Step, [string]$Message) {
    $StepLog[$Step] = $Code
    Say "FAIL step=$Step exit=$Code $Message"
    if ($PubReady -and (Test-Path -LiteralPath $Pub)) {
        $partial = [ordered]@{
            schema = 'mlvapp.playback-attr-3-cuda-stage.v1'
            sourceCommit = $SourceCommit
            jobId = $JobId
            exitCode = $Code
            failedStep = $Step
            message = $Message
            stagedOnHost = $env:COMPUTERNAME
            steps = $StepLog
        }
        # Still a publish write: slot-checked, and a refusal never masks the original exit code.
        try {
            [void](Publish-AttrCudaText -Path (Join-Path $Pub 'result.json') -Value ($partial | ConvertTo-Json -Depth 10))
        } catch {
            Say "RESULT_JSON_NOT_WRITTEN $($_.Exception.Message)"
        }
    }
    Write-Output "RESULT=STAGE_FAILED STEP=$Step EXIT=$Code"
    exit $Code
}

# Machine-safety boundary: every path this job touches lives under the agent root.
function Assert-UnderAgentRoot([string]$Path, [string]$Label) {
    $full = [IO.Path]::GetFullPath($Path)
    $root = [IO.Path]::GetFullPath($AgentRoot)
    if ($full -ne $root -and -not $full.StartsWith($(if ($root.Substring($root.Length - 1) -eq '\') { $root } else { $root + '\' }), [StringComparison]::OrdinalIgnoreCase)) {
        throw "job-owned path '$Label' resolves outside the agent root: $full"
    }
}
foreach ($check in @(
    @{ path = $Cache; label = 'Cache' },
    @{ path = $Inbox; label = 'Inbox' },
    @{ path = $Pub; label = 'Pub' }
)) { Assert-UnderAgentRoot $check.path $check.label }

# r16 (r14 OPEN A1, adversary on 6882c873): one side-file's inbox, cache and partial paths, built on the CURRENT $Inbox / $Cache. Used in artifactNameSafety on
# the lexical root, and again right after the stage lock on the locked root's final path, so the two can never be built two ways.
function New-JobSideFile([string]$Name, [string]$Sha256) {
    [ordered]@{
        name = $Name
        path = (Assert-AttrCudaDirectChild -Root $Inbox -Path (Join-Path $Inbox $Name) -Label "inbox/$Name")
        cachePath = (Assert-AttrCudaDirectChild -Root $Cache -Path (Join-Path $Cache $Name) -Label "cache/$Name")
        partialPath = (Assert-AttrCudaDirectChild -Root $Cache -Path (Join-Path $Cache "$Name.partial") -Label "cache/$Name.partial")
        sha256 = $Sha256
    }
}

Say "START source=$SourceCommit files=$($Expected.Count)"

# --- names: DERIVED here, then matched against what was baked in ------------------------------
# The baked set is not taken on trust either: the canonical basenames are re-derived on this host
# from $SourceCommit through the same convention the assembler and the attribution job use, and
# the baked names must be exactly those. Then every name is proved to be a plain basename and
# every resolved path a direct child of the directory it belongs to -- before anything is copied,
# renamed or removed. Exit 6 is reserved for this.
try {
    $derived = Get-AttrCudaArtifactNames -SourceCommit $SourceCommit
    $canonicalNames = @($derived.packageZipName, $derived.exeName, $derived.reconName)
    if (@($Expected).Count -ne $canonicalNames.Count) {
        throw "the job was baked with $(@($Expected).Count) artifacts; the convention yields $($canonicalNames.Count) for $SourceCommit"
    }
    if ($ManifestName -cne $derived.buildManifestName) {
        throw "baked manifest name '$ManifestName' is not the canonical '$($derived.buildManifestName)' for $SourceCommit"
    }
    [void](Assert-AttrCudaSafeArtifactName -Name $ManifestName)
    $sideFiles = @()
    foreach ($item in $Expected) {
        $name = [string]$item.name
        [void](Assert-AttrCudaSafeArtifactName -Name $name)
        if ($canonicalNames -cnotcontains $name) {
            throw "baked artifact name '$name' is not one of the canonical names for ${SourceCommit}: $($canonicalNames -join ', ')"
        }
        $sideFiles += New-JobSideFile $name ([string]$item.sha256)
    }
    $manifestSide = Assert-AttrCudaDirectChild -Root $Inbox -Path (Join-Path $Inbox $ManifestName) -Label "inbox/$ManifestName"
    $manifestCachePath = Assert-AttrCudaDirectChild -Root $Cache -Path (Join-Path $Cache $ManifestName) -Label "cache/$ManifestName"
    $manifestPartialPath = Assert-AttrCudaDirectChild -Root $Cache -Path (Join-Path $Cache "$ManifestName.partial") -Label "cache/$ManifestName.partial"
} catch {
    Complete-Failed 6 'artifactNameSafety' $_.Exception.Message
}
$StepLog['artifactNameSafety'] = 0

# Each side-file is addressed by its EXACT derived name -- no directory enumeration, no pattern.
foreach ($item in $sideFiles) {
    if (-not (Test-Path -LiteralPath ([string]$item.path) -PathType Leaf)) {
        Complete-Failed 3 'inboxSideFiles' "expected side-file missing from the inbox: $($item.name)"
    }
}
if (-not (Test-Path -LiteralPath $manifestSide -PathType Leaf)) {
    Complete-Failed 3 'inboxSideFiles' "expected side-file missing from the inbox: $ManifestName"
}
$StepLog['inboxSideFiles'] = 0

$observed = [System.Collections.Specialized.OrderedDictionary]::new()
foreach ($item in $sideFiles) {
    $actual = Get-ShaLower ([string]$item.path)
    $observed[[string]$item.name] = $actual
    if ($actual -ne [string]$item.sha256) {
        Complete-Failed 4 'sideFileHashes' "sha256 mismatch for $($item.name): expected $($item.sha256), arrived $actual"
    }
}
$manifestActualSha = Get-ShaLower $manifestSide
if ($manifestActualSha -ne $ManifestSha256) {
    Complete-Failed 4 'sideFileHashes' "sha256 mismatch for $ManifestName : expected $ManifestSha256, arrived $manifestActualSha"
}
$StepLog['sideFileHashes'] = 0

# The manifest's own claims must still agree with the baked set: identical bytes cannot
# disagree, so this fails only if the baking itself was wrong -- which is worth knowing.
# STAGE-JOB-MANIFEST-DLLPAIR-SHA-1 r2 (r1 SIBLING_SWEEP OPEN): this parse was uncaught, so an inbox manifest that is not JSON (with its sha256 baked) died untyped, exit 1.
# Typed now, as the other binding refusals are: exit 5, nothing written (the lock is not yet taken).
try {
    $arrivedManifest = Get-Content -Raw -LiteralPath $manifestSide | ConvertFrom-Json -ErrorAction Stop
} catch {
    Complete-Failed 5 'manifestBinding' "arrived manifest $ManifestName is not parseable JSON: $($_.Exception.Message -replace '\s+', ' ')"
}
if ($null -eq $arrivedManifest) { Complete-Failed 5 'manifestBinding' "arrived manifest $ManifestName parses to nothing" }
$arrivedCommit = [string]$arrivedManifest.sourceCommit
if ($arrivedCommit.Length -ne $SourceCommit.Length -or -not $arrivedCommit.StartsWith($SourceCommit, [StringComparison]::OrdinalIgnoreCase)) {
    Complete-Failed 5 'manifestBinding' "arrived manifest sourceCommit=$($arrivedManifest.sourceCommit) does not match $SourceCommit"
}
if ($arrivedManifest.pendingSymbolPresence -isnot [bool]) {
    Complete-Failed 5 'manifestBinding' 'arrived manifest has no boolean pendingSymbolPresence; the attribution job would refuse it'
}
foreach ($claimKey in 'packageZip', 'exe', 'dll') {
    $claim = $arrivedManifest.$claimKey
    $claimedName = [string]$claim.name
    if (-not $observed.Contains($claimedName)) {
        Complete-Failed 5 'manifestBinding' "arrived manifest names $claimedName, which is not in the staged set"
    }
    # r3: the digest through the ONE claim-shape predicate (embedded below), never by member access
    if ($observed[$claimedName] -ne (Get-AttrCudaBuildManifestClaimSha256 $arrivedManifest $claimKey)) {
        Complete-Failed 5 'manifestBinding' "arrived manifest sha256 for $claimedName disagrees with the staged bytes"
    }
}
$StepLog['manifestBinding'] = 0

# Everything above is read-only. -VerifyOnly stops here, having touched nothing.
if ($VerifyOnly) {
    Write-Output "RESULT=VERIFY_ONLY_OK SOURCE=$SourceCommit FILES=$($sideFiles.Count) MANIFEST=$ManifestName"
    exit 0
}

# --- VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1: a sound staged build of this sha is never replaced -----
# The cache holds ONE build per sha, and a re-assemble of the same sha is a NEW manifest (build.json
# carries assembledAtUtc). 2026-11-13: two lanes both assembled 23a07757; the later one's suffixed
# stage replaced the manifest a running lease batch had pinned (ad005766 -> f8fc75a2), so the batch
# ended BUILD_MANIFEST_MISMATCH and lost a leg. Every stager reaches the cache only through this job,
# and the agent runs inbox jobs one at a time, so the rule is held here, before the first cache write.
# SOUND = exactly what the leg job (playback-attr-3-cuda-job.ps1) accepts before it runs: the cached
# build.json passes Assert-AttrCudaBuildManifest (this sha, a well-formed dllPairManifestSha256, a
# boolean pendingSymbolPresence), and each of the three cached artifacts, by its derived name, hashes
# to the manifest's packageZip / exe / dll sha256. A sound staged build with these exact manifest
# bytes is reused (STAGE_REUSED_EXISTING, exit 0); with any other manifest it is refused (exit 7).
# Neither writes the cache; both remove this job's own verified inputs from the inbox by content. A
# build.json the leg job would refuse anyway is not a build anyone can run, so it is replaced as before.
#
# r3 (adversary A3 on ce5a0380): the guard and the publication below are ONE step per cache and sha. Two
# agents on one root (each with its own -MutexName, both admitted) both passed an absent-manifest guard; B
# published, then A replaced B's artifacts, deleted B's sound manifest and failed (exit 22): a sound stage
# with no manifest. So this job takes a lock named for the cache directory's full path and the sha (never a
# caller-chosen name) BEFORE the guard reads the cache, and holds it until the process ends, past the last
# cache write (the OS releases it then; an abandoned lock is taken over, because the guard re-reads the cache
# under it). A second stager of the sha waits, then finds the sound build and reuses or refuses it. A lock
# that cannot be had is a refusal (exit 7) with nothing written.
# The lock is keyed on the agent root's PHYSICAL identity (adversary A1 on 3bec2622: a junction alias of the
# same root took a different lexical-path lock), in Enter-AttrCudaStageLock, embedded above.
# r4 (Grok G5 on #814): a busy lock prints STAGE_LOCK_WAIT <root-id> <sha> waiting up to <n> s BEFORE the wait
# (Enter-AttrCudaStageLock), so a stager blocked here is never silent; STAGE_LOCK_WAITED follows the wait.
$StageLockWaitSec = 1800
try {
    $StageLock = Enter-AttrCudaStageLock -Root $AgentRoot -SourceCommit $SourceCommit -WaitSec $StageLockWaitSec -WaitMarkerPath $TestLockWaitMarkerPath
} catch {
    Write-Output "STAGE_REFUSED_STAGE_LOCK sha=$($SourceCommit.Substring(0, 12)) $($_.Exception.Message -replace '\s+', ' ')"
    Complete-Failed 7 'stagedBuildGuard' "the stage lock of $SourceCommit in $AgentRoot could not be taken, so nothing is staged: $($_.Exception.Message)"
}
if (-not $StageLock.held) {
    Write-Output "STAGE_REFUSED_STAGE_LOCK_BUSY sha=$($SourceCommit.Substring(0, 12)) lock=$($StageLock.name) waitedSec=$StageLockWaitSec"
    Complete-Failed 7 'stagedBuildGuard' "another stager of $SourceCommit into $AgentRoot held $($StageLock.name) for $StageLockWaitSec s; nothing is staged"
}
if ($StageLock.waited) { Say "STAGE_LOCK_WAITED another stager of $SourceCommit held $($StageLock.name); the cache is read again under it" }
# r16 (r14 OPEN A1, adversary on 6882c873; siblings :515/:527 and Publish-AttrCudaFileMove / Assert-AttrCudaWritableFileSlot under them): the lock names the root the
# ONE handle Enter-AttrCudaStageLock opened and still holds ($StageLock.rootHandle: no FILE_SHARE_DELETE, so neither the root nor an ancestor can be renamed while this
# job runs). Every path is rebuilt on that root's final path now, before the guard reads the cache: a junction in the lexical -AgentRoot retargeted later moves nothing.
# $Work is assigned here only (nothing before the lock uses it), once, at top level.
$AgentRoot = [string]$StageLock.root
$Cache = Join-Path $AgentRoot 'cache'
$Inbox = Join-Path $AgentRoot 'inbox'
$Pub = Join-Path $AgentRoot "outbox\$JobId.artifacts"
$OwnedJournal = Join-Path $AgentRoot '.attrcuda-owned.jsonl'
$Work = Join-Path $AgentRoot "work\$JobId"
try {
    foreach ($check in @(
        @{ path = $Cache; label = 'Cache' },
        @{ path = $Inbox; label = 'Inbox' },
        @{ path = $Work; label = 'Work' },
        @{ path = $Pub; label = 'Pub' }
    )) { Assert-UnderAgentRoot $check.path $check.label }
    $sideFiles = @(foreach ($item in $sideFiles) { New-JobSideFile ([string]$item.name) ([string]$item.sha256) })
    $manifestSide = Assert-AttrCudaDirectChild -Root $Inbox -Path (Join-Path $Inbox $ManifestName) -Label "inbox/$ManifestName"
    $manifestCachePath = Assert-AttrCudaDirectChild -Root $Cache -Path (Join-Path $Cache $ManifestName) -Label "cache/$ManifestName"
    $manifestPartialPath = Assert-AttrCudaDirectChild -Root $Cache -Path (Join-Path $Cache "$ManifestName.partial") -Label "cache/$ManifestName.partial"
} catch {
    Complete-Failed 7 'stagedBuildGuard' "the job paths could not be rebuilt on the locked root $AgentRoot, so nothing is staged: $($_.Exception.Message)"
}
# --- STAGE-JOB-MANIFEST-DLLPAIR-SHA-1: the INCOMING manifest is judged by the leg job's own rule before the first cache write -----
# The guard below judges only the manifest already in the cache. The manifest about to be published was judged by nothing but the hash and binding checks above, which
# read its sourceCommit and pendingSymbolPresence and never its dllPairManifestSha256, so a build.json with no well-formed dll-pair binding was published and the leg job
# (playback-attr-3-cuda-job.ps1) then refused it as ATTRCUDA_BUILD_MANIFEST_DLLPAIR_UNBOUND, after staging said OK and the leg was lost.
# Here, and not earlier: the stage lock is held and the paths are rebuilt on the locked root, so the refusal is one step with the guard and the publication (no other
# stager of the sha can slip between them); and not later: the guard reads, retires and reuses the cache, and a refused incoming manifest must leave the cache
# (sound or not) exactly as it is, which no step after this point can promise. Nothing before this point has written the cache, the work tree or the outbox.
# The rule is Assert-AttrCudaBuildManifest, embedded verbatim, called as the leg job calls it (this sha, the baked sha256): never a second parser of build.json.
# The judged bytes are the published bytes: the function reads the inbox file ONCE, hashes those bytes against -ExpectedSha256 and parses those same bytes; the publish
# copy below is verified against the same baked $ManifestSha256 (publishManifest). Bytes that are not those bytes surface here as ATTRCUDA_BUILD_MANIFEST_SHA_MISMATCH,
# which is not a content verdict: it is the unreadable refusal (exit 7), never a pass.
# One case reads the cache instead: two stagers of one sha and one set of bytes share the inbox names, and the one that waited on the lock finds the other has published
# and consumed them (test_two_stagers_of_one_sha_into_one_cache_never_lose_the_staged_build). The bytes this job is baked for are then the cached manifest's, and the
# same call judges them there, pinned by the same sha256 (any other bytes are SHA_MISMATCH, no bytes at all are MISSING: exit 7, nothing written); a sound one goes on to
# the guard below, which reuses it.
# The probe that picks the judged path is INSIDE the try (adversary A1 on 34f21923): under $ErrorActionPreference = 'Stop' an inbox that cannot be probed throws, and outside the try
# that would end the job untyped, with neither the unreadable line nor its exit 7. $judgeCalled keeps an ArgumentException from the probe from reading as a verdict on the manifest.
$judgePath = $manifestSide
$judgeCalled = $false
try {
    if (-not (Test-Path -LiteralPath $manifestSide -PathType Leaf)) { $judgePath = $manifestCachePath }
    $judgeCalled = $true
    [void](Assert-AttrCudaBuildManifest -Path $judgePath -ExpectedSha256 $ManifestSha256 -ExpectedSourceCommit $SourceCommit)
} catch {
    $incomingMessage = [string]$_.Exception.Message
    # Only the leg job's own content refusals are a verdict on the incoming manifest (the same allowlist the guard below applies to the cached one).
    $incomingReason = if ($incomingMessage -match '^(ATTRCUDA_BUILD_MANIFEST_(UNPARSEABLE|COMMIT_MISMATCH|DLLPAIR_UNBOUND|SYMBOL_PRESENCE_INVALID)) ') { $Matches[1] }
                      elseif ($judgeCalled -and $_.Exception -is [ArgumentException]) { 'ATTRCUDA_BUILD_MANIFEST_UNPARSEABLE' }
                      else { '' }
    if ($incomingReason) {
        Write-Output "STAGE_REFUSED_INCOMING_MANIFEST sha=$($SourceCommit.Substring(0, 12)) reason=$incomingReason"
        Complete-Failed 8 'incomingManifestJudge' "the incoming manifest $ManifestName would be refused by the leg job ($($incomingMessage -replace '\s+', ' ')), so nothing is staged"
    }
    Write-Output "STAGE_REFUSED_INCOMING_UNREADABLE sha=$($SourceCommit.Substring(0, 12)) $($incomingMessage -replace '\s+', ' ')"
    Complete-Failed 7 'incomingManifestJudge' "the incoming manifest $ManifestName could not be read as the bytes the job was baked for, so nothing is staged: $($incomingMessage -replace '\s+', ' ')"
}
$StepLog['incomingManifestJudge'] = 0
if (Test-Path -LiteralPath $manifestCachePath) {
    $stagedSha = ''
    $unsound = ''
    $unsoundRaw = ''
    $declaredCommit = $null
    try {
        $stagedSha = Get-ShaLower $manifestCachePath
        $staged = $null
        try {
            $staged = Assert-AttrCudaBuildManifest -Path $manifestCachePath -ExpectedSha256 $stagedSha -ExpectedSourceCommit $SourceCommit
        } catch {
            # Only the leg job's own content refusals make a staged build unsound; a read that failed is not a verdict (outer catch: refused).
            if ([string]$_.Exception.Message -notmatch '^ATTRCUDA_BUILD_MANIFEST_(UNPARSEABLE|COMMIT_MISMATCH|DLLPAIR_UNBOUND|SYMBOL_PRESENCE_INVALID) ' -and
                $_.Exception -isnot [ArgumentException]) { throw }
            $unsoundRaw = [string]$_.Exception.Message
            $unsound = ($unsoundRaw -replace '\s+', ' ')
            # r12 (Grok G15 on #814): a COMMIT_MISMATCH carries the commit the judged bytes declare as data; read it from there, never from the message text
            if ($null -ne $_.Exception.Data -and $_.Exception.Data.Contains('declaredCommit')) { $declaredCommit = [string]$_.Exception.Data['declaredCommit'] }
        }
        if (-not $unsound) {
            $cachePathByName = @{}
            foreach ($item in $sideFiles) { $cachePathByName[[string]$item.name] = [string]$item.cachePath }
            foreach ($check in @(@('packageZip', $derived.packageZipName), @('exe', $derived.exeName), @('dll', $derived.reconName))) {
                # r3 (adversary A1 on ce5a0380): read through the ONE claim-shape predicate the leg job reads it with (embedded verbatim
                # in both), so the leg and this guard accept exactly the same claims; '' is a claim the leg refuses, so the build is unsound.
                $claimSha = Get-AttrCudaBuildManifestClaimSha256 $staged ([string]$check[0])
                $cachedPath = $cachePathByName[[string]$check[1]]
                if ([string]::IsNullOrWhiteSpace($claimSha)) { $unsound = "it carries no sha256 of the accepted claim shape for $($check[0])"; break }
                if (-not (Test-Path -LiteralPath $cachedPath -PathType Leaf)) { $unsound = "$($check[1]) is not in the cache"; break }
                if ((Get-ShaLower $cachedPath) -ne $claimSha.ToLowerInvariant()) { $unsound = "the cached $($check[1]) differs from the manifest's $($check[0]) sha256"; break }
            }
        }
    } catch {
        # A staged build this job cannot read is not one it may replace: fail closed, write nothing.
        Write-Output "STAGE_REFUSED_STAGED_UNREADABLE sha=$($SourceCommit.Substring(0, 12)) incoming=$($ManifestSha256.Substring(0, 8)) $($_.Exception.Message -replace '\s+', ' ')"
        Complete-Failed 7 'stagedBuildGuard' "the staged build of $SourceCommit could not be read, so it is not replaced: $($_.Exception.Message)"
    }
    if ($unsound) { Wait-AttrCudaTestHold -Path $TestHoldBeforeRetirePath }
    if ($unsound -match '^ATTRCUDA_BUILD_MANIFEST_COMMIT_MISMATCH ') {
        # r9 fix iteration (adversary A1 on 9825bfd9): the cache name is the sha's first 12 hex, so a manifest of ANOTHER commit with the same 12 can stand at
        # it, sound for that commit and maybe pinned by its lease batch. It is not this commit's unsound build: never replaced, nothing is staged. (Any other
        # sourceCommit -- not a sha, or another prefix -- is this name's own corrupt build and is replaced as before.)
        # r10 (adversary A1 on 0b1fcfe2): the commit is the one the JUDGED bytes declare, never a second read of the file: Assert-AttrCudaBuildManifest parses
        # the very bytes it hashed to $stagedSha (one read), and its COMMIT_MISMATCH names that declaration. A second read (r9: hash, read, hash) could parse
        # bytes swapped in and out between its three opens. A refusal of any other shape names no commit: fail closed, nothing is replaced.
        # r12 (Grok G15 on #814): that commit is Assert's Exception.Data['declaredCommit'], a value, never a parse of the message text: r10 matched the message
        # byte for byte against a copy of Assert's wording, so any drift on either side failed every COMMIT_MISMATCH closed and wedged the sha.
        if ($null -eq $declaredCommit) {
            Write-Output "STAGE_REFUSED_STAGED_UNREADABLE sha=$($SourceCommit.Substring(0, 12)) incoming=$($ManifestSha256.Substring(0, 8)) the COMMIT_MISMATCH refusal names no commit: $unsound"
            Complete-Failed 7 'stagedBuildGuard' "the staged build of $SourceCommit (COMMIT_MISMATCH) names no commit, so it is not replaced: $unsound"
        }
        $cachedCommit = $declaredCommit
        # r24 (adversary pass-25 A1 on 63887a9c): ordinal compares, and a declaration that is not plainly ANOTHER prefix is refused, never replaced. -ieq/-ine are culture comparisons
        # that ignore U+200B, so a declaration that only culture-matched this commit's 12 hex (or was a ZWSP-laden copy of another commit's) was not "40-hex" and fell through to
        # the replace path below. The declaration's hex digits alone (every other character dropped, so no zero-width, format or separator character can hide a prefix) are read
        # against this name's 12 hex: a declaration whose digits start with them and that is not this commit is somebody's build under this name, whatever its length or shape.
        $declaredHexDigits = $cachedCommit -replace '[^0-9a-fA-F]', ''
        $isThisCommit = ($cachedCommit.Length -eq $SourceCommit.Length -and $cachedCommit.StartsWith($SourceCommit, [StringComparison]::OrdinalIgnoreCase))
        if ($declaredHexDigits.StartsWith($SourceCommit.Substring(0, 12), [StringComparison]::OrdinalIgnoreCase) -and -not $isThisCommit) {
            Write-Output "STAGE_REFUSED_STAGED_OTHER_COMMIT sha=$($SourceCommit.Substring(0, 12)) staged=$($stagedSha.Substring(0, 8)) stagedCommit=$cachedCommit incoming=$($ManifestSha256.Substring(0, 8))"
            Complete-Failed 7 'stagedBuildGuard' "the cache name of $SourceCommit holds the build of $cachedCommit (the same 12-hex prefix); another commit's build is never replaced, so nothing is staged"
        }
    }
    if ($unsound) {
        Say "replacing a staged build that is not sound ($unsound); staged manifest $stagedSha"
        # r8 (adversary A1 on 0c0eafd7): the unsound manifest leaves the cache name BEFORE any artifact is renamed in. Left standing, a reader that hashed the repaired
        # artifacts against it found it sound and pinned it, and the publish below then replaced it. Removed by content proof only (the bytes judged unsound);
        # anything else at the name is left and nothing is staged.
        if (-not (Remove-AttrCudaInputFileByContent -TrustedRoot $AgentRoot -Path $manifestCachePath -ExpectedSha256 $stagedSha)) {
            Write-Output "STAGE_REFUSED_STAGED_UNRETIRED sha=$($SourceCommit.Substring(0, 12)) staged=$($stagedSha.Substring(0, 8)) incoming=$($ManifestSha256.Substring(0, 8))"
            Complete-Failed 7 'stagedBuildGuard' "the unsound staged manifest of $SourceCommit could not be removed by content proof before the repair, so nothing is staged"
        }
    } else {
        foreach ($item in $sideFiles) { [void](Remove-AttrCudaInputFileByContent -TrustedRoot $AgentRoot -Path ([string]$item.path) -ExpectedSha256 ([string]$item.sha256)) }
        [void](Remove-AttrCudaInputFileByContent -TrustedRoot $AgentRoot -Path $manifestSide -ExpectedSha256 $ManifestSha256)
        if ($stagedSha -ceq $ManifestSha256) {
            Write-Output "STAGE_REUSED_EXISTING sha=$($SourceCommit.Substring(0, 12)) manifest=$($stagedSha.Substring(0, 8)) manifestSha256=$stagedSha"
            Write-Output "RESULT=STAGE_OK SOURCE=$SourceCommit FILES=0 CACHE=$Cache REUSED=1"
            exit 0
        }
        Write-Output "STAGE_REFUSED_STAGED_OTHER_MANIFEST sha=$($SourceCommit.Substring(0, 12)) staged=$($stagedSha.Substring(0, 8)) incoming=$($ManifestSha256.Substring(0, 8)) stagedSha256=$stagedSha incomingSha256=$ManifestSha256"
        Complete-Failed 7 'stagedBuildGuard' "the cache already holds a sound build of $SourceCommit (manifest $stagedSha); a staged build is never replaced, a lease batch may have pinned it. Pin that manifest (Get-VenueStagedBuildManifest) instead of re-staging."
    }
}
$StepLog['stagedBuildGuard'] = 0

# Each container is created explicitly, parent first (never as a side effect of -Force on a deeper
# path), so every one of them is link-checked. The work and outbox trees are created FRESH and
# recorded: a tree already standing at either name that this job's journal does not prove (an older
# build's) is moved aside and left, never deleted; one an earlier run recorded is swept by proof.
[void](New-AttrCudaDirectory -Path (Join-Path $AgentRoot 'work'))
[void](New-AttrCudaDirectory -Path (Join-Path $AgentRoot 'outbox'))
$workRoot = New-AttrCudaOwnedRoot -TrustedRoot $AgentRoot -Path $Work -OwnedJournal $OwnedJournal
$pubRoot = New-AttrCudaOwnedRoot -TrustedRoot $AgentRoot -Path $Pub -OwnedJournal $OwnedJournal
if ($workRoot.Quarantined -ne '') { Say "SCRATCH an unproven tree stood at the work path; left untouched at $($workRoot.Quarantined)" }
if ($pubRoot.Quarantined -ne '') { Say "SCRATCH an unproven tree stood at the outbox path; left untouched at $($pubRoot.Quarantined)" }
[void](New-AttrCudaDirectory -Path $Cache)
$PubReady = $true

# Job-owned TEMP before anything else runs.
$Scratch = Join-Path $Work '.job-tmp'
New-Item -ItemType Directory -Path $Scratch -Force | Out-Null
$env:TEMP = $Scratch
$env:TMP = $Scratch

# --- transactional publish into the cache: .partial, verify, rename, manifest LAST -------------
# Every path below was resolved and proved a direct child of $Cache during artifactNameSafety;
# none is reconstructed from a string here.
$partialPaths = @()
foreach ($item in $sideFiles) { $partialPaths += [string]$item.partialPath }
$partialPaths += $manifestPartialPath
function Remove-JobPartials {
    # Files only: a .partial occupied by a directory or a link is LEFT IN PLACE and reported, never
    # recursed into (sol PR #133 r3: -Recurse can follow a junction out of the cache). It cannot
    # prompt, because Remove-AttrCudaPartialFile never asks Remove-Item to delete a container.
    foreach ($p in $script:partialPaths) { [void](Remove-AttrCudaPartialFile -TrustedRoot $AgentRoot -Path $p -OwnedJournal $OwnedJournal) }
}

try {
    foreach ($item in $sideFiles) {
        $partial = [string]$item.partialPath
        [void](Publish-AttrCudaFileCopy -Source ([string]$item.path) -Destination $partial -OwnedJournal $OwnedJournal)
        if ((Get-ShaLower $partial) -ne [string]$item.sha256) { throw "sha256 did not round-trip into the cache for $($item.name)" }
    }
} catch {
    Remove-JobPartials
    Complete-Failed 20 'publishPartials' $_.Exception.Message
}
$StepLog['publishPartials'] = 0
# Test-only (r3): with -TestHoldAfterPartialsPath the partials are copied and verified and the job waits here (bounded) so a second stager can run
# meanwhile; production passes none and this returns at once.
Wait-AttrCudaTestHold -Path $TestHoldAfterPartialsPath

try {
    foreach ($item in $sideFiles) {
        [void](Publish-AttrCudaFileMove -Source ([string]$item.partialPath) -Destination ([string]$item.cachePath))
    }
} catch {
    Remove-JobPartials
    Complete-Failed 21 'publishRename' $_.Exception.Message
}
$StepLog['publishRename'] = 0

try {
    [void](Assert-AttrCudaWritableFileSlot -Path $manifestCachePath)
    [void](Publish-AttrCudaFileCopy -Source $manifestSide -Destination $manifestPartialPath -OwnedJournal $OwnedJournal)
    if ((Get-ShaLower $manifestPartialPath) -ne $ManifestSha256) { throw "sha256 did not round-trip into the cache for $ManifestName" }
    [void](Publish-AttrCudaFileMove -Source $manifestPartialPath -Destination $manifestCachePath)
} catch {
    Remove-JobPartials
    Complete-Failed 22 'publishManifest' $_.Exception.Message
}
$StepLog['publishManifest'] = 0

# The side-files are MOVED, not copied: leaving the package sitting in the inbox invites a
# later job to stage a stale copy of it. Removal happens only after the cache publish is
# complete, so an interrupted run leaves the inbox intact and is simply re-runnable.
# Plain-file removal only (never a directory, never through a link): the same guarded helper.
# The ancestor chain from $AgentRoot is re-checked at deletion time (sol PR #133 r8: a linked inbox).
# These inbox files arrived from the submitter, so no creating handle exists to record. The proof is
# their CONTENT: each is removed only if the bytes read through the deleting handle are the very
# bytes this job verified and published (Remove-AttrCudaInputFileByContent); a name that is
# anything else is left.
foreach ($item in $sideFiles) { [void](Remove-AttrCudaInputFileByContent -TrustedRoot $AgentRoot -Path ([string]$item.path) -ExpectedSha256 ([string]$item.sha256)) }
[void](Remove-AttrCudaInputFileByContent -TrustedRoot $AgentRoot -Path $manifestSide -ExpectedSha256 $ManifestSha256)
$StepLog['inboxCleanup'] = 0
# $item.path and $manifestSide are the values Assert-AttrCudaDirectChild returned: a full path
# already proved to sit directly in the inbox. This is the Remove-Item the traversal finding was
# about, and it no longer has a string to reconstruct.

$published = [System.Collections.Specialized.OrderedDictionary]::new()
foreach ($item in $sideFiles) { $published[[string]$item.name] = [string]$item.sha256 }
$published[$ManifestName] = $ManifestSha256
$result = [ordered]@{
    schema = 'mlvapp.playback-attr-3-cuda-stage.v1'
    sourceCommit = $SourceCommit
    jobId = $JobId
    exitCode = 0
    cache = $Cache
    published = $published
    manifestPublishedLast = $true
    stagedOnHost = $env:COMPUTERNAME
    stagedAtUtc = (Get-Date).ToUniversalTime().ToString('o')
    steps = $StepLog
}
try { [void](Publish-AttrCudaText -Path (Join-Path $Pub 'result.json') -Value ($result | ConvertTo-Json -Depth 10)) } catch { Complete-Failed 23 'publishResult' $_.Exception.Message }
Write-Output "RESULT=STAGE_OK SOURCE=$SourceCommit FILES=$($published.Count) CACHE=$Cache ARTIFACTS=$Pub"
exit 0
'@

$expectedLiteral = '@(' + (($expected | ForEach-Object {
    "[ordered]@{ name = '" + ([string]$_.name).Replace("'", "''") + "'; sha256 = '" + [string]$_.sha256 + "' }"
}) -join ', ') + ')'

$text = $template.
    Replace('__SOURCE_COMMIT__', $SourceCommit).
    Replace('__JOB_ID__', $JobId).
    Replace('__AGENT_ROOT__', $AgentRoot.Replace("'", "''")).
    Replace('__MANIFEST_NAME__', $names.buildManifestName).
    Replace('__MANIFEST_SHA256__', $manifestSha256).
    Replace('__EXPECTED_LITERAL__', $expectedLiteral)
# LAST: the module text is spliced in after every other substitution, so no placeholder rule can
# rewrite a character inside the verbatim verifier source.
$text = $text.Replace('__EMBEDDED_FUNCTIONS__', $embeddedFunctions)

[IO.File]::WriteAllText($jobPath, $text, [Text.UTF8Encoding]::new($false))

[pscustomobject]@{
    jobFile = $jobPath
    jobId = $JobId
    sourceCommit = $SourceCommit
    agentRoot = $AgentRoot
    # Exactly these files must be dropped into <agent root>\inbox beside the job, by their
    # own names. The agent executes only *.job.ps1 and leaves the rest untouched.
    inboxSideFiles = @(@($expected | ForEach-Object { [string]$_.name }) + @($names.buildManifestName))
    buildManifestName = $names.buildManifestName
    buildManifestSha256 = $manifestSha256
}
