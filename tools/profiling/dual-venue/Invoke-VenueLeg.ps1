# Invoke-VenueLeg.ps1 -- run ONE leg on ONE venue and ALWAYS write a typed receipt.
# DUAL-VENUE-EVIDENCE-1 (C2). RUN THIS ON THE VM. Methodology: docs/dual-venue-evidence.md.
#
#   pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueLeg.ps1 `
#       -Venue ultra-magnus -LegSpec tools\profiling\dual-venue\legs\m16-1243-look.json `
#       -SourceCommit <40-hex> -BuildManifestSha256 <64-hex> -Backend cpu
#
# DISPLAY MATRIX (DUAL-VENUE-DISPLAY-MATRIX-1): -LegSet <name> -Repeats N runs a tracked leg set (tools\profiling\dual-venue\legsets\<name>.json; the standard one is
# display-matrix: {fullscreen, windowed} x {scale 1, 2, 4} x {cuda, cpu}) through this script leg by leg, interleaved across the repeats, and writes ONE summary table;
# -PlanOnly prints the planned legs and runs nothing (docs/dual-venue-evidence.md, "Display matrix (standard playback benchmark)"). A leg's optional displayMode
# (fullscreen | windowed) reaches the generator as the app's --windowed; the receipt carries the requested AND the observed mode and FAILS CLOSED (INVALID) when they differ.
#
# The flow (each step a refusal the code enforces, each refusal a receipt):
#   1. read the leg spec (legSpecSha256 = sha256 of its bytes) and the venue table; the venue's ROLE
#      for the leg's card comes from venues.json, never from an argument (P3). PRODUCTION reads the venue table
#      AND the per-venue consent ONLY from the tracked files at the COMMITTED revision (git HEAD) and refuses when
#      the working copy differs (round 3): a file a caller writes is never consent. The path/script overrides are
#      test-only and refused unless -OfflineTestMode, which can never reach a venue (see below);
#   2. ADMIT THE CLIP (round 2, owner rule 2026-09-30): a leg names a CONSENTED CLIP ID, never a path. A tracked
#      fixture (2 / 16 frames) is refused by master's length gate (FIXTURE_REFUSED_CLIP_TOO_SHORT); a clip this
#      VENUE has no owner-typed record for in venue-clip-consent.json is refused (VENUE_CLIP_CONSENT_ABSENT);
#      a play window under the lowest floor (10 s, an HFR clip's; 20 s otherwise, applied at the venue) is refused
#      (PLAY_WINDOW_TOO_SHORT); the reviewed cleanup switch must be on
#      (OWNER_CLIP_REFUSED_PENDING_CROSS_VOLUME_2). All BEFORE anything is generated or submitted;
#   3. generate the job (tools/profiling/bachelor/playback-attr-3-cuda-job.ps1 -ClipId -PlaySeconds -Venue -Backend ...):
#      the generator resolves the clip by id and refuses what master's clip-length gate refuses. VENUE-LEG-LAUNCH-IDLE-GAP-1: with -PrepareOnly the run ends here with a bundle (no
#      share, no job, no receipt); a leg given that bundle uses its job only when every recorded input is its own, so a lease does not idle through the generation;
#   4. bounded health probe on the venue (P5) -> VENUE_UNHEALTHY, the leg is NOT submitted;
#   5. P6: the declared -Venue must agree with Get-AttrCudaMeasurementVenue on the host the probe ran
#      on, and the host must be the venue table's expectedHost -> VENUE_HOST_MISMATCH;
#   6. the staged build and smoke-runner closure must be the ones named (never a different build)
#      -> DEVICE_UNAVAILABLE; submit THROUGH um-run.ps1 (NA-7), with -NotAfterBudgetSec, this call's own wait counted
#      by the drop from the drop (Get-DvJobNotAfter; the probe's submit too), judged against the drop um-run reports and printed
#      as DVE_NOT_AFTER (DVE_NOT_AFTER_DROP_LATE, a defect signal, if the drop's value did not cover it). (No registry snapshot is taken any more: master
#      isolates an automation run's settings store; the receipt proves it from the run log.)
#   7. read summary.json / evidence-manifest.json / artifact-index.json plus the launcher's result.json and the app's
#      run log, copy metrics VERBATIM, RE-DERIVE the receipt oracle's verdict from the run log (source_advanced /
#      required_source_frames / native fps / pace / fps override / wrap / the nonce the app echoed vs the nonce the
#      launcher generated), map the job's RESULT to a P4 outcome, evaluate the role's criteria, write the receipt. A
#      PASS/FAIL without a valid verdict is INVALID.
#
# PRODUCTION RECEIPTS ARE ADVISORY (DUAL-VENUE-EVIDENCE-2 round 2): no venue-held anchor exists, so a PASS/FAIL receipt that re-derives is written
# with verification.status = ADVISORY, outcomeDetail prefixed "ADVISORY (VENUE_ANCHOR_ABSENT; never a usable PASS)", and DVE_VERIFICATION=ADVISORY is
# printed; Test-DvReceiptValid returns valid=false for it. Production PASS verification is DUAL-VENUE-PASS-PROVENANCE-1 (docs/dual-venue-evidence.md).
#
# OFFLINE TEST MODE (-OfflineTestMode, tests only): lets a test supply its own consent file, venue table, generator
# and um-run stub. It can NEVER submit a job to a venue: -UmRunScript is required and may not be um-run.ps1 (by path or by
# content), and every venue's agentShare must be a local directory under the OS temp folder (never a UNC share). A receipt
# it writes says admission.mode = offline-test and is not evidence (Test-DvReceiptValid refuses it).
#
# EXIT CODE IS NEVER EVIDENCE: 0 means "a receipt was written" (whatever its outcome), 2 means the
# receipt itself could not be written. Read the receipt.

[CmdletBinding(DefaultParameterSetName = 'Leg')]
param(
    # Two modes. 'Leg' (the default, unchanged) runs ONE leg spec. 'Set' (DUAL-VENUE-DISPLAY-MATRIX-1) runs a tracked LEG SET: every cell of it, -Repeats times, interleaved, and writes one
    # summary table. -Venue / -SourceCommit / -BuildManifestSha256 are mandatory for a leg and for a set that runs (checked by hand in set mode, because -PlanOnly needs none).
    [Parameter(ParameterSetName = 'Leg', Mandatory = $true)][Parameter(ParameterSetName = 'Set')][ValidateSet('bachelor', 'ultra-magnus')][string]$Venue,
    [Parameter(ParameterSetName = 'Leg', Mandatory = $true)][string]$LegSpec,
    # The leg set to run, by name: tools\profiling\dual-venue\legsets\<name>.json (e.g. display-matrix).
    [Parameter(ParameterSetName = 'Set', Mandatory = $true)][ValidatePattern('^[a-z0-9][a-z0-9-]{1,62}$')][string]$LegSet,
    # How many times the set's cells are walked (repeat 1 forward, repeat 2 back, ...: the cells are interleaved across repeats).
    [Parameter(ParameterSetName = 'Set')][ValidateRange(1, 20)][int]$Repeats = 1,
    # Print the planned legs and stop: nothing is generated, probed or submitted, and no venue, commit or build is needed.
    [Parameter(ParameterSetName = 'Set')][switch]$PlanOnly,
    [Parameter(ParameterSetName = 'Leg', Mandatory = $true)][Parameter(ParameterSetName = 'Set')][ValidatePattern('^[0-9a-f]{64}$')][string]$BuildManifestSha256,
    [Parameter(ParameterSetName = 'Leg', Mandatory = $true)][Parameter(ParameterSetName = 'Set')][ValidatePattern('^[0-9a-f]{40}\z')][string]$SourceCommit,
    # In set mode, only the cells of this backend are run (default: every backend the set lists).
    [ValidateSet('cuda', 'cpu')][string]$Backend = '',
    # Run only the health probe (and P6) and stop: records the venue's state without running the leg.
    [switch]$HealthOnly,
    # BACHELOR-LEASE-BATCH-LEGS-1: the batch token of Invoke-VenueLeaseBatch.ps1. The leg's job id then ends "-lb<token>", so the venue agent runs
    # it on that batch's parked quiet lease instead of requesting one (ultra-magnus-agent.ps1, lease-batch block). Nothing else about the leg changes.
    [Parameter(ParameterSetName = 'Leg')][ValidatePattern('^[0-9a-f]{12}$')][string]$LeaseBatch = '',
    # VENUE-LEG-LAUNCH-IDLE-GAP-1: the id of that batch's lease (valid only with -LeaseBatch). When given, the leg reads the agent's own receipt for the lease after its health job
    # returned, and stops before its leg job when the agent has already ended it (DVE_LEASE_BATCH_GONE).
    [Parameter(ParameterSetName = 'Leg')][string]$LeaseBatchLeaseId = '',
    # VENUE-LEG-LAUNCH-IDLE-GAP-1: -PrepareOnly runs this leg's own path up to the generated job and stops: it writes a bundle beside the job in its local work directory, prints
    # `DVE_PREPARED sha256=<64 hex> path=<file>` and exits 0. It submits nothing, touches no share and writes no receipt; any refusal or error is one line, DVE_PREPARE_REFUSED, exit 3.
    [Parameter(ParameterSetName = 'Leg')][switch]$PrepareOnly,
    # That bundle, and the sha256 the preparation printed (both or neither). The leg reads its own spec, commit, consent and venue table as always and uses the prepared job only when
    # every recorded input, argument and file is equal to its own (DVE_PREPARED_USED); otherwise it says which is not (DVE_PREPARED_REJECTED reason=<field>) and generates afresh.
    [Parameter(ParameterSetName = 'Leg')][string]$PreparedBundle = '',
    [Parameter(ParameterSetName = 'Leg')][ValidatePattern('^[0-9a-f]{64}\z')][string]$PreparedBundleSha256 = '',
    # EXPORT-VENUE-LEG-1 r19 (sol r18 B1): the sha256 of the RAW spec bytes the lease batch's export-budget preflight judged. When given, the bytes this leg reads must be those bytes,
    # or the leg refuses DVE_LEG_SPEC_CHANGED before anything is generated or submitted: a lease is never spent on a spec the budget did not judge. Empty (every other caller): no check.
    [Parameter(ParameterSetName = 'Leg')][ValidatePattern('^[0-9a-f]{64}\z')][string]$ExpectSpecSha256 = '',
    [string]$Actor = '',
    # Where receipts go. Default: <main checkout>\.claude-state\dual-venue\receipts (gitignored). Must sit under a
    # `.claude-state` directory in production (a receipt and its evidence name an owner clip's run).
    [string]$ReceiptRoot = '',
    # Where the LOOK sheet is copied as sheet-<legId>-<venue>-<backend>-<flavor>.png (for showing the owner; the leg id keeps two look legs of one venue apart). It is a sheet of OWNER
    # footage: it must sit under a `.claude-state` directory (the same guard New-VenueSheetPair.ps1 enforces).
    [string]$SheetCopyDir = '',
    # TEST SEAMS. Refused unless -OfflineTestMode (production passes none of these): the consent file, the venue table,
    # the repo root, the work dir, the generator and the um-run script are all things a caller must not be able to swap.
    [switch]$OfflineTestMode,
    [string]$ConsentPath = '',
    [string]$VenueTablePath = '',
    [string]$RepoRoot = '',
    [string]$WorkDir = '',
    [string]$UmRunScript = '',
    [string]$GeneratorScript = ''
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
trap {
    # VENUE-LEG-LAUNCH-IDLE-GAP-1: a preparation that throws anywhere ends in its one typed line (ASCII, one line: ConvertTo-DvOneLineText's rule, inline because the module may be what
    # failed). Every other run: `break` rethrows the same error unchanged.
    if (-not $PrepareOnly) { break }
    Write-Output "DVE_PREPARE_REFUSED detail=$([regex]::Replace([string]$_.Exception.Message, '[^\x20-\x7E]', { param($m) '\u{0:X4}' -f [int][char]$m.Value }))"
    exit 3
}
Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force

# --- test seams are closed in production (round 3, sol BLOCKER) -------------------------------------
foreach ($seam in 'ConsentPath', 'VenueTablePath', 'RepoRoot', 'WorkDir', 'UmRunScript', 'GeneratorScript') {
    if ($PSBoundParameters.ContainsKey($seam) -and -not $OfflineTestMode) {
        throw "DVE_TEST_SEAM_IN_PRODUCTION -$seam is a test-only override and is refused without -OfflineTestMode: consent and the venue table are read only from the committed tracked files"
    }
}
if ($OfflineTestMode) {
    if (-not $PSBoundParameters.ContainsKey('UmRunScript')) { throw 'DVE_OFFLINE_TEST_REQUIRES_STUB_UMRUN offline test mode needs an explicit -UmRunScript stub; the real um-run.ps1 is never a default here' }
    $realUmRun = [IO.Path]::GetFullPath((Join-Path $here '..\um-run.ps1'))
    $stubFull = [IO.Path]::GetFullPath((Resolve-Path -LiteralPath $UmRunScript).Path)
    if ($stubFull -ieq $realUmRun -or ((Test-Path -LiteralPath $realUmRun -PathType Leaf) -and (Get-DvSha256OfFile $stubFull) -eq (Get-DvSha256OfFile $realUmRun))) {
        throw 'DVE_OFFLINE_TEST_REFUSES_REAL_UMRUN offline test mode can never use um-run.ps1 (by path or content): it would submit a job'
    }
}
if ($PSBoundParameters.ContainsKey('LeaseBatchLeaseId') -and (-not $LeaseBatch -or [string]::IsNullOrWhiteSpace($LeaseBatchLeaseId))) {
    throw 'DVE_LEASE_ID_WITHOUT_BATCH -LeaseBatchLeaseId names the lease of -LeaseBatch: it needs that token and a non-empty lease id'
}
if ($PrepareOnly -and ($HealthOnly -or $LeaseBatch -or $PreparedBundle -or $PreparedBundleSha256)) {
    throw 'DVE_PREPARE_ONLY_ALONE -PrepareOnly prepares a job outside any lease: it takes no -HealthOnly, no -LeaseBatch and no prepared bundle'
}
if ([string]::IsNullOrWhiteSpace($PreparedBundle) -ne [string]::IsNullOrWhiteSpace($PreparedBundleSha256)) {
    throw 'DVE_PREPARED_BUNDLE_INCOMPLETE -PreparedBundle and -PreparedBundleSha256 are given together or not at all'
}
# r4 A2: the helper RETURNS the normalised full path it certified and the value used from here on is THAT one (a relative value is resolved once, against the PowerShell location)
if (-not [string]::IsNullOrWhiteSpace($SheetCopyDir)) {
    $SheetCopyDir = Test-DvLocalReceiptRoot -Path $SheetCopyDir
    if (-not $SheetCopyDir) { throw 'DVE_SHEET_COPY_MUST_STAY_LOCAL -SheetCopyDir must be a LOCAL path (no UNC, device path, venue agentShare or network drive) under a .claude-state directory; a sheet of owner footage is never committed, attached or published' }
}

# --- SET MODE, part 1 (DUAL-VENUE-DISPLAY-MATRIX-1): expand the leg set into its planned legs and print them. -PlanOnly stops here: nothing is generated, probed or submitted. ---
$setPlan = $null
if ($PSCmdlet.ParameterSetName -eq 'Set') {
    if ($HealthOnly) { throw 'DVE_LEGSET_HEALTH_ONLY_REFUSED -HealthOnly probes one venue for one leg; run it with -LegSpec' }
    $setPlan = Get-DvLegSetPlan -LegSetPath (Join-Path $here "legsets\$LegSet.json") -Repeats $Repeats -Backend $Backend
    Write-Output "DVE_LEGSET=$($setPlan.legSet) CARD=$($setPlan.card) CLIP=$($setPlan.clipId) CELLS=$(@($setPlan.cells).Count) REPEATS=$Repeats LEGS=$(@($setPlan.plan).Count)"
    foreach ($entry in $setPlan.plan) {
        Write-Output ('DVE_PLAN {0}/{1} repeat={2} cell={3} leg={4} backend={5} display={6} scale={7} resolution={8}' -f $entry.seq, @($setPlan.plan).Count, $entry.repeat, $entry.cellId, $entry.legId, $entry.backend, $entry.displayMode, $entry.scaleFactor, (Get-DvScaleLabel -Factor $entry.scaleFactor))
    }
    if ($PlanOnly) { exit 0 }
    foreach ($needed in 'Venue', 'SourceCommit', 'BuildManifestSha256') {
        if (-not $PSBoundParameters.ContainsKey($needed)) { throw "DVE_LEGSET_REQUIRES_$($needed.ToUpperInvariant()) a leg set that runs needs -$needed (use -PlanOnly to print the plan alone)" }
    }
}

if ([string]::IsNullOrWhiteSpace($RepoRoot)) { $RepoRoot = (Resolve-Path (Join-Path $here '..\..\..')).Path }
if ([string]::IsNullOrWhiteSpace($UmRunScript)) { $UmRunScript = Join-Path $here '..\um-run.ps1' }
# EXPORT-VENUE-LEG-1: an export leg's default generator is ..\bachelor\export-stage-job.ps1 (chosen once the spec is read, below)
$generatorDefaulted = [string]::IsNullOrWhiteSpace($GeneratorScript)
if ($generatorDefaulted) { $GeneratorScript = Join-Path $here '..\bachelor\playback-attr-3-cuda-job.ps1' }
if ([string]::IsNullOrWhiteSpace($ReceiptRoot)) {
    # .claude-state is gitignored, so a worktree has none: resolve the MAIN checkout from the git common dir.
    $common = (& git -C $RepoRoot rev-parse --path-format=absolute --git-common-dir 2>$null)
    $mainRoot = if ($LASTEXITCODE -eq 0 -and $common) { Split-Path -Parent ([string]$common) } else { $RepoRoot }
    $ReceiptRoot = Join-Path $mainRoot '.claude-state\dual-venue\receipts'
}
$rrCert = $(if ($OfflineTestMode) { $ReceiptRoot } else { Test-DvLocalReceiptRoot -Path $ReceiptRoot })
if (-not $rrCert) {
    throw 'DVE_RECEIPT_ROOT_MUST_STAY_LOCAL -ReceiptRoot must be a LOCAL path (no UNC, device path, venue agentShare or network drive) under a .claude-state directory: a receipt and its evidence name an owner clip''s run'
}
$ReceiptRoot = $rrCert
# The hashed run evidence (summary, manifest, result, run log, um-run record) goes in a sibling of the receipts directory. It names an
# owner clip's run too, so in production that directory must ALSO sit under .claude-state (a ReceiptRoot of `.claude-state` itself would not).
$evidenceBase = Join-Path (Split-Path -Parent $ReceiptRoot) 'evidence'
$evCert = $(if ($OfflineTestMode) { $evidenceBase } else { Test-DvLocalReceiptRoot -Path $evidenceBase })
if (-not $evCert) {
    throw 'DVE_RECEIPT_ROOT_MUST_STAY_LOCAL the evidence directory beside -ReceiptRoot must be a LOCAL path (no UNC, device path, venue agentShare or network drive) under a .claude-state directory: the run evidence names an owner clip''s run'
}
$evidenceBase = $evCert
if ([string]::IsNullOrWhiteSpace($Actor)) { $Actor = "dual-venue-runner@$($env:COMPUTERNAME)" }
$runStamp = [DateTime]::UtcNow.ToString('yyyyMMddHHmmss')

# --- SET MODE, part 2: run every planned leg through THIS script as a child (a leg ends in `exit`, and every leg writes its own receipt exactly as a single leg does), then read the
# receipts back and write ONE summary table. A leg that ended in any outcome (a refusal included) is a row; the walk never stops on one, so the table says what each cell did. ---
if ($null -ne $setPlan) {
    $pwshExe = (Get-Process -Id $PID).Path
    $rows = [System.Collections.Generic.List[object]]::new()
    $total = @($setPlan.plan).Count
    # r6 (adversary-de8e3799.json A3): every entry's planned leg type is read HERE, at planning, before any leg runs (a spec replaced later grants nothing)
    # (adversary-7efea617.json A4: Complete-VenueProcess too, so a bounded read of a receipt or result.json given up on never holds this process at its exit)
    Import-Module (Join-Path $here 'VenueChain.psm1') -Function Get-VenueLegHostLoad, Get-VenueReferenceHostLoadRefusal, Get-VenuePlannedLegType, Complete-VenueProcess -DisableNameChecking -Force
    $plannedTypes = @{}
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A3): no re-read of the path. The type is the planner's (Get-DvLegSetPlan judged it from the
    # bytes the child is pinned to by -ExpectSpecSha256); an entry without one reads 'unknown' (never exempt)
    foreach ($pe in $setPlan.plan) {
        $pePlanned = $(if ($null -ne $pe.PSObject.Properties['plannedLegType']) { $pe.PSObject.Properties['plannedLegType'].Value } else { $null })
        $plannedTypes[[string]$pe.seq] = $(if ($pePlanned -is [string] -and ($pePlanned -ceq 'export' -or $pePlanned -ceq 'playback')) { $pePlanned } else { 'unknown' })
    }
    foreach ($entry in $setPlan.plan) {
        $childArgs = @('-NoProfile', '-File', $PSCommandPath, '-Venue', $Venue, '-LegSpec', $entry.specPath, '-SourceCommit', $SourceCommit,
            '-BuildManifestSha256', $BuildManifestSha256, '-Backend', $entry.backend, '-ReceiptRoot', $ReceiptRoot, '-Actor', $Actor)
        # r7 (sol r6 INV-3): the child runs the bytes the PLANNER approved or nothing. The planned sha256 of the spec (Get-DvLegSetPlan) is passed as -ExpectSpecSha256, so a path whose bytes
        # changed between the plan and the child's read (a committed visual twin swapped in) is refused DVE_LEG_SPEC_CHANGED before anything is generated, submitted or receipted.
        $childArgs += @('-ExpectSpecSha256', [string]$entry.specSha256)
        if (-not [string]::IsNullOrWhiteSpace($SheetCopyDir)) { $childArgs += @('-SheetCopyDir', $SheetCopyDir) }
        if ($OfflineTestMode) { $childArgs += '-OfflineTestMode' }
        foreach ($seam in 'ConsentPath', 'VenueTablePath', 'RepoRoot', 'WorkDir', 'UmRunScript', 'GeneratorScript') {
            if ($PSBoundParameters.ContainsKey($seam)) { $childArgs += @("-$seam", [string](Get-Variable -Name $seam -ValueOnly)) }
        }
        # r7 (adversary r7 A2): a child that refuses (DVE_LEG_SPEC_CHANGED) exits non-zero BY DESIGN and its refusal is a row, so this walk must not inherit a caller's
        # $PSNativeCommandUseErrorActionPreference = $true (with the Stop preference above it would turn that exit into a terminating error and end the walk before the typed row and the summary)
        $PSNativeCommandUseErrorActionPreference = $false
        $childRaw = @(& $pwshExe @childArgs 2>&1)
        $childOut = @($childRaw | ForEach-Object { [string]$_ })
        # r10 (adversary r10 A3): a refusal is the child's own STDOUT record; a stderr line (an ErrorRecord here, e.g. from a generator) never classifies one
        $childStdout = @($childRaw | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] } | ForEach-Object { [string]$_ })
        $receiptPath = $null
        foreach ($childLine in $childStdout) { if ($childLine -match '^DVE_RECEIPT_PATH=(?<p>.+)$') { $receiptPath = $Matches['p'].Trim() } }
        # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A5 sibling): the sha256 of the receipt bytes the child wrote; the bytes read below must be those
        $childReceiptSha = ''
        foreach ($childLine in $childStdout) { if ($childLine -cmatch '^DVE_RECEIPT_SHA256=(?<s>[0-9A-Fa-f]{64})$') { $childReceiptSha = $Matches['s'] } }
        $legReceipt = $null
        if ($receiptPath -and (Test-Path -LiteralPath $receiptPath -PathType Leaf)) {
            # r6 (adversary-de8e3799.json A4): read the receipt bytes ONCE; the figures come from them and the host-load read is bound to their sha256
            try { $legReceiptBytes = [IO.File]::ReadAllBytes($receiptPath); $legReceiptSha = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($legReceiptBytes)); $legReceipt = [IO.StreamReader]::new([IO.MemoryStream]::new($legReceiptBytes), [Text.UTF8Encoding]::new($false), $true).ReadToEnd().TrimStart([char]0xFEFF) | ConvertFrom-Json } catch { $legReceipt = $null; $legReceiptSha = '' }
            # (a receipt that is not the bytes the child wrote binds no host load: the read below gets '' and is unknown)
            # adversary-b3d61554.json A5: bytes that are not the ones the child published are not this leg's receipt at all (as the baseline refuses them in Get-RowFigures): no figures and no
            # outcome are taken from them, so the row reads as a leg with no receipt, never the replacement's PASS and presented fps
            if (-not [string]::Equals($legReceiptSha, $childReceiptSha, [StringComparison]::OrdinalIgnoreCase)) { $legReceiptSha = ''; $legReceipt = $null }
        }
        # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r3 (sol r2 B1): the leg's host-load standing, from its own hash-bound smoke result (the reader the lease batch and the chain
        # use); a provisional or unknown leg is printed as REFERENCE_PROVISIONAL, its row carries hostLoadState / hostLoadProvisional, and it is never measured.
        if (-not (Get-Command -Name Get-VenueLegHostLoad -ErrorAction SilentlyContinue)) {
            Import-Module (Join-Path $here 'VenueChain.psm1') -Function Get-VenueLegHostLoad, Get-VenueReferenceHostLoadRefusal, Get-VenuePlannedLegType -DisableNameChecking
        }
        if (-not (Get-Command -Name Get-VenuePlannedLegType -ErrorAction SilentlyContinue)) {
            Import-Module (Join-Path $here 'VenueChain.psm1') -Function Get-VenueLegHostLoad, Get-VenueReferenceHostLoadRefusal, Get-VenuePlannedLegType -DisableNameChecking -Force
        }
        # r6 (sol r5 B2): the export exemption comes only from the PLANNED leg type (the planned spec), never from the receipt's shape. (entry.specSha256 is the
        # LF-normalised Get-DvLegSpecSha256, not a raw-byte hash, so it is not passed as the raw-byte bind; an unreadable spec reads 'unknown', never exempt.)
        $plannedLegType = $(if ($plannedTypes.ContainsKey([string]$entry.seq)) { [string]$plannedTypes[[string]$entry.seq] } else { 'unknown' })
        # (adversary-01a12498.json A2: bound to the receipt the row's figures come from, so a receipt swapped between the two reads reads 'unknown')
        $legHostLoad = $(if ($null -ne $legReceipt) {
            $boundSha = Get-DvProp (Get-DvProp $legReceipt 'evidence') 'resultJsonSha256'
            Get-VenueLegHostLoad -ReceiptPath $receiptPath -ExpectResultJsonSha256 $(if ($boundSha -is [string]) { $boundSha } elseif ($null -eq $boundSha) { '' } else { 'not-a-sha' }) -PlannedLegType $plannedLegType -ExpectReceiptSha256 $legReceiptSha
        } else { $null })
        $row = Get-DvMatrixRow -PlanEntry $entry -Receipt $legReceipt -HostLoad $legHostLoad
        if ($null -ne $legReceipt) {
            $hlRefusal = Get-VenueReferenceHostLoadRefusal -LegId $(if ($row.receiptId) { [string]$row.receiptId } else { [string]$entry.legId }) -Standing $legHostLoad
            if ($hlRefusal) { Write-Output $hlRefusal; if (-not $row.note) { $row.note = "$hlRefusal (not a measurement)" } }
        }
        # r7: a child that refused because its spec's bytes are no longer the planned ones wrote no receipt; say so on its own typed line and in its row (outcome SPEC_CHANGED: it did not RUN, so the
        # table's `ran` leaves it out), so it is never read as a leg that merely failed. Classified ONLY by the child's own whole-line stdout record naming THIS entry's planned hash (adversary r7 A1:
        # a path or message that merely quotes the token DVE_LEG_SPEC_CHANGED, e.g. a receipt-write failure under a receipt root of that name, is not it)
        $refusedRead = $null
        foreach ($childLine in $childStdout) { if ($childLine -cmatch '^DVE_LEG_SPEC_REFUSED planned_sha256=(?<p>[0-9a-f]{64}) read_sha256=(?<r>[0-9a-f]{64})$' -and $Matches['p'] -ceq [string]$entry.specSha256) { $refusedRead = $Matches['r'] } }
        if ($null -eq $legReceipt -and $null -ne $refusedRead) {
            Write-Output ('DVE_MATRIX_SPEC_CHANGED {0}/{1} repeat={2} cell={3} leg={4} planned_sha256={5} read_sha256={6} (the spec bytes changed after planning; the leg was refused and is no measurement)' -f $entry.seq, $total, $entry.repeat, $entry.cellId, $entry.legId, $entry.specSha256, $refusedRead)
            $row.outcome = 'SPEC_CHANGED'
            $row.note = 'DVE_LEG_SPEC_CHANGED: the spec bytes changed after planning; the leg was refused before anything ran'
        }
        # r10 (sol r9 item 1): the same shape for a planned spec the child could not read at launch (missing or unreadable): classified ONLY by the child's own whole-line record naming
        # THIS entry's planned hash; outcome SPEC_UNREADABLE is a prelaunch refusal, so the table's `ran` leaves it out (0/0, as SPEC_CHANGED), and it is never a NO_RECEIPT leg
        $unreadable = $false
        foreach ($childLine in $childStdout) { if ($childLine -cmatch '^DVE_LEG_SPEC_UNREADABLE planned_sha256=(?<p>[0-9a-f]{64})$' -and $Matches['p'] -ceq [string]$entry.specSha256) { $unreadable = $true } }
        if ($null -eq $legReceipt -and $null -eq $refusedRead -and $unreadable) {
            Write-Output ('DVE_MATRIX_SPEC_UNREADABLE {0}/{1} repeat={2} cell={3} leg={4} planned_sha256={5} (the planned spec could not be read at launch; the leg was refused and is no measurement)' -f $entry.seq, $total, $entry.repeat, $entry.cellId, $entry.legId, $entry.specSha256)
            $row.outcome = 'SPEC_UNREADABLE'
            $row.note = 'DVE_LEG_SPEC_UNREADABLE: the planned spec could not be read at launch; the leg was refused before anything ran'
        }
        $rows.Add($row)
        Write-Output ('DVE_MATRIX_LEG {0}/{1} repeat={2} cell={3} outcome={4} receipt={5}' -f $entry.seq, $total, $entry.repeat, $entry.cellId, $row.outcome, $(if ($receiptPath) { $receiptPath } else { 'none' }))
    }
    $summaryDir = Join-Path (Split-Path -Parent $ReceiptRoot) "legset-summaries\$($setPlan.legSet)-$Venue-$runStamp"
    New-Item -ItemType Directory -Force -Path $summaryDir | Out-Null
    $table = ConvertTo-DvMatrixTable -Rows $rows.ToArray() -Cells @($setPlan.cells)
    # r7 (sol r6 INV-2): the SAME predicate the table's `measured / ran` column uses (a PASS or FAIL row that carries a rate), so a visual twin's receipt is 0 measured here as in the table
    $measured = Get-DvMatrixMeasuredCount -Rows $rows.ToArray()
    $head = @("# Leg set $($setPlan.legSet) on $Venue", '',
        "card $($setPlan.card), clip $($setPlan.clipId), source $($SourceCommit.Substring(0, 12)), build manifest $($BuildManifestSha256.Substring(0, 12)), $Repeats repeat(s) of $(@($setPlan.cells).Count) cell(s) = $total leg(s), $measured measured.",
        'Rates are read from each leg''s hashed app run log (median over the repeats). Only a PASS or FAIL receipt is a measurement; every other outcome is no signal and shows no numbers. Production receipts are ADVISORY (docs/dual-venue-evidence.md).', '')
    $summaryPath = Join-Path $summaryDir 'summary.md'
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r3: every leg's hostLoad.state and provisional, and whether it counted, under the cell table
    $hostLoadTable = @('', 'Host load per leg (a provisional or unknown leg is recorded, never counted):', '') + @(ConvertTo-DvMatrixHostLoadTable -Rows $rows.ToArray())
    [IO.File]::WriteAllText($summaryPath, (($head + $table + $hostLoadTable) -join "`n") + "`n", [Text.UTF8Encoding]::new($false))
    $rowsJson = [ordered]@{ schema = 'mlv-app/dual-venue-legset-summary/v1'; legSet = $setPlan.legSet; venue = $Venue; sourceCommit = $SourceCommit; buildManifestSha256 = $BuildManifestSha256; repeats = $Repeats; rows = $rows.ToArray() }
    [IO.File]::WriteAllText((Join-Path $summaryDir 'summary.json'), ($rowsJson | ConvertTo-Json -Depth 6) + "`n", [Text.UTF8Encoding]::new($false))
    Write-Output $table
    Write-Output "DVE_MATRIX_SUMMARY=$summaryPath"
    Complete-VenueProcess -ExitCode 0   # a host-load read given up on (Get-VenueLegHostLoad's bounded read) is a live thread the host would wait for at exit
    exit 0
}

function Write-LegStep([string]$Name, [string]$Extra = '') {
    # VENUE-LEG-LAUNCH-IDLE-GAP-1: one `DVE_STEP name=<step> utc=<round-trip UTC>` line per finished step, so a leg's own output says where its hub time went (bench -4: two legs spent
    # over 300 s here and the agent ended their idle lease). Called at script scope only, never inside a function whose output is captured. It is a trace: no outcome reads it.
    Write-Output "DVE_STEP name=$Name utc=$([DateTime]::UtcNow.ToString('o'))$(if ($Extra) { " $Extra" })"
}
Write-LegStep 'start'

# --- where admission reads from: the COMMITTED tracked files (production) ---------------------------
$sources = Resolve-DvAdmissionSources -RepoRoot $RepoRoot -ConsentPath $ConsentPath -VenueTablePath $VenueTablePath -OfflineTestMode:$OfflineTestMode
Write-LegStep 'admission-sources'
$admissionRefusal = $null
$table = $null
if (-not $sources.ok) { $admissionRefusal = [string]$sources.reason }
else {
    try { $table = ConvertFrom-DvVenueTableText $sources.tableText } catch { $admissionRefusal = 'VENUE_TABLE_INVALID' }
}
$venueEntry = $null; $agentShare = ''; $agentRoot = ''
if ($null -ne $table) {
    $venueEntry = $table.venues.$Venue
    if ($null -eq $venueEntry) { throw "DVE_UNKNOWN_VENUE the venue table has no entry for '$Venue'" }
    $agentShare = [string]$venueEntry.agentShare
    $agentRoot = [string]$venueEntry.agentRoot
    if ($OfflineTestMode) {
        # Offline test mode can never reach a venue: every venue's share must be a LOCAL directory under the OS temp folder.
        $tempRoots = @([IO.Path]::GetTempPath(), $env:TEMP, $env:TMP) | Where-Object { $_ } | ForEach-Object { [IO.Path]::GetFullPath($_).TrimEnd('\') + '\' }
        foreach ($v in $table.venues.PSObject.Properties) {
            $share = [IO.Path]::GetFullPath([string]$v.Value.agentShare)
            if ($share.StartsWith('\\') -or @($tempRoots | Where-Object { $share.StartsWith($_, [StringComparison]::OrdinalIgnoreCase) }).Count -eq 0) {
                throw "DVE_OFFLINE_TEST_SHARE_NOT_LOCAL offline test mode needs every venue's agentShare under the OS temp folder (a UNC or real share is refused): '$($v.Name)'"
            }
        }
    }
}

# r10 (sol r9 item 1): a leg bound to a planned hash whose spec is missing or unreadable at launch (deleted, or a directory now sits at the path) is a typed refusal too: the anchored
# STDOUT record below names the planned hash, so a matrix parent shows it as SPEC_UNREADABLE (a prelaunch refusal that never ran), not a NO_RECEIPT leg counted in `ran`.
# Nothing has been generated or submitted yet. Without -ExpectSpecSha256 (a single leg) the read error is rethrown unchanged.
$specBytes = $null
try { $specBytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $LegSpec).Path) }
catch {
    if (-not $ExpectSpecSha256) { throw }
    Write-Output "DVE_LEG_SPEC_UNREADABLE planned_sha256=$ExpectSpecSha256"
    throw "DVE_LEG_SPEC_UNREADABLE the leg spec '$LegSpec' could not be read after planning ($($_.Exception.Message)); nothing is generated or submitted"
}
if ($ExpectSpecSha256) {
    # r19 (sol r18 B1): the bytes read above are the bytes this leg runs; they must be the ones the batch's budget preflight judged (raw sha256, no line-ending normalisation)
    $readSpecSha = ([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData($specBytes)) -replace '-', '').ToLowerInvariant()
    # r7 (adversary r7 A1): the typed STDOUT line a matrix parent classifies this refusal by (anchored, whole-line, both hashes): the throw text below can quote a path or other text, a line of its own cannot be spoofed by one
    if ($readSpecSha -cne $ExpectSpecSha256) { Write-Output "DVE_LEG_SPEC_REFUSED planned_sha256=$ExpectSpecSha256 read_sha256=$readSpecSha" }
    if ($readSpecSha -cne $ExpectSpecSha256) { throw "DVE_LEG_SPEC_CHANGED the leg spec '$LegSpec' read as sha256 $readSpecSha, not the $ExpectSpecSha256 the lease batch's export budget preflight judged; nothing is generated or submitted" }
}
# Line endings are normalised on BOTH sides of the committed-spec lookup (Get-DvLegSpecSha256): on this VM's default checkout (autocrlf=true) the working
# copy is CRLF and the committed blob is LF, and a raw-byte hash would refuse every committed spec as LEG_SPEC_NOT_COMMITTED (fable r1 B2).
$legSpecSha256 = Get-DvLegSpecSha256 $specBytes
Write-LegStep 'spec-read'
# (-NoEnumerate, r6 fable r5 key hardening / adversary r5 A4: a one-element array root is an array, never its inner object)
$spec = [Text.Encoding]::UTF8.GetString($specBytes) | ConvertFrom-Json -NoEnumerate
# CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r5 (sol r4 B1) / r6 (adversary r5 A1): the root, every control container this runner (and its module) reads
# members of, and look.pairedSeekFrames are checked by Get-DvLegSpecShapeRefusal -- the predicate the lease batch's preflight calls too -- and a spec it
# refuses is refused here, typed and naming the field, before anything is generated or submitted.
$shapeRefusal = Get-DvLegSpecShapeRefusal -Spec $spec
if ($null -ne $shapeRefusal) { throw "DVE_LEG_SPEC_INVALID $shapeRefusal" }
# (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 r2 adversary A7: the schema is ONE string; a collection on the left of -ne filters instead of comparing)
if ($spec.schema -isnot [string] -or $spec.schema -ne 'mlv-app/dual-venue-leg/v1') { throw "DVE_LEG_SPEC_INVALID schema is '$($spec.schema)', expected mlv-app/dual-venue-leg/v1" }
if ([string]::IsNullOrWhiteSpace($Backend)) { $Backend = [string]@($spec.backends)[0] }
if ($Backend -notin @($spec.backends)) { throw "DVE_LEG_SPEC_INVALID backend '$Backend' is not one of this leg's backends ($(@($spec.backends) -join ', '))" }
# (r9, adversary r8 cc8061a2 A1: Get-DvLegSpecShapeRefusal above refused every legType that is not one enum string, so this compares a string, case-sensitively)
$isLook = ($spec.legType -ceq 'look')
# EXPORT-VENUE-LEG-1: an export leg runs one headless CPU batch export on the venue (its shape was checked above: cpu, scale 1, an export block, no playback keys)
$isExport = ($spec.legType -ceq 'export')
if ($isExport -and $generatorDefaulted) { $GeneratorScript = Join-Path $here '..\bachelor\export-stage-job.ps1' }
# The settled-playback window the job passes to the smoke runner (generator -PlaySeconds). The generator's own default
# is 25; the owner's floor (20 s, 10 s for an HFR clip: HFR-10S-1) is enforced here, at its lowest, before anything is
# submitted, and at the clip's own value by the venue's runner and the app.
$playSeconds = 25
if ($null -ne $spec.PSObject.Properties['playSeconds']) { $playSeconds = [int]$spec.playSeconds }
$lookFlavor = $null
if ($isLook) { $lookFlavor = [string]$spec.look.lookFlavor; if ([string]::IsNullOrWhiteSpace($lookFlavor)) { $lookFlavor = 'classic' } }
# r3 (sol B2 tooling): look.pairedSeekFrames, the display_frames the paused stills must show (one per contact-sheet frame, in order). It needs
# look.pairedSeek true and distinct non-negative integers; anything else was refused above (Get-DvLegSpecShapeRefusal), before anything is generated or submitted.
$pairedSeekFramesRequested = $null
if ($isLook -and $null -ne $spec.look.PSObject.Properties['pairedSeekFrames']) { $pairedSeekFramesRequested = [long[]]@($spec.look.pairedSeekFrames) }
# PLAYBACK-VISUAL-INSPECTION-1: every SPEED leg keeps window captures unless its spec opts out (visualCapture false + a reason); a look leg never.
$visualRequest = Get-DvVisualCaptureRequest -Spec $spec

$role = $null
if ($null -ne $table) { $role = Get-DvVenueRole -Table $table -Card ([string]$spec.card) -Venue $Venue }
$methodRel = 'tools/profiling/dual-venue/Invoke-VenueLeg.ps1'
$methodBlob = (& git -C $RepoRoot hash-object (Join-Path $here 'Invoke-VenueLeg.ps1') 2>$null)
$receipt = New-DvReceipt -Card ([string]$spec.card) -LegId ([string]$spec.legId) -DeclaredVenue $Venue -Role $role -Actor $Actor `
    -Method $methodRel -MethodBlobId ([string]$methodBlob) -Backend $Backend -LookFlavor $lookFlavor
$receipt.subject.buildManifestSha256 = $BuildManifestSha256
$receipt.subject.legSpecSha256 = $legSpecSha256
$receipt.subject.clipId = [string]$spec.clipId
# DVE-SCALE2-LOOK-LEG-1 r2: EVERY receipt says the playback scale the leg asked for; the scale the app rendered at is UNKNOWN until a run log says (step 7).
$scale = Get-DvScaleEvidence -Spec $spec -Backend $Backend -LogText $null
$receipt.scale = $scale
# DUAL-VENUE-DISPLAY-MATRIX-1: EVERY receipt says the display mode the leg asked for (the spec's optional displayMode; none = full screen); the mode the app ran in is UNKNOWN until a run log says (step 7).
$display = Get-DvDisplayEvidence -Spec $spec -LogText $null
$receipt.display = $display
# EXPORT-VENUE-LEG-1: an export leg plays nothing, so its receipt carries no scale or display block; it carries the export block instead (filled in at step 7).
if ($isExport) {
    $receipt.scale = $null; $receipt.display = $null
    $receipt.export = [ordered]@{ format = [string]$spec.export.format; maxFrames = $spec.export.maxFrames; dualIsoExpected = $spec.export.dualIsoExpected
                                  receiptSha256 = [string]$spec.export.receiptSha256; files = $null; stages = $null; problems = @(); containmentAdvisory = @(); verdict = $null }
}
# PLAYBACK-VISUAL-INSPECTION-1: EVERY speed-leg receipt says whether captures were asked for; what they show is filled in once the job has published them (step 7).
if ($visualRequest.applies) {
    $receipt.visual = Read-DvVisualCaptures -Requested $visualRequest.requested -OptOutReason $visualRequest.optOutReason -ArtifactsDir '' -EvidenceDir '' -LegId ([string]$spec.legId)
    if ($visualRequest.requested) { $receipt.visual.reason = 'the leg ended before the job published any capture' }
}
# What the leg is admitted ON: the committed consent-file and venue-table blob ids (production) -- recorded even for a refusal.
$receipt.admission = [ordered]@{
    mode = $sources.mode
    consentBlobSha = $sources.consentBlobSha
    venueTableBlobSha = $sources.venueTableBlobSha
    headCommit = $sources.headCommit
    consentLastCommit = $sources.consentLastCommit
    ownerLineSha256 = $null
    ownerRecordedUtc = $null
    consentKind = $null
    consentSha256Prefix = $null
}

function Complete-Receipt([string]$Outcome, [string]$Detail) {
    $receipt.outcome = $Outcome
    $receipt.outcomeDetail = $Detail
    $receipt.subject.digest = Get-DvSubjectDigest -BuildManifestSha256 $BuildManifestSha256 -LegSpecSha256 $legSpecSha256 `
        -ClipId $spec.clipId -ClipContentSha256 $receipt.subject.clipContentSha256 -Backend $Backend -LookFlavor $lookFlavor
    try {
        $path = Write-DvReceipt -Receipt $receipt -ReceiptRoot $ReceiptRoot -RepoRoot $RepoRoot -OfflineTestMode:$OfflineTestMode -LegSpecBytes $specBytes
    } catch {
        $refusal = [string]$_.Exception.Message
        # DVE-LEG-TERMINALS-1 r2: a leg that ran never ends without a receipt. A PASS/FAIL the production validator refuses -- for ANY reason (a backend the counters
        # contradict, a proof that does not re-derive, ...) -- is written as a typed INVALID instead: the receipt already holds the leg's evidence, and the validator's
        # own reasons are named in outcomeDetail. Anything else the writer throws (an unwritable path, a repeat receipt id) still ends the run as DVE_RECEIPT_WRITE_FAILED.
        # CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r5 (sol r4 B4): the two failure classes are kept apart. A read of the hashed evidence that throws while
        # the writer validates (DVE_EVIDENCE_VALIDATION_IO) is written as a typed UNRESOLVED ('evidence-validation-io: <path> <reason>'); only the
        # destination itself failing (this second write, or a first write that threw for any other reason) ends the run as DVE_RECEIPT_WRITE_FAILED, exit 2.
        $invalidPrefix = 'DVE_RECEIPT_INVALID '
        $ioPrefix = 'DVE_EVIDENCE_VALIDATION_IO|'
        if ((Test-DvOrdinalIn $Outcome @('PASS', 'FAIL')) -and $refusal.StartsWith($invalidPrefix, [StringComparison]::Ordinal)) {
            $receipt.outcome = 'INVALID'
            $receipt.outcomeDetail = "INVALID: the job result was $Outcome ($Detail) but the receipt writer refuses it as a ${Outcome}: $($refusal.Substring($invalidPrefix.Length))"
            $Outcome = 'INVALID'
        } elseif ($refusal.StartsWith($ioPrefix, [StringComparison]::Ordinal)) {
            $parts = $refusal.Split('|', 3)
            $receipt.outcome = 'UNRESOLVED'
            $receipt.outcomeDetail = "evidence-validation-io: $($parts[1]) $($parts[2]) (the job result was ${Outcome}: $Detail)"
            $Outcome = 'UNRESOLVED'
        } else {
            Write-Output "DVE_RECEIPT_WRITE_FAILED $(ConvertTo-DvOneLineText $refusal)"
            if ($boundedExit) { Complete-VenueProcess -ExitCode 2 }
            exit 2
        }
        try {
            $path = Write-DvReceipt -Receipt $receipt -ReceiptRoot $ReceiptRoot -RepoRoot $RepoRoot -OfflineTestMode:$OfflineTestMode -LegSpecBytes $specBytes
        } catch {
            Write-Output "DVE_RECEIPT_WRITE_FAILED $(ConvertTo-DvOneLineText $_.Exception.Message)"
            if ($boundedExit) { Complete-VenueProcess -ExitCode 2 }
            exit 2
        }
    }
    Write-Output "DVE_OUTCOME=$Outcome"
    # (the writer relabels an advisory production PASS/FAIL in outcomeDetail and stamps receipt.verification: say so here too)
    # UNPACED-VISUAL-MIDPLAY-CAPTURE-1-R2-RESIDUE-1: outcomeDetail quotes outside text (the job's own display.venue, a um-run or exception message, the
    # visual reason ...), so the printed line goes through the one-line rule (ConvertTo-DvOneLineText): a line break, U+2028 or U+2029 in a detail can never
    # forge a DVE_OUTCOME / DVE_DETAIL / DVE_RECEIPT_PATH record for a chain or batch reader. The receipt keeps the detail as it is (JSON escapes it).
    Write-Output "DVE_DETAIL=$(ConvertTo-DvOneLineText $receipt.outcomeDetail)"
    if ($null -ne $receipt['verification']) { Write-Output "DVE_VERIFICATION=$($receipt['verification'].status)" }
    # EVERY-FRAME-PLAY-OLDEST-FIRST-UNPINNED-VENUE-LEG-1 r2 (sol r1 B1): the acceptance verdict a readout reports (Get-DvAcceptanceVerdict). DVE_OUTCOME stays the
    # raw outcome the chain records; an advisory (or any not-VERIFIED) PASS/FAIL is NOT_MEASURED here, its criteria failures only diagnostics.
    $acceptance = Get-DvAcceptanceVerdict -Receipt $receipt -VerificationStatus $(if ($null -ne $receipt['verification']) { [string]$receipt['verification'].status } else { '' })
    Write-Output "DVE_ACCEPTANCE=$($acceptance.verdict)"
    # PLAYBACK-VISUAL-INSPECTION-1: the visual verdict and the strip a reviewer opens.
    if ($null -ne $receipt['visual']) { Write-Output "DVE_VISUAL=$($receipt['visual'].verdict) STRIP=$(if ($receipt['visual'].stripCopyPath) { $receipt['visual'].stripCopyPath } elseif ($receipt['visual'].stripPath) { $receipt['visual'].stripPath } else { 'none' })" }
    Write-Output "DVE_RECEIPT_PATH=$path"
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A5): the sha256 of the receipt bytes this run wrote; the chain and the batch read the
    # leg's host load only from those bytes (Get-VenueLegHostLoad -ExpectReceiptSha256), so a receipt and result.json swapped in together read unknown.
    Write-Output "DVE_RECEIPT_SHA256=$(Get-DvLastWrittenReceiptSha256)"
    if ($boundedExit) { Complete-VenueProcess -ExitCode 0 }   # a lease receipt read given up on is a live thread this process would wait for at its exit
    exit 0
}

function Submit-VenueJob([string]$ScriptPath, [string]$JobId, [int]$TimeoutSec, [int]$QueueSec, [int]$ClaimedExtraSec) {
    # um-run.ps1 is the ONLY writer to a venue share (NA-7). Its three outcomes: a receipt object,
    # RETRACTED, or UNRESOLVED -- a thrown UNRESOLVED/RETRACTED is data here, never an error.
    # LEASE-NOT-AFTER-SINGLE-LEG-SUBMITTERS-1: the job's notAfterUtc is the end of this call's own wait (DualVenueRunner.psm1: no later reader needs the job
    # run), and the admission wait it assumes (um-run's default) is passed by name.
    # LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1: um-run starts its waits only once the job file is on the share, after the bound was computed here. Its
    # information stream (its host lines; collected here, still never shown) carries the 'submitted <id>' line it prints after the drop, so each submit also
    # returns the bound judged against that measured drop (notAfter; the caller prints it as DVE_NOT_AFTER). Records are collected as they arrive, so a
    # um-run that throws (UNRESOLVED / RETRACTED) after its drop still leaves the drop measured.
    # r2 (hub ruling on sol's r1 blocker): the bound is passed DROP-RELATIVE, -NotAfterBudgetSec (the waits plus the slack, Get-DvJobNotAfter's budgetSec).
    # r5 (Dot 180721e3 on r4) states what that guarantees: UmRunDrop.psm1 writes notAfterUtc = sampledUtc + budgetSec, sampledUtc being a clock read at most
    # 15 s before the job's rename into view (r3/r4), and um-run.ps1 ends its queue and admission waits by sampledUtc + queue + admission, absolute
    # deadlines, so however late the drop lands and however long its return takes after the job is visible, those waits end before notAfterUtc by at least
    # the slack. The one step this does not measure is um-run's poll: each deadline is checked once per -PollSeconds, after that poll's own share reads.
    # (The claimed wait starts once the job is launched, when notAfterUtc no longer applies.) The drop's own value comes back on um-run's 'job not-after:'
    # line and is what the witness judges. Only those two information records are kept (um-run also logs a line per poll for hours of admission wait).
    # r4 (Grok G1): the not-after arguments come from Get-DvUmRunNotAfterArgs, which fails closed (DVE_NOT_AFTER_BUDGET_MISSING, an ERROR outcome, nothing
    # submitted) where a null budgetSec would have bound to [int] 0 and dropped the bound silently.
    $records = [Collections.Generic.List[object]]::new()
    $notAfter = $null
    $submitted = try {
        $notAfter = Get-DvJobNotAfter -TimeoutSec $TimeoutSec -MaxQueueWaitSec $QueueSec -MaxClaimedWaitSec $ClaimedExtraSec
        $notAfterArgs = Get-DvUmRunNotAfterArgs -NotAfter $notAfter
        & $UmRunScript -ScriptPath $ScriptPath -JobId $JobId -AgentShare $agentShare -TimeoutSec $TimeoutSec `
            -MaxQueueWaitSec $QueueSec -MaxClaimedWaitSec $ClaimedExtraSec -MaxAdmissionWaitSec $notAfter.maxAdmissionWaitSec @notAfterArgs 6>&1 |
            ForEach-Object { if ($_ -isnot [System.Management.Automation.InformationRecord] -or [string]$_.MessageData -cmatch '^(submitted |job not-after: )') { $records.Add($_) } }
        $out = @($records | Where-Object { $_ -isnot [System.Management.Automation.InformationRecord] })
        $r = if ($out.Count -gt 0) { $out[-1] } else { $null }
        [pscustomobject]@{ umOutcome = 'RECEIPT'; result = $r; message = $null; notAfter = $null }
    } catch {
        $m = [string]$_.Exception.Message
        $kind = if ($m -match '^RETRACTED:') { 'RETRACTED' } elseif ($m -match '^UNRESOLVED:') { 'UNRESOLVED' } else { 'ERROR' }
        [pscustomobject]@{ umOutcome = $kind; result = $null; message = $m; notAfter = $null }
    }
    if ($null -ne $notAfter) {
        # The witness never decides the leg's outcome: a judge that throws is recorded as unknown (covered null) with its error, never as a leg ERROR.
        $submitted.notAfter = try {
            $recs = $records.ToArray()
            Test-DvNotAfterCoversDrop -NotAfter $notAfter -DropVisibleUtc (Get-DvUmRunDropVisibleUtc -Records $recs -JobId $JobId) `
                -DropNotAfter (Get-DvUmRunDropNotAfter -Records $recs -JobId $JobId) -JobId $JobId
        } catch {
            [pscustomobject]@{ jobId = $JobId; covered = $null; why = "DVE_NOT_AFTER_JUDGE_ERROR $([string]$_.Exception.Message)" }
        }
    }
    $submitted
}

function Write-NotAfterVerdict($Submitted) {
    # LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1: one DVE_NOT_AFTER=<json> line per submit (the drop's own notAfterUtc, the bound's anchor, the measured
    # drop, covered true / false / null = unmeasured). r2: the bound is drop-relative, so covered is true by construction; DVE_NOT_AFTER_DROP_LATE is
    # now a DEFECT signal (r6, Grok G7: the drop did not count the budget from the clock read it reports, which um-run counts its waits from): the agent may
    # then refuse the job (notAfterExpired) while this client still waits, and that is named here, before the outcome, never left for a reader to guess.
    $v = $Submitted.notAfter
    if ($null -eq $v) { return }
    Write-Output ('DVE_NOT_AFTER=' + ($v | ConvertTo-Json -Compress))
    if ($v.covered -eq $false) {
        Write-Output "DVE_NOT_AFTER_DROP_LATE job=$($v.jobId) dropDelaySec=$($v.dropDelaySec) toleranceSec=$($v.dropToleranceSec) shortBySec=$(-$v.marginSec) notAfterUtc=$($v.notAfterUtc)"
    }
}

function ConvertTo-ShareSidePath([string]$AgentSidePath) {
    # A path the job printed (under the venue's agent root) -> the same location through the share.
    if (-not $AgentSidePath.StartsWith($agentRoot, [StringComparison]::OrdinalIgnoreCase)) { return $null }
    $relative = $AgentSidePath.Substring($agentRoot.Length).TrimStart('\')
    $agentShare.TrimEnd('\') + '\' + $relative
}

function Stop-Leg([string]$Outcome, [string]$Detail) {
    # A terminal reached mid-flow. Thrown (not exited) so every terminal funnels through the one catch below and
    # Complete-Receipt writes the receipt.
    throw [System.Management.Automation.RuntimeException]::new("DVE_TERMINAL|$Outcome|$Detail")
}

function Invoke-DvCollect([string]$Step, [string]$Path, [scriptblock]$Action) {
    # CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r3 (sol B1): ONE evidence-collection step (copy, hash, list, read, write, mkdir) of step 7. A step
    # that throws -- a published file held with FileShare.None, a file that vanished or turned unreadable after its Test-Path -- is re-thrown
    # tagged with the step and the path, and step 7's one guard turns it into a typed UNRESOLVED receipt
    # ('collection-failed: <step> <path> <reason>'). A leg that ran never ends without a receipt. Returns what the action returns.
    try { & $Action }
    catch {
        $reason = ([string]$_.Exception.Message) -replace '\s+', ' '
        if ($reason.StartsWith('DVE_COLLECTION|')) { throw }
        throw [System.Management.Automation.RuntimeException]::new("DVE_COLLECTION|$Step|$Path|$reason")
    }
}

$workDirResolved = if ([string]::IsNullOrWhiteSpace($WorkDir)) { Join-Path ([IO.Path]::GetTempPath()) "dve-$runStamp-$([guid]::NewGuid().ToString('N').Substring(0,8))" } else { $WorkDir }
New-Item -ItemType Directory -Force -Path $workDirResolved | Out-Null
$jobStem = "dve-$($spec.legId)-$Venue-$Backend-$runStamp$(if ($LeaseBatch) { "-lb$LeaseBatch" })"

$terminal = $null
$run = $null
try {
    # --- 2. clip admission (P7 + the clip-length class) -- before anything is generated or submitted ---------
    function Stop-Refused([string]$Token) {
        # No P4 enum value names a refusal; DEVICE_UNAVAILABLE carries no signal and the typed reason is in
        # refusal / outcomeDetail. Path-free by construction: tokens only.
        $receipt.refusal = $Token
        Stop-Leg 'DEVICE_UNAVAILABLE' $Token
    }
    # The consent and the venue table must be the COMMITTED ones (production) before anything else is decided.
    if ($null -ne $admissionRefusal) { Stop-Refused $admissionRefusal }
    # HFR-10S-1: a leg names a clip id, never its fps, so it refuses only what NO clip could admit; the venue's runner
    # (the clip's header) and the app refuse a window under that clip's own floor (20 s, 10 s for an HFR clip).
    if ($playSeconds -lt (Get-DvMinPlaySeconds -LowestAnyClip)) { Stop-Refused 'PLAY_WINDOW_TOO_SHORT' }
    $admission = Get-DvClipAdmission -ClipId ([string]$spec.clipId) -Venue $Venue -Table $table -ConsentText ([string]$sources.consentText) -RepoRoot $RepoRoot
    if (-not $admission.admitted) { Stop-Refused ([string]$admission.reason) }
    $receipt.admission.ownerLineSha256 = $admission.ownerLineSha256
    $receipt.admission.ownerRecordedUtc = $admission.recordedUtc
    # VENUE-CLIP-CONSENT-BLANKET-1: which rule admitted the clip (clip = the owner's per-clip CLIP line; blanket = the owner's blanket sentence) and its sha256 prefix.
    $receipt.admission.consentKind = $admission.consentKind
    $receipt.admission.consentSha256Prefix = $admission.consentSha256Prefix
    Write-LegStep 'clip-admission'
    # In production the leg spec (its criteria decide PASS vs FAIL) must be a spec COMMITTED at the revision the consent was read from:
    # Test-DvReceiptValid finds it there by its sha256, so a spec the caller wrote could never validate and is refused up front.
    if (-not $OfflineTestMode) {
        $committedSpec = Find-DvCommittedLegSpec -RepoRoot $RepoRoot -Commit ([string]$sources.headCommit) -LegSpecSha256 $legSpecSha256 -SpecBytes $specBytes
        if (-not $committedSpec.ok) { Stop-Refused 'LEG_SPEC_NOT_COMMITTED' }
    }
    Write-LegStep 'committed-spec'
    # LOOK-ASSIST-FILM-FLAVOR-2 r2: a look leg's optional receipt (the GUI smoke applies it before playback). Its bytes are the blob COMMITTED at the admission
    # head (offline test mode: the repo's HEAD), never the working copy, and must hash to look.receiptSha256, which legSpecSha256 binds.
    # VENUE-LEG-AGXOFF-UNPACED-HEADROOM-REMEASURE-1: a capture-free pace leg (a speed leg forcing Look Assist) may name the same receipt in
    # generatorArgs.lookReceipt / lookReceiptSha256, read the same way. Named anywhere else (a look leg, or a speed leg not forcing Look Assist) it is refused, never ignored.
    $lookReceiptPath = $null
    $paceReceiptLook = $null
    if ($null -ne $spec.PSObject.Properties['generatorArgs'] -and ($spec.generatorArgs.PSObject.Properties['lookReceipt'] -or $spec.generatorArgs.PSObject.Properties['lookReceiptSha256'])) {
        if ($isLook -or -not ($spec.generatorArgs.PSObject.Properties['forceLookAssist'] -and [bool]$spec.generatorArgs.forceLookAssist)) { Stop-Refused 'LOOK_RECEIPT_UNBOUND' }
        $paceReceiptLook = [pscustomobject]@{ receipt = [string]$spec.generatorArgs.lookReceipt; receiptSha256 = [string]$spec.generatorArgs.lookReceiptSha256 }
    }
    if ($isLook -or $null -ne $paceReceiptLook) {
        $receiptCommit = if ($OfflineTestMode) { [string](& git -C $RepoRoot rev-parse --verify HEAD 2>$null) } else { [string]$sources.headCommit }
        $lookReceipt = Read-DvCommittedLookReceipt -RepoRoot $RepoRoot -Commit $receiptCommit.Trim() -Look $(if ($isLook) { $spec.look } else { $paceReceiptLook })
        if (-not $lookReceipt.ok) { Stop-Refused 'LOOK_RECEIPT_UNBOUND' }
        # (a pace leg that names the keys must name a receipt: empty or null values are refused, never read as "no receipt")
        if ($null -ne $paceReceiptLook -and -not $lookReceipt.present) { Stop-Refused 'LOOK_RECEIPT_UNBOUND' }
        if ($lookReceipt.present) {
            $lookReceiptPath = Join-Path $workDirResolved "$jobStem.look-receipt.marxml"
            [IO.File]::WriteAllBytes($lookReceiptPath, $lookReceipt.bytes)
        }
    }
    # EXPORT-VENUE-LEG-1: the export leg's batch receipt (-r), read the same way: COMMITTED at the admission head (offline: HEAD), bound by export.receiptSha256.
    $exportReceiptPath = $null
    if ($isExport) {
        $exportCommit = if ($OfflineTestMode) { [string](& git -C $RepoRoot rev-parse --verify HEAD 2>$null) } else { [string]$sources.headCommit }
        $exportReceipt = Read-DvCommittedLookReceipt -RepoRoot $RepoRoot -Commit $exportCommit.Trim() -Look ([pscustomobject]@{ receipt = [string]$spec.export.receipt; receiptSha256 = [string]$spec.export.receiptSha256 })
        if (-not ($exportReceipt.ok -and $exportReceipt.present)) { Stop-Refused 'LOOK_RECEIPT_UNBOUND' }
        $exportReceiptPath = Join-Path $workDirResolved "$jobStem.export-receipt.marxml"
        [IO.File]::WriteAllBytes($exportReceiptPath, $exportReceipt.bytes)
    }
    Write-LegStep 'look-receipt'

    # --- 3. generate the job (local, no I/O on the venue) ----------------------------------------------
    # The generator resolves the clip by ID (it refuses a path, a fixture under 20 s, an unknown or unconsented id).
    # Generating BEFORE the health probe means a resolver refusal submits nothing at all.
    $jobFile = Join-Path $workDirResolved "$jobStem.job.ps1"
    $gen = @{
        SourceCommit = $SourceCommit; BuildManifestSha256 = $BuildManifestSha256; ClipId = [string]$spec.clipId
        OutFile = $jobFile; RepoRoot = $RepoRoot; PlaySeconds = $playSeconds
        Venue = $Venue; Backend = $Backend; ScaleFactor = [int]$spec.scaleFactor
    }
    # -UsePersistedPlaybackSettings leaves the smoke runner's own scale check OFF unless the job is told what to expect. The CUDA texture route clamps the request before the
    # runner reads it, so the value is the scale this backend is accepted to render at (the request, unless the spec declares a clamp): the check is live where the route allows.
    $gen['ExpectedScaleRequest'] = [int]$scale.acceptedEffectiveScale
    # DUAL-VENUE-DISPLAY-MATRIX-1: a windowed leg makes the generator pass the app's --windowed. A full-screen leg passes nothing, so its job is the text it always was.
    if ($display.requestedMode -ceq 'windowed') { $gen['DisplayMode'] = 'windowed' }
    if ($OfflineTestMode -and -not [string]::IsNullOrWhiteSpace($VenueTablePath)) { $gen['VenueTablePath'] = $VenueTablePath }
    if ($null -ne $spec.PSObject.Properties['generatorArgs']) {
        if ($spec.generatorArgs.PSObject.Properties['telemetryArm']) { $gen['TelemetryArm'] = [string]$spec.generatorArgs.telemetryArm }
        if ($spec.generatorArgs.PSObject.Properties['cpuQuiescenceThresholdPercent']) { $gen['CpuQuiescenceThresholdPercent'] = [double]$spec.generatorArgs.cpuQuiescenceThresholdPercent }
        # CPU-DUALISO-REDUCED-ISO-NOTCH-1: the app's playback processing ('receipt' lets a cpu leg reach the CPU reduced dual-ISO recon).
        if ($spec.generatorArgs.PSObject.Properties['playbackProcessing']) { $gen['PlaybackProcessing'] = [string]$spec.generatorArgs.playbackProcessing }
        # CPU-DUALISO-PREVIEW-SCALE-VERIFY-1: the app's quality mode ('hq' runs the default mode, Phase 3 Disabled, on a cpu leg).
        if ($spec.generatorArgs.PSObject.Properties['qualityMode']) { $gen['QualityMode'] = [string]$spec.generatorArgs.qualityMode }
        # PLAYBACK-VSYNC-DEFAULT-1: the vsync A/B arm, any leg type (the app reads MLVAPP_SWAP_INTERVAL).
        if ($spec.generatorArgs.PSObject.Properties['swapInterval']) { $gen['SwapInterval'] = [int]$spec.generatorArgs.swapInterval }
        # HFR-NATIVE-60FPS-FULLRES-1: the conform arm, any leg type (the app reads MLVAPP_PLAYBACK_CONFORM).
        if ($spec.generatorArgs.PSObject.Properties['playbackConform']) { $gen['PlaybackConform'] = [string]$spec.generatorArgs.playbackConform }
        # PLAYBACK-LJ92-DECODE-THROUGHPUT-1: the raw-uint16 prefetch decoder count, for any leg (not only a forced-look pace leg).
        if ($spec.generatorArgs.PSObject.Properties['rawPrefetchDecoders']) { $gen['RawPrefetchDecoders'] = [int]$spec.generatorArgs.rawPrefetchDecoders }
        # BACHELOR-CORE-PARTITION-AB-1: the core-partition A/B (bench affinity, the MLV-owned E-core load, the telemetry helper), for any leg; the generator refuses a bad combination, typed.
        if ($spec.generatorArgs.PSObject.Properties['benchAffinityMask']) { $gen['BenchAffinityMask'] = [string]$spec.generatorArgs.benchAffinityMask }
        if ($spec.generatorArgs.PSObject.Properties['partitionLoadMask']) { $gen['PartitionLoadMask'] = [string]$spec.generatorArgs.partitionLoadMask }
        if ($spec.generatorArgs.PSObject.Properties['partitionLoadThreads']) { $gen['PartitionLoadThreads'] = [int]$spec.generatorArgs.partitionLoadThreads }
        if ($spec.generatorArgs.PSObject.Properties['corePartitionTelemetry'] -and [bool]$spec.generatorArgs.corePartitionTelemetry) { $gen['CorePartitionTelemetry'] = $true }
        if ($spec.generatorArgs.PSObject.Properties['corePartitionHelperMask']) { $gen['CorePartitionHelperMask'] = [string]$spec.generatorArgs.corePartitionHelperMask }
        # VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1: the app's playback worker-thread cap (the smoke runner's -Threads <n>), for any leg; judged below by the run's own worker count.
        if ($spec.generatorArgs.PSObject.Properties['playbackMaxThreads']) { $gen['PlaybackMaxThreads'] = [int]$spec.generatorArgs.playbackMaxThreads }
        # GPU-EVENT153-ROOTCAUSE-2: the CUDA per-launch timer and its line threshold, for any leg.
        if ($spec.generatorArgs.PSObject.Properties['cudaLaunchTimingMinMs']) { $gen['CudaLaunchTimingMinMs'] = [double]$spec.generatorArgs.cudaLaunchTimingMinMs }
        # GPU-DEVICE-LOSS-SELF-HEAL-1 r2: the injected device loss, the safe-start clear, the shared settings store and the pre-launches of the self-heal proof, for any leg.
        if ($spec.generatorArgs.PSObject.Properties['gpuFaultInject']) { $gen['GpuFaultInject'] = [string]$spec.generatorArgs.gpuFaultInject }
        if ($spec.generatorArgs.PSObject.Properties['gpuSafeStart']) { $gen['GpuSafeStart'] = [string]$spec.generatorArgs.gpuSafeStart }
        if ($spec.generatorArgs.PSObject.Properties['automationSettingsDir']) { $gen['AutomationSettingsDir'] = [string]$spec.generatorArgs.automationSettingsDir }
        if ($spec.generatorArgs.PSObject.Properties['gpuPreLaunches']) { $gen['GpuPreLaunches'] = [string[]]@($spec.generatorArgs.gpuPreLaunches) }
        # UPSTREAM-CPU-BASELINE-1: a no-look leg runs the app with Look Assist OFF (the fork's default is on); the generator refuses it with a forced look, typed.
        if ($spec.generatorArgs.PSObject.Properties['disableLookAssist'] -and [bool]$spec.generatorArgs.disableLookAssist) { $gen['DisableLookAssist'] = $true }
        # PLAYBACK-STARTUP-CATCHUP-BURST-1 r7: the app's opt-in per-present playback trace, for any leg.
        if ($spec.generatorArgs.PSObject.Properties['presentTrace'] -and [bool]$spec.generatorArgs.presentTrace) { $gen['PresentTrace'] = $true }
        # PLAYBACK-STARTUP-WAIT-PREWARM-1: the app's opt-in first-present identity capture, for any leg.
        if ($spec.generatorArgs.PSObject.Properties['firstPresentCapture'] -and [bool]$spec.generatorArgs.firstPresentCapture) { $gen['FirstPresentCapture'] = $true }
        # PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1 F-diag: the app's opt-in warm-reuse miss dump, for any leg.
        if ($spec.generatorArgs.PSObject.Properties['warmReuseMissDump'] -and [bool]$spec.generatorArgs.warmReuseMissDump) { $gen['WarmReuseMissDump'] = $true }
        # CUDA-HEADROOM-1: an unpaced throughput leg (no pace guard, drop-frame off), for any leg; judged below by the app's own pace_unpaced line.
        if ($spec.generatorArgs.PSObject.Properties['unpaced'] -and [bool]$spec.generatorArgs.unpaced) { $gen['Unpaced'] = $true }
        # VENUE-LEG-AGXOFF-UNPACED-HEADROOM-REMEASURE-1: the #680 prep pointwise fast path's kill switch, for any leg. Only a JSON true arms it (a string "false" is not true).
        if ($spec.generatorArgs.PSObject.Properties['disablePrepPointwiseFast'] -and $spec.generatorArgs.disablePrepPointwiseFast -is [bool] -and $spec.generatorArgs.disablePrepPointwiseFast) { $gen['DisablePrepPointwiseFast'] = $true }
        # PLAYBACK-PREP-CONFLATED-MOVE-FR1B-AB-1: the #397 prep-conflated-move switch (ON arm), for any leg; judged below by the app's own prep_conflated_move_active readback.
        if ($spec.generatorArgs.PSObject.Properties['prepConflatedMove'] -and $spec.generatorArgs.prepConflatedMove -is [bool] -and $spec.generatorArgs.prepConflatedMove) { $gen['PrepConflatedMove'] = $true }
        # HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 r7: the deferred-release kill switch (isolation arm), for any leg; judged below by the app's own
        # playback_smoke.recon_release deferred_enabled readback. Only a JSON true arms it.
        if ($spec.generatorArgs.PSObject.Properties['disableReconReleaseDeferred'] -and $spec.generatorArgs.disableReconReleaseDeferred -is [bool] -and $spec.generatorArgs.disableReconReleaseDeferred) { $gen['DisableReconReleaseDeferred'] = $true }
        # HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r1: the due wake's isolation arm (posted, as before r1), for any leg; judged below by the app's
        # own playback_due_wake delivery_kind readback. Only a JSON true arms it.
        if ($spec.generatorArgs.PSObject.Properties['dueWakeDeliveryPost'] -and $spec.generatorArgs.dueWakeDeliveryPost -is [bool] -and $spec.generatorArgs.dueWakeDeliveryPost) { $gen['DueWakeDeliveryPost'] = $true }
        # VENUE-LEG-FULLSCREEN-TOGGLE-DURING-PLAY-1 r1: the four mid-play window toggles of a windowed leg (the schema refuses it on a fullscreen leg); judged below
        # by the job's own windowToggles* summary scalars. Only a JSON true arms it.
        if ($spec.generatorArgs.PSObject.Properties['midPlayWindowToggles'] -and $spec.generatorArgs.midPlayWindowToggles -is [bool] -and $spec.generatorArgs.midPlayWindowToggles) { $gen['MidPlayWindowToggles'] = $true }
        # CPU-S1-FS-SPIKE-TEAM-PARTITION-1: the asymmetric OpenMP team partition (both or neither; the generator refuses one alone), for any leg; judged below by
        # the app's own playback_smoke.omp_teams readback.
        if ($spec.generatorArgs.PSObject.Properties['reconOmpThreads']) { $gen['ReconOmpThreads'] = [int]$spec.generatorArgs.reconOmpThreads }
        if ($spec.generatorArgs.PSObject.Properties['prepOmpThreads']) { $gen['PrepOmpThreads'] = [int]$spec.generatorArgs.prepOmpThreads }
        # CUDA-HEADROOM-UTIL-SAMPLER-1: the opt-in GPU/CPU utilisation sampler around the measured launch, for any leg (fail open: it never changes the verdict). Only a JSON true arms it.
        if ($spec.generatorArgs.PSObject.Properties['utilSample'] -and $spec.generatorArgs.utilSample -is [bool] -and $spec.generatorArgs.utilSample) { $gen['UtilSample'] = $true }
        # PLAYBACK-SCOPES-OPTION-1: the live scope the smoke forces on, and the app's playback scope throttle interval, for any leg.
        if ($spec.generatorArgs.PSObject.Properties['scope']) { $gen['Scope'] = [string]$spec.generatorArgs.scope }
        if ($spec.generatorArgs.PSObject.Properties['scopeIntervalMs']) { $gen['ScopeIntervalMs'] = [int]$spec.generatorArgs.scopeIntervalMs }
        # PLAYBACK-SCOPES-OPTION-1 r4: the app's playback scopes mode (a scope leg on a Hide-default build must pin it), for any leg.
        if ($spec.generatorArgs.PSObject.Properties['scopesDuringPlayback']) { $gen['ScopesDuringPlayback'] = [string]$spec.generatorArgs.scopesDuringPlayback }
        # PLAYBACK-BACHELOR-PRESENT-JITTER-1: a SPEED leg may force Look Assist (a capture-free pace leg: no contact-sheet grab in the timed Play).
        if (-not $isLook -and $spec.generatorArgs.PSObject.Properties['forceLookAssist'] -and [bool]$spec.generatorArgs.forceLookAssist) {
            $gen['ForceLookAssist'] = $true; $gen['LookPaceLeg'] = $true
            if ($spec.generatorArgs.PSObject.Properties['lookFlavor']) { $gen['LookFlavor'] = [string]$spec.generatorArgs.lookFlavor }
            if ($spec.generatorArgs.PSObject.Properties['playbackRenderLookaheadFrames']) { $gen['PlaybackRenderLookaheadFrames'] = [int]$spec.generatorArgs.playbackRenderLookaheadFrames }
            # VENUE-LEG-AGXOFF-UNPACED-HEADROOM-REMEASURE-1: the pace leg's committed look receipt (read and bound above).
            if ($null -ne $lookReceiptPath) { $gen['LookReceiptPath'] = $lookReceiptPath }
        }
    }
    # PLAYBACK-VISUAL-INSPECTION-1: the post-measurement window capture, for every speed leg that does not opt out.
    if ($visualRequest.requested) { $gen['VisualCapture'] = $true }
    if ($isLook) {
        $gen['ContactSheet'] = $true; $gen['ContactSheetFrames'] = [int]$spec.look.contactSheetFrames
        # CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1: the same frames captured paused after the Play (seek), beside the in-pass ones.
        if ($spec.look.PSObject.Properties['pairedSeek'] -and $spec.look.pairedSeek -is [bool] -and $spec.look.pairedSeek) { $gen['ContactSheetPairedSeek'] = $true }
        # r14 (SAMEFRAME r1 INCONCLUSIVE, sol r13 B3): the committed look.pairedSeekFrames reach the app as the generator's -ContactSheetSeekFrames (the app's
        # --contact-sheet-seek-frames, #735), so every arm pauses on the SAME frames instead of on its own in-pass ones. The list exists only on a pairedSeek
        # leg and is already strictly ascending, 0..999999999 and contactSheetFrames long (Get-DvLegSpecShapeRefusal), so the generator's refusal never trips.
        if ($null -ne $pairedSeekFramesRequested -and $gen.ContainsKey('ContactSheetPairedSeek')) { $gen['ContactSheetSeekFrames'] = [int[]]@($pairedSeekFramesRequested) }
        $gen['ForceLookAssist'] = $true; $gen['LookFlavor'] = $lookFlavor
        if ($null -ne $lookReceiptPath) { $gen['LookReceiptPath'] = $lookReceiptPath }
    }
    # EXPORT-VENUE-LEG-1: an export job takes its own arguments only (no scale, display, look or playback switch; generatorArgs carries only the quiescence threshold)
    if ($isExport) {
        $gen = @{
            SourceCommit = $SourceCommit; BuildManifestSha256 = $BuildManifestSha256; ClipId = [string]$spec.clipId; OutFile = $jobFile; RepoRoot = $RepoRoot
            Venue = $Venue; Backend = $Backend; PlaySeconds = $playSeconds; Format = [string]$spec.export.format; MaxFrames = [int]$spec.export.maxFrames
            ReceiptPath = $exportReceiptPath; DualIsoExpected = [bool]$spec.export.dualIsoExpected
            # r20 (adversary pass 24 A2): the generator checks the bytes it reads from ReceiptPath against the committed hash, so a file replaced after line 498 wrote it is refused
            ExpectReceiptSha256 = [string]$spec.export.receiptSha256
        }
        if ($OfflineTestMode -and -not [string]::IsNullOrWhiteSpace($VenueTablePath)) { $gen['VenueTablePath'] = $VenueTablePath }
        $exportGenArgs = Get-DvProp $spec 'generatorArgs'
        if ($null -ne (Get-DvProp $exportGenArgs 'cpuQuiescenceThresholdPercent')) { $gen['CpuQuiescenceThresholdPercent'] = [double]$exportGenArgs.cpuQuiescenceThresholdPercent }
    }
    # VENUE-LEG-LAUNCH-IDLE-GAP-1: the job prepared before this lease, when a bundle was given and everything it was generated from is what this run just read for itself. The checks
    # below and every check under the lease are the same for both.
    $prepared = $null
    $bindArgs = @{ RepoRoot = $RepoRoot; RunnerScript = $PSCommandPath; GeneratorScript = $GeneratorScript; PlaybackGenerator = (Join-Path $here '..\bachelor\playback-attr-3-cuda-job.ps1'); Sources = $sources; SpecBytes = $specBytes; Venue = $Venue; Backend = $Backend
        SourceCommit = $SourceCommit; BuildManifestSha256 = $BuildManifestSha256; GeneratorArgs = $gen }
    if ($PrepareOnly) { $boundBefore = Get-DvPreparedLegBinding @bindArgs }
    if (-not [string]::IsNullOrWhiteSpace($PreparedBundle)) {
        $prepared = $(try { Read-DvPreparedLegBundle -BundlePath $PreparedBundle -BundleSha256 $PreparedBundleSha256 -Binding (Get-DvPreparedLegBinding @bindArgs) } catch { [pscustomobject]@{ ok = $false; reason = 'binding.unreadable' } })
        if ($prepared.ok) {
            [IO.File]::WriteAllBytes($jobFile, $prepared.jobBytes)   # the bytes that were checked, never a second read of the prepared file
            Write-Output 'DVE_PREPARED_USED'
        } else {
            Write-Output "DVE_PREPARED_REJECTED reason=$($prepared.reason)"
            $prepared = $null
        }
    }
    try {
        if ($null -ne $prepared) { $genOut = @($prepared.generated) } else { $genOut = @(& $GeneratorScript @gen) }
    } catch {
        # A typed generator refusal (owner id unknown / not consented / clip too short / bad argument) is a refusal
        # receipt, recorded as its TOKEN only (a message may echo a value). Anything untyped is a runner error.
        $first = ([string]$_.Exception.Message -split '\s+')[0]
        # ATTRCUDA_TIMEBUDGET_EXCEEDS_SMOKE_CEILING (CPU-LEG-SMOKE-CEILING-1): an input too large for a bounded leg at the measured read rate is a typed refusal, not a runner error.
        # BACHELOR-CORE-PARTITION-AB-1: the generator's CORE_PARTITION_* mask / combination refusals are typed too (dot B3).
        if ($first -match '^((PLAYBACK_ATTR3|DUAL_VENUE|CORE_PARTITION)_[A-Z0-9_]+|ATTRCUDA_TIMEBUDGET_EXCEEDS_SMOKE_CEILING)$') { Stop-Refused "GENERATOR_REFUSED_$first" }
        throw
    }
    $generated = $genOut[-1]
    if ($null -ne $generated.PSObject.Properties['fixtureRehearsal'] -and [bool]$generated.fixtureRehearsal) { Stop-Refused 'FIXTURE_REFUSED_GENERATED_AS_REHEARSAL' }
    $contentSha = [string]$generated.clipContentSha256
    if ($contentSha -cnotmatch '^[0-9a-f]{64}$') { Stop-Refused 'CLIP_CONTENT_UNBOUND' }
    $receipt.subject.clipContentSha256 = $contentSha
    Write-LegStep 'generated' "source=$(if ($null -ne $prepared) { 'prepared' } else { 'fresh' })"
    if ($PrepareOnly) {
        # the inputs are read again: one that changed while the generator ran leaves a job nobody can say the inputs of, so no bundle is written
        if ((ConvertTo-DvCanonicalJson $boundBefore) -cne (ConvertTo-DvCanonicalJson (Get-DvPreparedLegBinding @bindArgs))) { throw 'DVE_PREPARE_INPUT_CHANGED an input of the generation changed while it ran' }
        $bundle = New-DvPreparedLegBundle -BundlePath (Join-Path $workDirResolved "$jobStem.prepared.json") -JobPath $jobFile -Generated $generated -Binding $boundBefore
        Write-Output "DVE_PREPARED sha256=$($bundle.sha256) path=$($bundle.path)"
        exit 0
    }

    # --- 4. health probe (P5), bounded -------------------------------------------------------------
    $probeJob = Join-Path $workDirResolved "$jobStem-health.job.ps1"
    [IO.File]::WriteAllText($probeJob, (New-DvHealthProbeJobText -AgentRoot $agentRoot), [Text.UTF8Encoding]::new($false))
    # VENUE-LEG-PRINT-DVE-JOB-ID-1: the id this call submits under goes to stdout BEFORE the submit, so a chain that kills this client mid-wait still holds the remote job's identity
    # (Get-VenueRemoteJobIds in VenueChain.psm1 reads `DVE_JOB_ID=<id>` lines). um-run's own output stays suppressed (Submit-VenueJob collects its information stream, never shows it).
    $probeJobId = "$jobStem-health"
    Write-LegStep 'health-submit'   # (a submit's stamp is the moment before its id is printed; the id line stays the statement right before the submit)
    Write-Output "DVE_JOB_ID=$probeJobId"
    $probeRun = Submit-VenueJob -ScriptPath $probeJob -JobId $probeJobId -TimeoutSec 120 -QueueSec 120 -ClaimedExtraSec 60
    Write-LegStep 'health-returned'
    Write-NotAfterVerdict $probeRun
    $receipt.evidence.umRunOutcome = $probeRun.umOutcome
    # VENUE-LEG-DISPLAY-PATH-RECEIPT-NARROW-2 r3 (adversary pass A2): the ONE display-path block, copied by its one writer from the probe's own DVE_PROBE line
    # (read with System.Text.Json; no new venue read, no clock, no wait), BEFORE every refusal below -- the probe that ConvertFrom-DvProbeStdout cannot
    # parse (an empty member name, say) still carries a sample the writer reads, so the VENUE_UNHEALTHY receipt keeps it. A probe the writer cannot copy as
    # reported writes no block, so the receipt reads NO_SIGNAL (Read-DvReceiptDisplayPath, the one reader).
    if ($probeRun.umOutcome -eq 'RECEIPT' -and $null -ne $probeRun.result) {
        $displayPathBlock = New-DvDisplayPathBlock -ProbeStdout ([string]$probeRun.result.stdout)
        if ($null -ne $displayPathBlock) { $receipt.venue['displayPath'] = $displayPathBlock }
    }
    $probe = $null
    if ($probeRun.umOutcome -eq 'RECEIPT' -and $null -ne $probeRun.result) { $probe = ConvertFrom-DvProbeStdout ([string]$probeRun.result.stdout) }
    if ($null -eq $probe) {
        $receipt.health.outcome = 'UNHEALTHY'
        $why = if ($probeRun.umOutcome -ne 'RECEIPT') { "health probe ended $($probeRun.umOutcome): $($probeRun.message)" } else { 'health probe returned no DVE_PROBE line' }
        Stop-Leg 'VENUE_UNHEALTHY' $why
    }
    $receipt.health.pwshColdStartMs = $probe.pwshColdStartMs
    $receipt.health.smallHashMs = $probe.smallHashMs
    $receipt.health.freeDiskGiB = $probe.freeDiskGiB
    $receipt.health.commitUsedGiB = $probe.commitUsedGiB
    $receipt.health.commitLimitGiB = $probe.commitLimitGiB
    # VENUE-SESSION-LOCKED-REFUSAL-1: recorded as the probe said it ($null when the probe did not say: unknown).
    $receipt.health.sessionLocked = $(if ($null -ne $probe.PSObject.Properties['sessionLocked']) { $probe.sessionLocked } else { $null })
    $receipt.venue.hostName = [string]$probe.hostName
    $receipt.venue.gpuNames = @($probe.gpuNames)
    $receipt.venue.driverVersion = $probe.driverVersion
    $receipt.venue.displayDevice = $probe.displayDevice
    $receipt.venue.instrumentDigests.presentmon = $probe.presentmonSha256
    # (the display-path block was attached right after the probe returned, above: r3 adversary pass A2)

    # P6: one source of truth for which venue a host is.
    Import-Module (Join-Path $here '..\bachelor\AttrCudaArtifacts.psm1') -Force
    $detected = Get-AttrCudaMeasurementVenue -ComputerName ([string]$probe.hostName)
    $receipt.venue.detected = $detected
    if ($detected -ne $Venue -or [string]$probe.hostName -ine [string]$venueEntry.expectedHost) {
        $receipt.health.outcome = 'HOST_MISMATCH'
        Stop-Leg 'VENUE_HOST_MISMATCH' "declared '$Venue' (expected host '$($venueEntry.expectedHost)') but the host is '$($probe.hostName)' and Get-AttrCudaMeasurementVenue says '$detected'"
    }
    $verdict = Get-DvHealthVerdict -Probe $probe -Thresholds $venueEntry.health
    if (-not $verdict.healthy) {
        $receipt.health.outcome = 'UNHEALTHY'
        # VENUE-SESSION-LOCKED-REFUSAL-1: a locked (or unknown) console is owner-only; the detail is exactly SESSION_LOCKED so a chain
        # can key on it. The measurements stay in receipt.health.
        if ($verdict.detail -ceq 'SESSION_LOCKED') { Stop-Leg 'VENUE_UNHEALTHY' 'SESSION_LOCKED' }
        Stop-Leg 'VENUE_UNHEALTHY' ('leg not submitted: ' + ($verdict.reasons -join '; '))
    }
    $receipt.health.outcome = 'HEALTHY'
    if ($HealthOnly) {
        Stop-Leg 'UNRESOLVED' 'HEALTH_ONLY_NO_LEG_RUN: the venue is healthy and the host check passed; no leg was submitted, so nothing was measured'
    }

    # --- 5. the staged build / runner closure must be exactly the ones named -------------------------
    # (The clip itself is resolved and verified by the job at the venue, by id: the runner never stages, opens or names it.)
    $short = $SourceCommit.Substring(0, 12)
    $cacheShare = $agentShare.TrimEnd('\') + '\cache'
    $buildJson = "$cacheShare\playback-attr-3-cuda-$short-build.json"
    if (-not (Test-Path -LiteralPath $buildJson -PathType Leaf)) { Stop-Leg 'DEVICE_UNAVAILABLE' "BUILD_NOT_STAGED: no build manifest for $short on this venue" }
    if ((Get-DvSha256OfFile $buildJson) -ne $BuildManifestSha256) { Stop-Leg 'DEVICE_UNAVAILABLE' "BUILD_NOT_STAGED: the staged build manifest for $short is not sha256 $BuildManifestSha256 (a different build is never substituted)" }
    # (EXPORT-VENUE-LEG-1: an export job runs MLVApp.exe --batch from the staged package and no smoke runner, so it needs no runner closure)
    if (-not $isExport) {
        $runnerDir = "$cacheShare\$($generated.smokeRunnerClosureDirName)"
        if (-not (Test-Path -LiteralPath $runnerDir -PathType Container)) { Stop-Leg 'DEVICE_UNAVAILABLE' "SMOKE_RUNNER_NOT_STAGED: $($generated.smokeRunnerClosureDirName) is not in this venue's cache" }
    }
    Write-LegStep 'staged-checks'

    # --- 5b. is the batch's lease still there? (VENUE-LEG-LAUNCH-IDLE-GAP-1) ---------------------------
    # The agent releases a parked batch lease after its idle bound with no job, and writes its receipt line for that lease on the release, before it runs its next job. The health job
    # above has returned, so a lease that ended before it is already named there. A leg job sent now would run off the lease (about 15 min of the venue) and could never count, so the
    # leg stops here, submits nothing and says so on one line the batch keys on (Invoke-VenueLeaseBatch.ps1 keeps the leg pending). Read last before the submit, bounded. An absent or
    # unreadable receipt decides nothing: the leg goes on, and the batch's own check after it still says whether it counts. The leg never asks for another lease and never holds one open.
    if ($LeaseBatch -and $LeaseBatchLeaseId) {
        $leaseEnd = $null
        try {
            Import-Module (Join-Path $here 'VenueChain.psm1') -Function Read-VenueLeaseBatchReceipt, Complete-VenueProcess -DisableNameChecking
            $boundedExit = $true
            $leaseEnd = Read-VenueLeaseBatchReceipt -AgentShare $agentShare -Token $LeaseBatch -LeaseId $LeaseBatchLeaseId -TimeoutSec 10
        } catch { $leaseEnd = $null }
        if ($null -ne $leaseEnd -and $leaseEnd.state -ceq 'FOUND') {
            $goneReason = $(if ($leaseEnd.record.endReason -is [string] -and $leaseEnd.record.endReason -cmatch '^[A-Za-z0-9._-]{1,64}\z') { [string]$leaseEnd.record.endReason } else { 'unnamed' })
            Write-Output "DVE_LEASE_BATCH_GONE token=$LeaseBatch endReason=$goneReason"
            Stop-Leg 'DEVICE_UNAVAILABLE' "LEASE_BATCH_GONE_BEFORE_LEG: the agent had already ended lease $LeaseBatchLeaseId of batch $LeaseBatch (endReason=$goneReason), so the leg job was not submitted and nothing was measured"
        }
    }

    # --- 6. submit (the venue's settings are isolated by the app; the receipt proves it from the run log) -----
    $timeoutSec = [int]$generated.recommendedJobTimeoutSec + 120
    Write-LegStep 'leg-submit'
    Write-Output "DVE_JOB_ID=$jobStem"   # VENUE-LEG-PRINT-DVE-JOB-ID-1: before the submit, same id (see the health probe above)
    $run = Submit-VenueJob -ScriptPath $jobFile -JobId $jobStem -TimeoutSec $timeoutSec -QueueSec ([int]$spec.timeouts.queueWaitSec) -ClaimedExtraSec ([int]$spec.timeouts.extraClaimedWaitSec)
    Write-NotAfterVerdict $run
    $receipt.evidence.umRunOutcome = $run.umOutcome
} catch {
    $message = [string]$_.Exception.Message
    if ($message.StartsWith('DVE_TERMINAL|')) {
        $parts = $message.Split('|', 3)
        $terminal = [pscustomobject]@{ outcome = $parts[1]; detail = $parts[2] }
    } else {
        # Never a silent failure and never a verdict: the runner broke, so this leg says UNRESOLVED.
        $terminal = [pscustomobject]@{ outcome = 'UNRESOLVED'; detail = "RUNNER_ERROR: $message" }
    }
}
if ($null -ne $terminal -and $PrepareOnly) { throw "$($terminal.outcome) $($terminal.detail)" }   # the trap above prints it: a preparation writes no receipt (the leg itself will)
if ($null -ne $terminal) { Complete-Receipt $terminal.outcome $terminal.detail }

# --- 7. read the evidence and write the receipt ---------------------------------------------------------
if ($run.umOutcome -in @('RETRACTED', 'UNRESOLVED')) {
    Complete-Receipt $run.umOutcome $run.message
}
if ($run.umOutcome -ne 'RECEIPT') { Complete-Receipt 'UNRESOLVED' "um-run ended in an unexpected error: $($run.message)" }

# r3 (sol B1): step 7 runs inside ONE guard (it closes just before the final Complete-Receipt below). A collection step that throws ends the leg
# UNRESOLVED with 'collection-failed: <step> <path> <reason>' (Invoke-DvCollect tags it); anything else that throws here is a RUNNER_ERROR. Either
# way Complete-Receipt runs: the leg ran, so it ends in a typed receipt.
try {
$stdout = [string]$run.result.stdout
$exitCode = [int]$run.result.exitCode
$token = Get-DvResultToken $stdout

$artifactsShare = $null
if ($stdout -match 'ARTIFACTS=(?<p>\S+)') { $artifactsShare = ConvertTo-ShareSidePath $Matches['p'] }
$summary = $null; $manifest = $null
$resultJson = $null; $runLogText = $null; $runLogSha = $null; $runLogStrictUtf8 = $false
$evidenceDir = Join-Path $evidenceBase $receipt.receiptId
# --- EXPORT-VENUE-LEG-1: an export leg is decided HERE, before any playback evidence gate. The job published only summary.json, batch.log, the stage profile
# (export-profile.json) or stage-timing log, and output-manifest.json (the exported footage stayed on the venue and was deleted there). Each is copied into
# <evidence>\export, hashed there into receipt.export.files, and read back by Get-DvExportEvidence; the outcome is Get-DvExportOutcome's, the same rule
# Test-DvReceiptValid re-derives. A captured run whose identity, evidence or dual-ISO class does not bind is INVALID, never PASS or FAIL.
if ($isExport) {
    $exportFiles = [ordered]@{}; $exportTexts = @{}; $collected = $false
    if ($artifactsShare -and (Test-Path -LiteralPath $artifactsShare -PathType Container)) {
        $exportDir = Join-Path $evidenceDir 'export'
        Invoke-DvCollect 'mkdir' $exportDir { New-Item -ItemType Directory -Force -Path $exportDir | Out-Null }
        foreach ($name in 'summary.json', 'batch.log', 'export-profile.json', 'stage-timing.log', 'output-manifest.json') {
            $src = Join-Path $artifactsShare $name
            if (-not (Test-Path -LiteralPath $src -PathType Leaf)) { continue }
            $dst = Join-Path $exportDir $name
            Invoke-DvCollect 'copy' $src { Copy-Item -LiteralPath $src -Destination $dst }
            $exportBytes = [byte[]](Invoke-DvCollect 'read' $dst { , [IO.File]::ReadAllBytes($dst) })
            $exportFiles[$name] = Get-DvSha256OfBytes $exportBytes
            $exportTexts[$name] = [Text.UTF8Encoding]::new($false).GetString($exportBytes).TrimStart([char]0xFEFF)
        }
        $umRunLocal = Join-Path $evidenceDir 'um-run.json'
        $umRunBytes = [Text.UTF8Encoding]::new($false).GetBytes(([ordered]@{ schema = 'mlv-app/dual-venue-um-run/v1'; exitCode = $exitCode; resultToken = $token } | ConvertTo-Json -Compress) + "`n")
        Invoke-DvCollect 'write' $umRunLocal { [IO.File]::WriteAllBytes($umRunLocal, $umRunBytes) }
        $receipt.evidence.umRunJsonSha256 = Get-DvSha256OfBytes $umRunBytes
        $receipt.evidence.localEvidenceDir = $evidenceDir
        if ($exportFiles.Contains('summary.json')) { $receipt.evidence.summaryJsonSha256 = $exportFiles['summary.json'] }
        $collected = $true
    }
    $receipt.export.files = $exportFiles
    $exportSummary = $null
    if ($exportTexts.ContainsKey('summary.json')) { try { $exportSummary = $exportTexts['summary.json'] | ConvertFrom-Json -ErrorAction Stop } catch { $exportSummary = $null } }
    $exportEvidence = Get-DvExportEvidence -Format ([string]$spec.export.format) -MaxFrames ([int]$spec.export.maxFrames) -DualIsoExpected ([bool]$spec.export.dualIsoExpected) `
        -ExpectedBuildId $SourceCommit -ProfileText ([string]$exportTexts['export-profile.json']) -StageLogText ([string]$exportTexts['stage-timing.log']) `
        -BatchLogText ([string]$exportTexts['batch.log']) -OutputManifestText ([string]$exportTexts['output-manifest.json'])
    $receipt.metrics = $exportEvidence.metrics
    $receipt.export.stages = $exportEvidence.stages
    $receipt.export.problems = @($exportEvidence.problems)
    # (r18's advisory channel, always empty since EXPORT-CDNG-STAGE-CONTAINMENT-1 r1: the CDNG disjoint-stage containment findings are problems again, above)
    $receipt.export.containmentAdvisory = @($exportEvidence.containmentAdvisory)
    # the run IS the leg the receipt names: the hashed summary.json's own identity (the validator checks the same fields)
    $identityProblems = @()
    if (-not $collected) { $identityProblems += 'EVIDENCE_ABSENT: the job published no artifacts directory' }
    elseif ($null -eq $exportSummary) { $identityProblems += 'EVIDENCE_ABSENT: the job published no readable summary.json' }
    else {
        foreach ($pair in @(@('schema', 'export-stage-job.v1'), @('legType', 'export'), @('format', [string]$spec.export.format), @('clipId', [string]$spec.clipId), @('backend', 'cpu'),
                            @('declaredVenue', $Venue), @('venue', $Venue), @('buildManifestSha256', $BuildManifestSha256), @('sourceCommit', $SourceCommit), @('receiptSha256', [string]$spec.export.receiptSha256), @('result', [string]$token))) {
            if ([string](Get-DvProp $exportSummary $pair[0]) -cne $pair[1]) { $identityProblems += "EXPORT_SUMMARY_MISMATCH: summary.json $($pair[0]) is not the leg's" }
        }
        if ([string](Get-DvProp $exportSummary 'maxFrames') -cne [string]$spec.export.maxFrames) { $identityProblems += 'EXPORT_SUMMARY_MISMATCH: summary.json maxFrames is not the leg''s' }
    }
    $exportCriteria = Get-DvProp (Get-DvProp (Get-DvProp $spec 'criteria') ([string]$role)) 'cpu'
    $exportOutcome = Get-DvExportOutcome -ResultToken $token -ExitCode $exitCode -Evidence $exportEvidence -Criteria $exportCriteria
    $exportFinal = $exportOutcome.outcome; $exportDetail = [string]$exportOutcome.detail
    if ((Test-DvOrdinalIn $exportFinal @('PASS', 'FAIL')) -and $identityProblems.Count -gt 0) { $exportFinal = 'INVALID'; $exportDetail = "the job result derives $($exportOutcome.outcome) but the run does not bind: $($identityProblems -join '; ')" }
    $receipt.export.verdict = $exportFinal
    Write-Output ("DVE_EXPORT format={0} framesExported={1} exportFps={2} largestStage={3} problems={4}" -f $spec.export.format, $exportEvidence.metrics.framesExported, $exportEvidence.metrics.exportFps, $exportEvidence.metrics.largestStage, @($exportEvidence.problems).Count)
    Complete-Receipt $exportFinal $exportDetail
}
if ($artifactsShare -and (Test-Path -LiteralPath $artifactsShare -PathType Container)) {
    Invoke-DvCollect 'mkdir' $evidenceDir { New-Item -ItemType Directory -Force -Path $evidenceDir | Out-Null }
    # The run's OWN records are copied into the LOCAL evidence directory (under .claude-state in production: they name an owner clip's
    # run and stay local), hashed THERE, and everything below is parsed from those local copies -- so the receipt's sha256 claims
    # are over the exact bytes the proof was derived from, and Test-DvReceiptValid can re-hash and re-derive it later.
    foreach ($name in 'summary.json', 'evidence-manifest.json', 'artifact-index.json', 'result.json') {
        $src = Join-Path $artifactsShare $name
        if (Test-Path -LiteralPath $src -PathType Leaf) { Invoke-DvCollect 'copy' $src { Copy-Item -LiteralPath $src -Destination (Join-Path $evidenceDir $name) } }
    }
    $logShare = Join-Path $artifactsShare 'logs\smoke-run.log'
    if (Test-Path -LiteralPath $logShare -PathType Leaf) {
        Invoke-DvCollect 'copy' $logShare {
            New-Item -ItemType Directory -Force -Path (Join-Path $evidenceDir 'logs') | Out-Null
            Copy-Item -LiteralPath $logShare -Destination (Join-Path $evidenceDir 'logs\smoke-run.log')
        }
    }
    # DVE-LEG-TERMINALS-1 item 3: a failed smoke run's FULL stdout and stderr (the job publishes them on SMOKE_RUN_FAILED; the typed tail in summary.json is only
    # the last 4000 chars) are kept beside the rest of the evidence and named by sha256 in the receipt, so the receipt can say why. The located app log of a run
    # that wrote no result.json is kept the same way. Optional: the job publishes them on SMOKE_RUN_FAILED and on a completed run, so any receipt with artifacts can carry them.
    foreach ($smokeFile in 'smoke-stderr.txt', 'smoke-stdout.txt') {
        $smokeSrc = Join-Path $artifactsShare $smokeFile
        if (Test-Path -LiteralPath $smokeSrc -PathType Leaf) {
            Invoke-DvCollect 'copy' $smokeSrc { Copy-Item -LiteralPath $smokeSrc -Destination (Join-Path $evidenceDir $smokeFile) }
            $smokeLocal = Join-Path $evidenceDir $smokeFile
            $receipt.evidence[$(if ($smokeFile -ceq 'smoke-stderr.txt') { 'smokeStderrSha256' } else { 'smokeStdoutSha256' })] = Invoke-DvCollect 'hash' $smokeLocal { Get-DvSha256OfFile $smokeLocal }
        }
    }
    $failedAppLogShare = Join-Path $artifactsShare 'logs\smoke-failed-app.log'
    if (Test-Path -LiteralPath $failedAppLogShare -PathType Leaf) {
        Invoke-DvCollect 'copy' $failedAppLogShare {
            New-Item -ItemType Directory -Force -Path (Join-Path $evidenceDir 'logs') | Out-Null
            Copy-Item -LiteralPath $failedAppLogShare -Destination (Join-Path $evidenceDir 'logs\smoke-failed-app.log')
        }
    }
    # The job's exit code and RESULT token are not in any file the job wrote: record them as a hashed file too, so the outcome is
    # re-derivable (a capture that exited non-zero is not evidence).
    $umRunLocal = Join-Path $evidenceDir 'um-run.json'
    $umRunBytes = [Text.UTF8Encoding]::new($false).GetBytes(([ordered]@{ schema = 'mlv-app/dual-venue-um-run/v1'; exitCode = $exitCode; resultToken = $token } | ConvertTo-Json -Compress) + "`n")
    Invoke-DvCollect 'write' $umRunLocal { [IO.File]::WriteAllBytes($umRunLocal, $umRunBytes) }
    $receipt.evidence.umRunJsonSha256 = Get-DvSha256OfBytes $umRunBytes
    $summaryLocal = Join-Path $evidenceDir 'summary.json'
    $manifestLocal = Join-Path $evidenceDir 'evidence-manifest.json'
    $resultLocal = Join-Path $evidenceDir 'result.json'
    $logLocal = Join-Path $evidenceDir 'logs\smoke-run.log'
    if (Test-Path -LiteralPath $summaryLocal) {
        $receipt.evidence.summaryJsonSha256 = Invoke-DvCollect 'hash' $summaryLocal { Get-DvSha256OfFile $summaryLocal }
        $summaryText = Invoke-DvCollect 'read' $summaryLocal { [IO.File]::ReadAllText($summaryLocal) }
        $summary = $summaryText | ConvertFrom-Json
    }
    if (Test-Path -LiteralPath $manifestLocal) {
        $receipt.evidence.evidenceManifestSha256 = Invoke-DvCollect 'hash' $manifestLocal { Get-DvSha256OfFile $manifestLocal }
        $manifestText = Invoke-DvCollect 'read' $manifestLocal { [IO.File]::ReadAllText($manifestLocal) }
        $manifest = $manifestText | ConvertFrom-Json
    }
    $receipt.evidence.artifactIndexPath = $artifactsShare.TrimEnd('\') + '\artifact-index.json'
    $receipt.evidence.localEvidenceDir = $evidenceDir
    # GPU-DEVICE-LOSS-SELF-HEAL-1 r2: a leg with generatorArgs.automationSettingsDir publishes <artifacts>\self-heal (each pre-launch's result, run log, GPU field
    # log and INI; the measured run's GPU field log and INI; the store's delete record); it is fetched back into the local evidence. Absent on every other leg.
    $selfHealShare = Join-Path $artifactsShare 'self-heal'
    if (Test-Path -LiteralPath $selfHealShare -PathType Container) {
        Invoke-DvCollect 'copy' $selfHealShare { Copy-Item -LiteralPath $selfHealShare -Destination (Join-Path $evidenceDir 'self-heal') -Recurse }
        $selfHealCount = Invoke-DvCollect 'list' (Join-Path $evidenceDir 'self-heal') { @(Get-ChildItem -LiteralPath (Join-Path $evidenceDir 'self-heal') -File -Recurse).Count }
        Write-Output "DVE_SELF_HEAL=$(Join-Path $evidenceDir 'self-heal') FILES=$selfHealCount"
    }
    # The launcher's result.json (the nonce it generated, the sha256 of the run-log snapshot) and the app's run log (the summary line
    # the proof is re-derived from).
    if (Test-Path -LiteralPath $resultLocal -PathType Leaf) {
        $receipt.evidence.resultJsonSha256 = Invoke-DvCollect 'hash' $resultLocal { Get-DvSha256OfFile $resultLocal }
        $resultText = Invoke-DvCollect 'read' $resultLocal { [IO.File]::ReadAllText($resultLocal) }
        try { $resultJson = $resultText | ConvertFrom-Json } catch { $resultJson = $null }
    }
    if (Test-Path -LiteralPath $logLocal -PathType Leaf) {
        # (the comma keeps the byte[] one object: a pipeline would unroll it byte by byte)
        $logBytes = [byte[]](Invoke-DvCollect 'read' $logLocal { , [IO.File]::ReadAllBytes($logLocal) })
        $runLogSha = Get-DvSha256OfBytes $logBytes
        $receipt.evidence.logSha256 = $runLogSha
        # CPU-REDUCED-RECON-FRAMES-CRITERION-1 r4 (sol r3 B3): the one shared decode (the same text as before, plus whether the bytes are strict UTF-8)
        $runLogRead = ConvertFrom-DvRunLogBytes -Bytes $logBytes
        $runLogText = $runLogRead.text
        $runLogStrictUtf8 = [bool]$runLogRead.strictUtf8
    }
}
if ($null -ne $summary) { $receipt.metrics = Get-DvVerbatimMetrics -Summary $summary -EvidenceManifest $manifest }
# The receipt oracle's verdict, RE-DERIVED from the run log and the launcher's result (not from a summary the job wrote about
# itself) and cross-checked against the job's own block.
$playback = $null
if ($null -ne $summary -or $null -ne $runLogText) {
    $playback = Get-DvPlaybackEvidence -Summary $summary -EvidenceManifest $manifest -ResultJson $resultJson -LogText $runLogText -LogSha256 $runLogSha -ExpectedClipId ([string]$spec.clipId) `
        -RequestedConform ([string](Get-DvProp (Get-DvProp $spec 'generatorArgs') 'playbackConform')) -LogNotStrictUtf8:(-not $runLogStrictUtf8)
    $receipt.playback = $playback
}
# The scale the app RENDERED at, from its own run log (never from the spec): the receipt carries both numbers and the leg cannot PASS under a scale it did not render at.
$scale = Get-DvScaleEvidence -Spec $spec -Backend $Backend -LogText $runLogText
$receipt.scale = $scale
$scaleNote = "requested scale $($scale.requestedScale) [$(Get-DvScaleLabel -Factor $scale.requestedScale)], rendered at $($scale.effectiveScale) [$(Get-DvScaleLabel -Factor $scale.effectiveScale)]"
# The display mode the app RAN in and the window it presented in, from its own gui_smoke.window_placement line (never from the spec): the receipt carries the requested and the observed mode.
$display = Get-DvDisplayEvidence -Spec $spec -LogText $runLogText
$receipt.display = $display
# LOOK-FULLSCREEN-PARITY-1: the look label the app showed (fullscreen corner or windowed status bar), from its own gui_smoke.look_label line. Informational.
$receipt.lookLabel = Get-DvLookLabelEvidence -LogText $runLogText
$smokeRefusalReason = $(if ($null -ne $summary -and $summary.PSObject.Properties['smokeRefusalReason']) { [string]$summary.smokeRefusalReason } else { '' })
$resolved = Resolve-DvJobOutcome -ResultToken $token -ExitCode $exitCode -SmokeRefusalReason $smokeRefusalReason
# A consumer of an evidence launcher ACTS on its exit code (master's consumer scan pins this statement): a job that prints a
# capture and then exits non-zero contradicts itself, so its capture is not evidence.
if ($exitCode -ne 0 -and $resolved.outcome -eq 'CAPTURED') {
    $resolved = [pscustomobject]@{ outcome = 'INVALID'; detail = "$($resolved.detail) but the job exited $exitCode; a capture that disagrees with its own exit code is not evidence" }
}

# DVE-LEG-TERMINALS-1 item 3: the receipt says why a smoke run failed, and where the evidence that proves it is kept (never a path: tokens and counts only).
if ($token -ceq 'SMOKE_RUN_FAILED' -and $null -ne $summary) {
    $smokeExit = $(if ($summary.PSObject.Properties['smokeExitCode']) { [string]$summary.smokeExitCode } else { '' })
    $kept = @()
    if ($receipt.evidence['smokeStderrSha256']) { $kept += 'stderr' }
    if ($receipt.evidence['smokeStdoutSha256']) { $kept += 'stdout' }
    if ($runLogSha) { $kept += 'run log' }
    $resolved.detail = "$($resolved.detail): smoke exit $smokeExit; " + $(if ($kept.Count -gt 0) { 'kept as hashed local evidence: ' + ($kept -join ', ') } else { 'no stderr, stdout or run log was published' })
}

# P6 again, from the job's own record: a summary that names a different venue than declared is a mismatch.
if ($null -ne $summary -and $summary.PSObject.Properties['display'] -and $summary.display -and $summary.display.PSObject.Properties['venue']) {
    $jobVenue = [string]$summary.display.venue
    if ($jobVenue -and $jobVenue -ne $Venue) {
        Complete-Receipt 'VENUE_HOST_MISMATCH' "the job's own display block says venue '$jobVenue' but '$Venue' was declared"
    }
}

# LOOK: copy the job's contact sheet + raw frames locally and bind the sheet by sha256. A venue that cannot compose the sheet
# (no Python/Pillow) publishes the raw frames and a compose-status marker; that is a venue condition, kept for local composition.
$composeUnavailable = $null
if ($isLook -and $artifactsShare) {
    $sheetShare = Join-Path $artifactsShare 'contact-sheet\sheet.png'
    $sheetDir = Join-Path $evidenceDir 'contact-sheet'
    $sheetInfo = $null
    $rawLocal = $null
    $rawShare = Join-Path $artifactsShare 'artifacts\contact-sheet\raw'
    if (-not (Test-Path -LiteralPath $rawShare -PathType Container)) { $rawShare = Join-Path $artifactsShare 'contact-sheet\raw' }
    $composeShare = Join-Path $artifactsShare 'contact-sheet\compose-status.txt'
    if ((Test-Path -LiteralPath $sheetShare -PathType Leaf) -or (Test-Path -LiteralPath $composeShare -PathType Leaf)) {
        Invoke-DvCollect 'mkdir' $sheetDir { New-Item -ItemType Directory -Force -Path $sheetDir | Out-Null }
        foreach ($n in 'stats.json', 'compose-status.txt') {
            $s = Join-Path $artifactsShare "contact-sheet\$n"
            if (Test-Path -LiteralPath $s -PathType Leaf) { Invoke-DvCollect 'copy' $s { Copy-Item -LiteralPath $s -Destination (Join-Path $sheetDir $n) } }
        }
        if (Test-Path -LiteralPath $rawShare -PathType Container) {
            Invoke-DvCollect 'copy' $rawShare { Copy-Item -LiteralPath $rawShare -Destination (Join-Path $sheetDir 'raw') -Recurse }
            $rawLocal = Join-Path $sheetDir 'raw'
            # Hash EVERY captured frame and sidecar into a manifest the receipt names (sol r1 B4): the sheet reader takes only what it lists.
            # Top-level entries by NAME (never by a path prefix: a hosted runner's temp dir is an 8.3 short path whose FullName prefix differs). A
            # directory is listed as "<name>\" with a zero hash: that is not a plain frame name, so the validator refuses it (nothing nested is ever composed).
            $listing = @(Invoke-DvCollect 'hash' $rawLocal { Get-ChildItem -LiteralPath $rawLocal -Force | Sort-Object Name | ForEach-Object {
                [ordered]@{ name = $(if ($_.PSIsContainer) { $_.Name + '\' } else { $_.Name }); sha256 = $(if ($_.PSIsContainer) { '0' * 64 } else { (Get-DvSha256OfFile $_.FullName) }) } } })
            $framesBytes = [Text.UTF8Encoding]::new($false).GetBytes(([ordered]@{ schema = 'mlv-app/dual-venue-contact-frames/v1'; files = $listing } | ConvertTo-Json -Depth 4) + "`n")
            $framesLocal = Join-Path $evidenceDir 'contact-frames.json'
            Invoke-DvCollect 'write' $framesLocal { [IO.File]::WriteAllBytes($framesLocal, $framesBytes) }
            $receipt.evidence.contactFramesJsonSha256 = Get-DvSha256OfBytes $framesBytes
        }
    }
    # CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1: a look.pairedSeek leg's paused captures (the job's paired-seek\contact-sheet\raw), copied
    # beside the in-pass frames and listed by name with their sha256. Absent on the share: the receipt says so (pairedSeek.count 0, path null).
    $pairedSeekInfo = $null
    if ($spec.look.PSObject.Properties['pairedSeek'] -and $spec.look.pairedSeek -is [bool] -and $spec.look.pairedSeek) {
        $seekShare = Join-Path $artifactsShare 'artifacts\paired-seek\contact-sheet\raw'
        if (-not (Test-Path -LiteralPath $seekShare -PathType Container)) { $seekShare = Join-Path $artifactsShare 'paired-seek\contact-sheet\raw' }
        $seekLocal = $null
        $seekFiles = @()
        if (Test-Path -LiteralPath $seekShare -PathType Container) {
            $seekParent = Join-Path $evidenceDir 'paired-seek\contact-sheet'
            Invoke-DvCollect 'mkdir' $seekParent { New-Item -ItemType Directory -Force -Path $seekParent | Out-Null }
            Invoke-DvCollect 'copy' $seekShare { Copy-Item -LiteralPath $seekShare -Destination (Join-Path $seekParent 'raw') -Recurse }
            $seekLocal = Join-Path $seekParent 'raw'
            $seekFiles = @(Invoke-DvCollect 'hash' $seekLocal { Get-ChildItem -LiteralPath $seekLocal -Force -File | Sort-Object Name | ForEach-Object {
                [ordered]@{ name = $_.Name; sha256 = (Get-DvSha256OfFile $_.FullName) } } })
        }
        $pairedSeekInfo = [ordered]@{ path = $seekLocal; count = $seekFiles.Count; files = $seekFiles }
        # r3 (sol B2 tooling): look.pairedSeekFrames names the display_frame each paused still must show (still i = frame-<ii>, the app's own
        # numbering), so an H and a C leg compare the SAME frames. Each still's sidecar display_frame is read back and recorded; a still that is
        # missing, has no readable display_frame or shows another frame makes framesHonoured false, and the gate below FAILS CLOSED on it.
        # r5 (sol r4 B2): the frame a still reports is read from the HASH-LISTED bytes only. r6 (adversary r5 A2 / A3, Dot 5c6bcd98, sol r5 key B1 / B2):
        # Get-DvPairedSeekVerdict reads BOTH listed files of each still back and binds each to its listed sha256 (a png missing, replaced or truncated after
        # the listing is a mismatch naming it), and a still counts only when its sidecar says capture_mode "seek" and playback_path false. The receipt
        # writer's final validation re-derives this block from the files with the same function.
        # r7 (adversary r6 A1, Dot 6558329764, sol r6 key B1): the verdict runs for EVERY paired leg -- a leg with no look.pairedSeekFrames (all four
        # shipped paired legs) still binds each collected still's paused provenance; the frame list only adds the display_frame match.
        # r8 (adversary r7 A2 / A1): the stills this leg must hold are the spec's look.contactSheetFrames (frame-00 ..), not the ones that arrived, and every
        # collected file must be one of them; the receipt writer re-derives the same contract from the committed spec, never from this block.
        $verdictArgs = @{ SeekDir = $seekLocal; Files = $seekFiles; StillCount = $spec.look.contactSheetFrames }
        if ($null -ne $pairedSeekFramesRequested) { $verdictArgs['RequestedFrames'] = $pairedSeekFramesRequested; $pairedSeekInfo['requestedFrames'] = @($pairedSeekFramesRequested) }
        # (r8 fix iteration 1, adversary r8 A2: with no frame list each paused still must show its hash-listed in-pass partner's display_frame)
        $seekVerdict = Invoke-DvCollect 'read' ([string]$seekLocal) {
            $verdictArgs['InPassFiles'] = @((Read-DvContactFrames -Receipt $receipt -EvidenceDir $evidenceDir).files)
            Get-DvPairedSeekVerdict @verdictArgs }
        $pairedSeekInfo['reportedFrames'] = $seekVerdict.reportedFrames
        $pairedSeekInfo['framesHonoured'] = $seekVerdict.framesHonoured
        $pairedSeekInfo['frameMismatches'] = $seekVerdict.frameMismatches
    }
    if (Test-Path -LiteralPath $sheetShare -PathType Leaf) {
        $sheetLocal = Join-Path $sheetDir 'sheet.png'
        Invoke-DvCollect 'copy' $sheetShare { Copy-Item -LiteralPath $sheetShare -Destination $sheetLocal }
        $sheetSha = Invoke-DvCollect 'hash' $sheetLocal { Get-DvSha256OfFile $sheetLocal }
        $sheetBytes = Invoke-DvCollect 'size' $sheetLocal { (Get-Item -LiteralPath $sheetLocal).Length }
        $sheetInfo = [ordered]@{ path = $sheetLocal; sha256 = $sheetSha; bytes = $sheetBytes; frames = [int]$spec.look.contactSheetFrames; backend = $Backend; rawFramesDir = $rawLocal }
        if (-not [string]::IsNullOrWhiteSpace($SheetCopyDir)) {
            $sheetCopy = Join-Path $SheetCopyDir "sheet-$($spec.legId)-$Venue-$Backend-$lookFlavor.png"
            Invoke-DvCollect 'copy' $sheetCopy {
                New-Item -ItemType Directory -Force -Path $SheetCopyDir | Out-Null
                Copy-Item -LiteralPath $sheetLocal -Destination $sheetCopy -Force
            }
        }
    } elseif (Test-Path -LiteralPath $composeShare -PathType Leaf) {
        $marker = ((Invoke-DvCollect 'read' $composeShare { [IO.File]::ReadAllText($composeShare) }) -split "`r?`n")[0]
        if ($marker -match '^CONTACT_SHEET_COMPOSE_UNAVAILABLE') { $composeUnavailable = $marker }
    }
    # The flavor the APP says it applied (the job copies gui_smoke.visual_state look_assist_flavor into its summary): honoured only
    # when it equals the flavor this leg asked for. No summary at all = the job never ran = 'unknown'.
    $lookFlavorReported = $null
    $lookFlavorHonored = 'unknown'
    if ($null -ne $summary -and $summary.PSObject.Properties['lookFlavorReported']) {
        $lookFlavorReported = [string]$summary.lookFlavorReported
        # r26 (sol r25 B2 sibling): ordinal and canonical, never the linguistic -ceq
        $lookFlavorHonored = (Test-DvLookFlavorSame $lookFlavorReported $lookFlavor)
    }
    $receipt.look = [ordered]@{
        legType = 'look'; lookAssistForced = $true; lookFlavor = $lookFlavor
        lookFlavorReported = $lookFlavorReported
        lookFlavorHonored = $lookFlavorHonored
        contactSheet = $sheetInfo
        pairedSeek = $pairedSeekInfo
        composeStatus = $composeUnavailable
        rawFramesDir = $(if ($null -eq $sheetInfo) { $rawLocal } else { $null })
    }
}

# UM-FULLSCREEN-CAPTURE-STALE-SURFACE-1: the measured run's capture surface is tested for staleness only when the leg asked for fullscreen AND the run log
# shows it ran fullscreen (Get-DvDisplayEvidence above); a windowed, unknown or mismatched mode keeps the gate exactly as before (FROZEN_DISPLAY stays an exclusion)
$legFullscreenObserved = ($null -ne $display -and [string]$display.requestedMode -ceq 'fullscreen' -and [string]$display.observedMode -ceq 'fullscreen')
# PLAYBACK-VISUAL-INSPECTION-1: the speed leg's window captures, copied into the evidence under the leg's names, hashed, gated and composed into one
# strip, which is also copied next to the LOOK sheets (-SheetCopyDir, else <receipts>\..\sheets) so the hub can open it. Owner footage: .claude-state only.
if ($visualRequest.applies -and $visualRequest.requested -and $artifactsShare -and (Test-Path -LiteralPath $artifactsShare -PathType Container)) {
    $receipt.visual = Read-DvVisualCaptures -Requested $true -ArtifactsDir $artifactsShare -EvidenceDir $evidenceDir -LegId ([string]$spec.legId) `
        -Header "$($spec.legId)  $Venue  $Backend  $($SourceCommit.Substring(0, 12))" -ClipId ([string]$spec.clipId) -Fullscreen $legFullscreenObserved
    $stripDir = $(if (-not [string]::IsNullOrWhiteSpace($SheetCopyDir)) { $SheetCopyDir } else { Join-Path (Split-Path -Parent $ReceiptRoot) 'sheets' })
    $stripCert = $(if ($OfflineTestMode) { $stripDir } else { Test-DvLocalReceiptRoot -Path $stripDir })
    # r5 G6: the certified spelling replaces $stripDir HERE, before either branch (the primary strip and the self-heal loop below) builds a copy path from it
    if ($stripCert) { $stripDir = $stripCert }
    if ($receipt.visual.stripPath -and $stripCert) {
        New-Item -ItemType Directory -Force -Path $stripDir | Out-Null
        $stripCopy = Join-Path $stripDir "strip-$($spec.legId)-$Venue-$Backend-$($SourceCommit.Substring(0, 8))-$runStamp.png"
        Invoke-DvCollect 'copy' $stripCopy {
            New-Item -ItemType Directory -Force -Path $stripDir | Out-Null
            Copy-Item -LiteralPath $receipt.visual.stripPath -Destination $stripCopy -Force
        }
        $receipt.visual.stripCopyPath = $stripCopy
    }
    # GPU-DEVICE-LOSS-SELF-HEAL-1 r5: each self-heal pre-launch (the fallback runs L1-L3) published its own captures under self-heal\pre-<n>\visual; each gets the
    # same visual block, keyed by its index (receipt.selfHealVisual). r6: the visual gate below folds every one of them into the leg's outcome. Absent on every other leg.
    $selfHealLocal = Join-Path $evidenceDir 'self-heal'
    if (Test-Path -LiteralPath $selfHealLocal -PathType Container) {
        $receipt['selfHealVisual'] = [ordered]@{}
        foreach ($preDir in @(Get-ChildItem -LiteralPath $selfHealLocal -Directory | Where-Object { $_.Name -cmatch '^pre-\d+$' } | Sort-Object { [int]$_.Name.Substring(4) })) {
            $preVisual = Read-DvVisualCaptures -Requested $true -ArtifactsDir $preDir.FullName -EvidenceDir (Join-Path $preDir.FullName 'inspected') -LegId "$($spec.legId)-$($preDir.Name)" `
                -Header "$($spec.legId) $($preDir.Name)  $Venue  $Backend  $($SourceCommit.Substring(0, 12))" -ClipId ([string]$spec.clipId)
            if ($preVisual.stripPath -and $stripCert) {
                New-Item -ItemType Directory -Force -Path $stripDir | Out-Null
                $preStripCopy = Join-Path $stripDir "strip-$($spec.legId)-$($preDir.Name)-$Venue-$Backend-$($SourceCommit.Substring(0, 8))-$runStamp.png"
                Invoke-DvCollect 'copy' $preStripCopy {
                    New-Item -ItemType Directory -Force -Path $stripDir | Out-Null
                    Copy-Item -LiteralPath $preVisual.stripPath -Destination $preStripCopy -Force
                }
                $preVisual.stripCopyPath = $preStripCopy
            }
            $receipt['selfHealVisual'][$preDir.Name] = $preVisual
            Write-Output "DVE_VISUAL_$($preDir.Name)=$($preVisual.verdict) STRIP=$(if ($preVisual.stripCopyPath) { $preVisual.stripCopyPath } elseif ($preVisual.stripPath) { $preVisual.stripPath } else { 'none' })"
        }
    }
}

$outcome = $resolved.outcome; $detail = $resolved.detail
if ($outcome -eq 'CAPTURED') {
    $criteria = $spec.criteria.$role.$Backend
    # r19 (sol r18 B2): the criteria also see the run log's measured conform fields (Get-DvCriteriaMetrics); receipt.metrics stays verbatim
    $criteriaMetrics = (Get-DvCriteriaMetrics -Metrics $receipt.metrics -Playback $receipt.playback -Visual (Get-DvTailVisualEvidence -EvidenceDir $evidenceDir -LegId ([string]$spec.legId) -ExpectedSha256 ([string](Get-DvProp $receipt.visual 'appVisualJsonSha256')) -RecordedFrames (Get-DvProp $receipt.visual 'frames')))
    $verdictCriteria = Test-DvCriteria -Criteria $criteria -Metrics $criteriaMetrics
    $sheetMissing = $isLook -and ($null -eq $receipt.look -or $null -eq $receipt.look.contactSheet)
    # (a capture that published NO run log has no proof at all -- no rendered scale to read, no source frames -- and ends INVALID below, not here)
    if (-not $scale.honoured -and $null -ne $runLogText) {
        $declared = $(if ([int]$scale.acceptedEffectiveScale -ne [int]$scale.requestedScale) { "the spec declares this backend renders at $($scale.acceptedEffectiveScale) [$(Get-DvScaleLabel -Factor $scale.acceptedEffectiveScale)]" } else { 'no clamp is declared for this backend' })
        $outcome = 'SCALE_NOT_HONOURED'
        $detail = "CAPTURED but $scaleNote (read from: $($scale.effectiveScaleSource); $declared). A run that did not render at the scale this leg names is no signal under it: the leg is not passed or failed"
    }
    elseif ($sheetMissing -and $null -ne $composeUnavailable) { $outcome = 'VENUE_TOOLING'; $detail = "CAPTURED but the venue could not compose the LOOK contact sheet ($composeUnavailable); the raw frames are kept locally for composition elsewhere. A venue condition, not a product result" }
    elseif ($sheetMissing) { $outcome = 'FAIL'; $detail = 'CAPTURED but the LOOK leg produced no contact sheet' }
    elseif (-not $verdictCriteria.pass) { $outcome = 'FAIL'; $detail = 'CAPTURED; criteria failed: ' + ($verdictCriteria.failures -join '; ') }
    else { $outcome = 'PASS'; $detail = $(if ($verdictCriteria.informational) { 'CAPTURED; no gating criteria for this role/backend (informational)' } else { 'CAPTURED; every criterion for this role/backend held' }) }
    # EVERY-FRAME-TAIL-INFLIGHT-VS-NEVER-PAINTED-1 r2 (fable r1 H2): an in-flight tail credit the criteria were judged with is written into the receipt's detail
    if ($outcome -in @('PASS', 'FAIL')) { $detail += Get-DvTailCreditDetail -CriteriaMetrics $criteriaMetrics }
    # A declared clamp (the CUDA texture route renders at 1 whatever the request) still passes, but never silently: the detail carries both numbers.
    if ($outcome -in @('PASS', 'FAIL') -and $scale.verdict -ceq 'DECLARED_CLAMP') { $detail += "; $scaleNote (the spec declares this backend renders at $($scale.acceptedEffectiveScale) [$(Get-DvScaleLabel -Factor $scale.acceptedEffectiveScale)])" }
}
# DUAL-VENUE-DISPLAY-MATRIX-1, FAIL CLOSED: a leg that ran in a display mode other than the one it names (a requested-windowed leg that ran full screen, or the reverse), or that NAMES a mode the
# run log cannot confirm, is not a valid measurement under that mode: a typed INVALID with the reason, never a PASS or FAIL. (A legacy spec that names no mode keeps its old behaviour.)
if ($outcome -in @('PASS', 'FAIL') -and $display.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but DISPLAY_MODE_NOT_HONOURED: $($display.reason). A run that did not use the display mode the leg names is no measurement under it"
    $outcome = 'INVALID'
}
# PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1, FAIL CLOSED: a leg with a usable PresentMon status whose capture has a gap longer than the bound (5000 ms, the job's own temporal
# ceiling) inside the app's swap window, or a gap that only the process-lifetime window measured, is no measurement: GPU timing on the presents in that gap is
# unreachable. A typed INVALID (PRESENTMON_INTERNAL_GAP / PRESENTMON_GAP_UNLOCATED / PRESENTMON_GAP_UNMEASURED), never a PASS or FAIL. The verdict is recorded on every receipt with metrics.
# PR #788 r1 opus B3: a gap the app's OWN swap record accounts for (APP_SWAP_STALL) is not PresentMon's: it is a real playback stall, counted as a FAIL with
# the stall named, never INVALID. Test-DvReceiptValid re-derives both from the verified metrics.
if ($null -ne $receipt.metrics) {
    $presentMonGapVerdict = Get-DvPresentMonGapVerdict -Metrics $receipt.metrics -Backend $Backend
    $receipt['presentMonGap'] = $presentMonGapVerdict
    if ($outcome -in @('PASS', 'FAIL') -and $presentMonGapVerdict.blocks) {
        $detail = "INVALID: the job result was $outcome ($detail) but $($presentMonGapVerdict.reason). A leg whose PresentMon gap the app's own swap record does not explain is not counted"
        $outcome = 'INVALID'
    }
    elseif ($outcome -in @('PASS', 'FAIL') -and $presentMonGapVerdict.failsLeg) {
        $detail = "FAIL: the job result was $outcome ($detail) but $($presentMonGapVerdict.reason). A real playback stall fails the leg"
        $outcome = 'FAIL'
    }
}
# HFR-NATIVE-60FPS-FULLRES-1, FAIL CLOSED: a leg that names a conform arm (generatorArgs.playbackConform) and whose run log does not prove the app played under it is no
# measurement under that arm: a typed INVALID, never a PASS or FAIL. The requested and observed values go in the detail. (A leg that names no arm is unchanged.)
if ($outcome -in @('PASS', 'FAIL')) {
    $conformArm = Get-DvConformArmVerdict -Spec $spec -Playback $playback
    if ($conformArm.blocks) {
        $detail = "INVALID: the job result was $outcome ($detail) but CONFORM_ARM_NOT_HONOURED: $($conformArm.reason). A run that did not play under the conform arm the leg names is no measurement under it"
        $outcome = 'INVALID'
    }
}
# CUDA-HEADROOM-1, FAIL CLOSED: an unpaced leg whose run log does not show the app lifting its pace guard (pace_unpaced active=1 drop_frame=0 for the measured session)
# ran at the clip's own pace, so its fps is the pace wall, not throughput: a typed INVALID, never a PASS or FAIL. A leg that does not ask for it is unchanged.
$unpacedVerdict = Get-DvUnpacedEvidence -Spec $spec -LogText $runLogText
if ($outcome -in @('PASS', 'FAIL') -and $unpacedVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but UNPACED_NOT_HONOURED: $($unpacedVerdict.reason). A paced run is no throughput measurement"
    $outcome = 'INVALID'
}
# VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1, FAIL CLOSED: a leg that asks for a worker-thread cap of n counts only when the measured session's own worker count and the
# job's proof fields all say n; a mismatch or an unreadable count is a typed INVALID, never a PASS or FAIL. A leg that does not ask for it is INVALID only under an inherited thread-count variable.
$workerThreadsVerdict = Get-DvWorkerThreadsEvidence -Spec $spec -LogText $runLogText -Summary $summary
if ($workerThreadsVerdict.requested) { $receipt['workerThreads'] = [ordered]@{ requested = $workerThreadsVerdict.requested; observed = $workerThreadsVerdict.observed; verdict = $workerThreadsVerdict.verdict } }
if ($outcome -in @('PASS', 'FAIL') -and $workerThreadsVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but WORKER_THREADS_NOT_HONOURED: $($workerThreadsVerdict.reason). A run at another worker count is no measurement of the worker count this leg specifies"
    $outcome = 'INVALID'
}
# PLAYBACK-PREP-CONFLATED-MOVE-FR1B-AB-1, FAIL CLOSED: a leg that asks for the #397 prep-conflated-move switch counts only when the measured session's own
# playback_smoke.prep_route record reports prep_conflated_move_active=1 (r2: a line of its own, never the start line's env-derived fields); a value in the
# launcher's env block is a request, not engagement, and a binary that emits no such record is a typed INVALID, never a PASS or FAIL. A leg that does not ask
# for it is unchanged.
$prepConflatedMoveVerdict = Get-DvPrepConflatedMoveEvidence -Spec $spec -LogText $runLogText
if ($prepConflatedMoveVerdict.requested) { $receipt['prepConflatedMove'] = [ordered]@{ requested = $true; observed = $prepConflatedMoveVerdict.observed; verdict = $prepConflatedMoveVerdict.verdict } }
if ($outcome -in @('PASS', 'FAIL') -and $prepConflatedMoveVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but PREP_CONFLATED_MOVE_NOT_HONOURED: $($prepConflatedMoveVerdict.reason). A run whose prep-conflated-move state is not the one its leg names (ON when it asks, otherwise not on) is no measurement of that arm"
    $outcome = 'INVALID'
}
# HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 r7, FAIL CLOSED: a leg that asks for the deferred-release kill switch counts only when the measured
# session's own playback_smoke.recon_release record reports deferred_enabled=0; a value in the launcher's env block is a request, not engagement, and a
# binary that emits no such record is a typed INVALID, never a PASS or FAIL. A leg that does not ask blocks only when the app reports the lever off.
$reconReleaseVerdict = Get-DvReconReleaseDeferredEvidence -Spec $spec -LogText $runLogText
if ($reconReleaseVerdict.requested) { $receipt['reconReleaseDeferred'] = [ordered]@{ requested = $true; observed = $reconReleaseVerdict.observed; verdict = $reconReleaseVerdict.verdict } }
if ($outcome -in @('PASS', 'FAIL') -and $reconReleaseVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but RECON_RELEASE_DEFERRED_NOT_HONOURED: $($reconReleaseVerdict.reason). A run whose deferred-release state is not the one its leg names (off when it asks, otherwise not off) is no measurement of that arm"
    $outcome = 'INVALID'
}
# HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r1, FAIL CLOSED: a leg that asks for the posted due wake counts only when the measured session's own
# playback_due_wake line reports delivery_kind=post (delivery=native-msg); a leg that does not ask blocks when that line reports post or notifier (a binary
# that emits no delivery_kind, the control arm before r1, is unchanged). A value in the launcher's env block is a request, not engagement.
$dueWakeDeliveryVerdict = Get-DvDueWakeDeliveryEvidence -Spec $spec -LogText $runLogText
if ($dueWakeDeliveryVerdict.requested) { $receipt['dueWakeDelivery'] = [ordered]@{ requested = $true; observed = $dueWakeDeliveryVerdict.observed; verdict = $dueWakeDeliveryVerdict.verdict } }
if ($outcome -in @('PASS', 'FAIL') -and $dueWakeDeliveryVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but DUE_WAKE_DELIVERY_NOT_HONOURED: $($dueWakeDeliveryVerdict.reason). A run whose due-wake delivery is not the one its leg names (post when it asks, otherwise send) is no measurement of that arm"
    $outcome = 'INVALID'
}
# VENUE-LEG-FULLSCREEN-TOGGLE-DURING-PLAY-1 r1, FAIL CLOSED (adversary A5): a leg that names no midPlayWindowToggles whose run log shows window toggles was moved
# by MLVAPP_GUI_SMOKE_MID_PLAY_WINDOW_TOGGLES inherited from the launcher's environment: no measurement of its declared shape.
$windowToggleRequestVerdict = Get-DvWindowToggleRequestEvidence -Spec $spec -LogText $runLogText
if ($outcome -in @('PASS', 'FAIL') -and $windowToggleRequestVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but WINDOW_TOGGLES_INHERITED: $($windowToggleRequestVerdict.reason)"
    $outcome = 'INVALID'
}
# r3 (sol B4), FAIL CLOSED: a leg that names midPlayWindowToggles counts only when its windowToggles* scalars are what the run log itself derives (the receipt validator re-derives the same).
$windowToggleReconcileVerdict = Get-DvWindowToggleReconcileEvidence -Spec $spec -LogText $runLogText -Metrics $receipt.metrics
if ($outcome -in @('PASS', 'FAIL') -and $windowToggleReconcileVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but $($windowToggleReconcileVerdict.reason)"
    $outcome = 'INVALID'
}
# CPU-S1-FS-SPIKE-TEAM-PARTITION-1, FAIL CLOSED: a leg that asks for the OpenMP team partition counts only when the measured session's own
# playback_smoke.omp_teams record reports partition=r+p (recon_omp=r, prep_omp=p, override=0); a value in the launcher's env block is a request, not
# engagement, and a binary that emits no such record is a typed INVALID, never a PASS or FAIL. A leg that does not ask blocks only when the app reports one.
$teamPartitionVerdict = Get-DvTeamPartitionEvidence -Spec $spec -LogText $runLogText
if ($teamPartitionVerdict.named) { $receipt['teamPartition'] = [ordered]@{ requested = $teamPartitionVerdict.requested; observed = $teamPartitionVerdict.observed; verdict = $teamPartitionVerdict.verdict } }
if ($outcome -in @('PASS', 'FAIL') -and $teamPartitionVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but TEAM_PARTITION_NOT_HONOURED: $($teamPartitionVerdict.reason). A run whose OpenMP team partition is not the one its leg names (r+p when it asks, otherwise off) is no measurement of that arm"
    $outcome = 'INVALID'
}
# PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-2 r2 (D4b), FAIL CLOSED: a leg whose spec says Look Assist ON (a look leg, or generatorArgs.forceLookAssist) but whose run log does
# not show the app running with it on (gui_smoke.visual_state look_assist_enabled=1; 0 or missing blocks) measured another look: a typed INVALID, never a PASS or FAIL.
$lookAssistVerdict = Get-DvLookAssistEvidence -Spec $spec -LogText $runLogText
if ($lookAssistVerdict.requested) { $receipt['lookAssist'] = [ordered]@{ requested = $true; reported = $lookAssistVerdict.reported; verdict = $lookAssistVerdict.verdict } }
# VENUE-NATIVE-LEG-LOOKLEG-LABEL-1 r1: the look TRUTH at the top level. A native HFR leg is a SPEED leg that forces Look Assist, so metrics.lookLeg (false) and
# subject.lookFlavor (null) are its leg TYPE and stay so (Test-DvReceiptValid binds them to the committed spec); lookAssistOn / lookAssistFlavor say what ran.
# FAIL CLOSED, unknown is not on: on only when the leg asked for the look, the app's own log says look_assist_enabled=1, the job's summary says it forced the
# look, and the flavor the app applied (read from the log record body, never a location suffix) equals the flavor the summary says was requested and reported.
# lookAssistFlavor is that log-derived flavor, else null. A flavor the app's records name two different ways is no flavor (Get-DvLookAssistEvidence). false / null
# mean NOT PROVEN ON, never "observed off" (r2, Dot bd11a92): an unasked-for leg whose app log says look_assist_enabled=1 still says false.
$laSummaryForced = ($null -ne $summary -and $null -ne $summary.PSObject.Properties['lookAssistForced'] -and $summary.lookAssistForced -is [bool] -and $summary.lookAssistForced)
$laRequestedFlavor = $(if ($null -ne $summary -and $null -ne $summary.PSObject.Properties['lookFlavor'] -and $summary.lookFlavor -is [string]) { [string]$summary.lookFlavor } else { '' })
$laReportedFlavor = $(if ($null -ne $summary -and $null -ne $summary.PSObject.Properties['lookFlavorReported'] -and $summary.lookFlavorReported -is [string]) { [string]$summary.lookFlavorReported } else { '' })
$laLogFlavor = [string]$lookAssistVerdict.flavor
# HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r26 (sol r25 B2): the flavors compare ORDINALLY and only an ASCII-canonical token matches (Test-DvLookFlavorSame);
# -ceq is linguistic, so a reported `cinematic<U+200B>` equalled the requested `cinematic`
if ($lookAssistVerdict.asked -and ($lookAssistVerdict.verdict -ceq 'HONOURED') -and $laSummaryForced -and $laRequestedFlavor.Length -gt 0 -and (Test-DvLookFlavorSame $laReportedFlavor $laRequestedFlavor) -and (Test-DvLookFlavorSame $laLogFlavor $laRequestedFlavor)) {
    $receipt['lookAssistOn'] = $true
    $receipt['lookAssistFlavor'] = $laLogFlavor
}
if ($outcome -in @('PASS', 'FAIL') -and $lookAssistVerdict.blocks) {
    $detail = "INVALID: the job result was $outcome ($detail) but LOOK_ASSIST_NOT_HONOURED: $($lookAssistVerdict.reason). A leg that did not run the look it names is no measurement under it"
    $outcome = 'INVALID'
}
# r3 (sol B2 tooling), FAIL CLOSED: a leg that names look.pairedSeekFrames counts only when every paused still reports its requested display_frame;
# a still that is missing or shows another frame cannot be compared with the other arm's still of that frame: a typed INVALID, never a PASS or FAIL.
# r7 (adversary r6 A1, Dot 6558329764): EVERY look.pairedSeek leg, frame list or not -- a still not captured paused through the full path, or no still at all, is no
# playing-versus-paused comparison either.
if ($outcome -in @('PASS', 'FAIL') -and $isLook -and $spec.look.PSObject.Properties['pairedSeek'] -and $spec.look.pairedSeek -is [bool] -and $spec.look.pairedSeek) {
    $seekBlock = $(if ($null -ne $receipt.look) { $receipt.look.pairedSeek } else { $null })
    if ($null -eq $seekBlock -or -not $seekBlock['framesHonoured']) {
        $why = $(if ($null -eq $seekBlock) { 'no paired-seek block was recorded' } else { $seekBlock['frameMismatches'] -join '; ' })
        $detail = "INVALID: the job result was $outcome ($detail) but PAIRED_SEEK_FRAMES_NOT_HONOURED: $why. A paired still that is not a paused full-reconstruction capture (of its requested frame, when frames are listed) is no playing-versus-paused comparison"
        $outcome = 'INVALID'
    }
}
# A signal needs its proof. A PASS or FAIL whose receipt-oracle verdict is not valid (under 20 s of source frames, a wrap,
# a foreign run, a fixture, or the verdict simply absent) is INVALID: a FAIL on footage that cannot be shown to be long
# enough is not a product result either. A product FAIL the job reached AFTER its oracle passed (GPU_RECON_FRAMES_ZERO,
# CPU_FALLBACK_DETECTED, CPU_BACKEND_PATH_MISMATCH) carries the same re-derived proof from the run log, so it stays a FAIL; a
# terminal with no run log (SMOKE_LOG_UNAVAILABLE, a SMOKE_RUN_FAILED whose run published none, ...) has none and is INVALID (a SMOKE_RUN_FAILED
# that did publish its run log is INVALID by its result token, whatever the log proves). (Write-DvReceipt refuses a proofless PASS/FAIL a second
# time, and Complete-Receipt then writes whatever it refuses as a typed INVALID.)
$proofProblems = @()
if ($outcome -in @('PASS', 'FAIL')) {
    if ($null -eq $playback) { $proofProblems += 'the job published no summary.json and no run log, so no source-frame proof exists' }
    else {
        $proofProblems += @($playback.invalidReasons)
        if ($resolved.outcome -eq 'CAPTURED' -and -not $playback.jobOracleBlockPresent) { $proofProblems += 'RECEIPT_FIELD_ABSENT: the captured job''s summary.json carries no sourceFrames block (its own oracle did not run)' }
    }
}
# DVE-LEG-TERMINALS-1 item 1: a PASS/FAIL the production writer would refuse because the hashed summary names no backend (the PresentMon-wait-failure shape of
# 2026-10-02 carried no counters) is no signal: the leg ran, so it ends as a typed INVALID receipt that keeps its evidence -- never exit 2 with no receipt.
$backendNotDerivable = Get-DvBackendNotDerivable -Summary $summary -Backend $Backend -RequireCpuBackendField (-not $OfflineTestMode)
if ($outcome -in @('PASS', 'FAIL') -and $null -ne $summary -and $null -ne $backendNotDerivable) { $proofProblems += $backendNotDerivable }
if ($outcome -in @('PASS', 'FAIL') -and $proofProblems.Count -gt 0) {
    $detail = "INVALID: the job result was $outcome ($detail) but the receipt-oracle verdict is not valid: $($proofProblems -join '; ')"
    $outcome = 'INVALID'
}
# PLAYBACK-VISUAL-INSPECTION-1, the visual gate: a FROZEN_DISPLAY leg (one picture across the play frames while the app presented several AND the app records
# the source frames as differing, source_difference "differ") is not counted -- every cadence number can read perfect over a frozen display; the same picture
# over an unrecorded source is FROZEN_DISPLAY_SUSPECTED, and a VISUAL_DIVERGENCE leg stays counted for speed and says so in its detail.
if ($outcome -in @('PASS', 'FAIL') -and $null -ne $receipt.visual) {
    if ($receipt.visual.verdict -ceq 'FROZEN_DISPLAY') {
        $detail = "INVALID: the job result was $outcome ($detail) but FROZEN_DISPLAY: $($receipt.visual.reason). A leg whose display did not change is not counted, whatever its cadence numbers say"
        $outcome = 'INVALID'
    } elseif ($receipt.visual.verdict -cin @('VISUAL_DIVERGENCE', 'FROZEN_DISPLAY_SUSPECTED', 'VISUAL_ASSESSMENT_UNAVAILABLE', 'CAPTURE_UNBOUND', 'CAPTURE_STALE', 'PARTIAL_FREEZE', 'EXPOSURE_OUT_OF_RANGE', 'NOT_A_MOTION_WITNESS')) {
        # VISUAL-GATE-EXPOSURE-FLOOR-1: a picture outside its exposure band (too dark / clipped in BOTH arms passes every other check) is counted and surfaced the same way.
        # UNPACED-VISUAL-MIDPLAY-CAPTURE-1: so is a strip whose judged play frames carry one display frame (an unpaced Play held its last required frame through the tail).
        # (PLAYBACK-FROZEN-DISPLAY-SOURCE-DIFF-1: a single picture over an unknown source, and a leg with no viewport rectangle, are counted and surfaced like a divergence)
        # PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-1: an unbound paused-instant capture is surfaced the same way (counted; its difference judges nothing).
        # PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-2 r5: so is a partial freeze over source frames known to differ (counted; the display's paint stopped part-way).
        # UM-FULLSCREEN-CAPTURE-STALE-SURFACE-1: so is a fullscreen leg whose capture surface is known stale (counted; the app's paint record is the motion evidence).
        $detail += "; $($receipt.visual.verdict) (counted for speed, surfaced for review): $($receipt.visual.reason)"
    }
}
# GPU-DEVICE-LOSS-SELF-HEAL-1 r7 (sol r6 blocker; ledger scope 2026-10-15T08:05:36Z): every self-heal pre-launch the leg ran must show an OK picture. The fallback
# runs L1-L3 ARE what the leg proves, so a PASS/FAIL leg is INVALID when any pre-launch's visual verdict is anything but OK or EXPOSURE_OUT_OF_RANGE (the one
# flag that is never an exclusion, VISUAL-GATE-EXPOSURE-FLOOR-1: counted and said in the detail) -- FROZEN_DISPLAY, VISUAL_DIVERGENCE,
# NOT_CAPTURED, CAPTURE_BLANK, NOT_REQUESTED or a verdict this gate does not know -- or when a pre-launch the leg ran (pre-1..pre-<n> for the n entries of
# generatorArgs.gpuPreLaunches, plus any pre-<n> it published) has no selfHealVisual entry or an entry with no verdict. The detail names every offending launch
# and its verdict. (The measured run's own gate above, shared by every leg, is unchanged: there a divergence stays counted.)
$selfHealLaunches = [System.Collections.Generic.List[string]]::new()
if ($null -ne $spec.PSObject.Properties['generatorArgs'] -and $spec.generatorArgs.PSObject.Properties['gpuPreLaunches']) {
    for ($i = 1; $i -le @($spec.generatorArgs.gpuPreLaunches).Count; $i++) { $selfHealLaunches.Add("pre-$i") }
}
if ($null -ne $receipt['selfHealVisual']) {
    foreach ($key in @($receipt['selfHealVisual'].Keys | Sort-Object { [int]([string]$_).Substring(4) })) { if (-not $selfHealLaunches.Contains([string]$key)) { $selfHealLaunches.Add([string]$key) } }
}
if ($outcome -in @('PASS', 'FAIL') -and $selfHealLaunches.Count -gt 0) {
    $badLaunches = @(foreach ($launch in $selfHealLaunches) {
        $entry = $(if ($null -ne $receipt['selfHealVisual'] -and $receipt['selfHealVisual'].Contains($launch)) { $receipt['selfHealVisual'][$launch] } else { $null })
        if ($null -eq $entry -or [string]::IsNullOrWhiteSpace([string]$entry.verdict)) {
            "NO_VISUAL_ENTRY on self-heal pre-launch $($launch): the leg ran it but the receipt holds no visual verdict for it"
        } elseif ([string]$entry.verdict -cne 'OK' -and [string]$entry.verdict -cne 'EXPOSURE_OUT_OF_RANGE') {
            "$([string]$entry.verdict) on self-heal pre-launch $($launch): $($entry.reason)"
        }
    })
    # VISUAL-GATE-EXPOSURE-FLOOR-1: EXPOSURE_OUT_OF_RANGE is a flag, never an exclusion (hub ruling), so it is the one non-OK verdict a pre-launch may show: it is
    # counted and said in the detail, like the measured run's own divergence, and does not make the leg INVALID.
    $exposureLaunches = @(foreach ($launch in $selfHealLaunches) {
        $entry = $(if ($null -ne $receipt['selfHealVisual'] -and $receipt['selfHealVisual'].Contains($launch)) { $receipt['selfHealVisual'][$launch] } else { $null })
        if ($null -ne $entry -and [string]$entry.verdict -ceq 'EXPOSURE_OUT_OF_RANGE') { "EXPOSURE_OUT_OF_RANGE on self-heal pre-launch $($launch) (counted, surfaced for review): $($entry.reason)" }
    })
    if ($exposureLaunches.Count -gt 0) { $detail += '; ' + ($exposureLaunches -join '; ') }
    if ($badLaunches.Count -gt 0) {
        $detail = "INVALID: the job result was $outcome ($detail) but " + ($badLaunches -join '; ') + '. A fallback run whose picture is not OK is not counted, whatever the measured run says'
        $outcome = 'INVALID'
    }
}
} catch {
    # (the close of step 7's one guard, r3 sol B1: see its opening above)
    $message = [string]$_.Exception.Message
    if ($message.StartsWith('DVE_COLLECTION|')) {
        $parts = $message.Split('|', 4)
        Complete-Receipt 'UNRESOLVED' "collection-failed: $($parts[1]) $($parts[2]) $($parts[3])"
    }
    Complete-Receipt 'UNRESOLVED' "RUNNER_ERROR: $message"
}
Complete-Receipt $outcome $detail
