<#
.SYNOPSIS
    Invoke one fleet lane as a bounded CLI process. No seat, no lease, no registry.

.DESCRIPTION
    Claude-driven fleet topology (adopted 2026-08-29, Layi's ruling). Replaces the
    Codex-Desktop scheduled-automation lane model, under which the board spent
    seven heartbeat rotations in three days and landed zero product changes.

    THE CENTRAL DESIGN CHANGE: a lane is a PROCESS, not a SEAT.

    The prior topology simulated liveness in documents - seat-registry.json,
    health/leases/*.json, durableTaskId, automation.toml target_thread_id - and
    every one of those could disagree with reality. A lane was "alive" because a
    file said so, and the board deadlocked when the file was stale (LIVENESS-KEY-1,
    BOARD-DARK-1, and the v13-r15 transition-receipt block that left the hub dark
    for 53 hours).

    A process needs none of it. It is alive because it is running and dead when it
    exits, and the exit code is the truth. So this script:
      - takes NO lease and renews nothing
      - writes NO shared coordination state (no registry, no queue, no pen)
      - therefore requires NO seat and has no succession gate to pass

    The audit record is a per-invocation RECEIPT. Receipts accumulate; nothing is
    ever renewed or reconciled.

    WHAT THE RECEIPT ACTUALLY GUARANTEES - stated narrowly on purpose, because an
    earlier version of this header implied a durability the code did not provide:
      - its slot is reserved ATOMICALLY before any work starts, so concurrent
        lanes cannot overwrite each other's evidence
      - it is written from a finally block, so it exists on every exit path FROM
        THE RESERVATION ONWARD, including a throw; `complete` and `failure` say
        which path was taken. Argument-validation failures BEFORE the reservation
        (bad -PromptFile, unresolvable -WorkDir) produce NO receipt - correctly,
        because no slot was taken and no work was attempted. Verified by
        injecting a post-reservation throw: receipt written, complete=false,
        failure carried, exitCode -999.
      - prompt and output are hashed, so the record cannot drift from what ran
    It does NOT guarantee anything about a host that dies mid-write, and it makes
    no claim of immutability - a later run with the same explicit -RunDir and a
    freed slot could reuse the name.

.NOTES
    ASCII-only by project convention (non-ASCII in .ps1 has broken parsing here).
    Receipts are UTF-8 without BOM for the same reason.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('opus', 'sonnet', 'fable', 'sol', 'luna', 'astra', 'terra', 'helium', 'neon', 'carbon')]
    [string]$Lane,

    [string]$Prompt,
    [string]$PromptFile,

    # Working root the lane reasons about. Defaults to the repo this script lives in.
    [string]$WorkDir,

    # Where receipts and outputs land. Defaults to a timestamped run dir.
    [string]$RunDir,

    [int]$TimeoutSec = 900,

    # Grant the lane write access. OFF by default: an analysis or review lane that
    # cannot mutate the tree cannot corrupt the thing it is judging.
    [switch]$AllowEdits,

    # Free-text tag recorded in the receipt (e.g. the card id).
    [string]$Card = '',

    # Backstop against a runaway lane. Claude only (codex exec has no equivalent).
    # 0 disables the cap. Measured 2026-09-03: real lanes used 13-21 turns, so 40 is a
    # runaway guard, NOT the spend control - that is -DenyBulkReads below.
    # Updated 2026-09-10: raised from 40 to 65 to prevent mid-work cutoffs (lanes executed 41 turns).
    [int]$MaxTurns = 65,

    # Optional per-process override; never changes the user's provider settings.
    [ValidateSet('', 'low', 'medium', 'high')]
    [string]$ReasoningEffort = '',

    # LANE-MODEL-CURRENCY-1: an explicit escape hatch that bypasses the normal model
    # resolution (a claude alias floating with the CLI, or a codex tier resolved at
    # launch from the current models cache) and launches this EXACT model id instead.
    # Recorded in the receipt as `pinnedByOverride` so a reader can never mistake an
    # overridden run for the fleet's own currency-preserving resolution.
    [string]$ModelOverride = '',

    # Let the lane read the bulk coordination files. OFF by default.
    # MEASURED 2026-09-03: three unattended fable lanes cost USD 22-25 EACH, every one
    # burning ~970,000 cache-creation tokens - almost exactly the 1.6 MB coordination
    # surface. Invoke-Workstream.ps1 already reads that bulk in PowerShell and inlines
    # the facts into a 4-7 KB brief, so a lane re-reading it pays full price for context
    # it was already given. A compact brief bounds the PROMPT; it does not bound the
    # READING, and nothing here did until now.
    [switch]$AllowBulkReads,

    # 0.1: the explicit tool allowlist an editing lane is granted. REQUIRED with
    # -AllowEdits; 'ALL' is never accepted (allowlist-required). Comma-separated,
    # passed straight through to claude's --allowedTools.
    [string]$AllowedTools = '',

    # 0.1: an extra directory the lane may read beyond -WorkDir (e.g. board
    # coordination paths an editing lane needs without a full -AllowBulkReads
    # grant). Optional; claude engine only (--add-dir).
    [string]$ExtraReadDir = '',

    # Disk hygiene (2026-09-14): when the lane exits, retire -WorkDir if it is a linked
    # worktree that passes the SAFE gate in Retire-LaneWorktree.ps1; otherwise keep it.
    # Either way the receipt carries `worktreeDisposition` saying which and why.
    # Never applies to the main checkout, and never deletes a branch ref.
    [switch]$RetireWorktree,

    # Disk hygiene (2026-10-03): the gate above runs at lane exit, BEFORE this lane's PR merges, so
    # it always answers `unmerged` and nothing asks again after the merge; lane worktrees piled up
    # at ~10 GiB/day. So every lane exit also re-asks the SAME gate (Invoke-SweepMergedLaneWorktrees)
    # about every OTHER linked worktree under -WorktreeSweepRoot. ON BY DEFAULT; -NoWorktreeSweep
    # (or a -WorktreeSweepRoot inside a test's tmp dir) opts out. The outcome is the receipt's
    # `worktreeSweep`; it can never throw or block the receipt.
    [string]$WorktreeSweepRoot = 'C:\mlvtmp',
    [switch]$NoWorktreeSweep,

    # Lane scratch. The child's TEMP/TMP point at <ScratchRoot>\<lane>-NNN, never bare
    # %TEMP% (which every project on this box shares). C:\mlvtmp is a DiskGuard-registered
    # MLV root. The run's own scratch dir is removed when the lane exits unless -KeepScratch;
    # its size is recorded in the receipt either way.
    # LANE-HOOK-DENY-RECURRENCE-1: when -ScratchRoot is NOT passed, the run's scratch dir goes under
    # <WorkDir>\.claude-state\ls\<8-hex run hash> instead (short on purpose: a longer TEMP breaks git in pytest
    # tmp_path repos at MAX_PATH). The harness names TEMP as the lane's scratchpad, and
    # tools\hooks\mlv-never-authorized.py NA-7 admits writes under only the hook's own worktree and the
    # board, so every scratchpad write under this shared root was denied. .claude-state/ is git-ignored on
    # every branch and pruned by the repo's own tree walks. The value below stays the shared root that
    # Remove-LaneBulkScratch.ps1 refuses to touch. -ScratchRoot <dir> overrides; -ScratchRoot '' turns it off.
    [string]$ScratchRoot = 'C:\mlvtmp\lane-scratch',
    # LANE-RECEIPT-SCRATCH-CLEANUP-1: bulk scratch a lane creates OUTSIDE -ScratchRoot (asm, shadow-build,
    # probe dirs) is listed one absolute path per line in <RunDir>\scratch-paths.txt, normally through
    # Register-LaneBulkScratch.ps1 (the child gets MLV_LANE_RUN_DIR and MLV_LANE_SCRATCH_MANIFEST).
    # When the lane exits, each path strictly inside -BulkScratchRoot has
    # its small text files copied to <RunDir>\scratch-receipts and is removed, unless -KeepBulkScratch.
    # Hard refusals and the receipt's `bulkScratch` field: Remove-LaneBulkScratch.ps1. Fail open.
    [string]$BulkScratchRoot = 'C:\mlvtmp',
    [switch]$KeepBulkScratch,
    # CODEX-KEY-PRIVATE-PIN-1: root of the private codex installs a read-only codex lane may run
    # (one npm --prefix install per version, <CodexPinRoot>\<version>, written only by
    # Promote-CodexPin.ps1). Which version is chosen by the tracked codex-pin.json beside this
    # script, never by this parameter, PATH or env. See Resolve-CodexExe.
    [string]$CodexPinRoot = 'C:\mlvtmp\codex-pin',
    # Set only by Invoke-Workstream.ps1, which has already written the 'reserved' row for this
    # launch. This lane then writes a 'linked' row naming its receipt instead of a second
    # 'reserved' row, so the product-ratio guard counts the launch once.
    [string]$DispatchReservationId = '',
    # VISUAL-JUDGE-TERRA-LANE-1: image files attached to the initial prompt (`codex exec -i <FILE>`, from
    # `codex exec --help` on the pinned codex 0.160.1). CODEX ENGINE ONLY: a claude lane given any path
    # fails closed with the typed error image-paths-codex-only before a run dir or receipt exists.
    # Each path must exist and be a .png or .jpg; the receipt's `imagePaths` lists path, sha256 and bytes.
    [string[]]$ImagePaths = @(),
    [switch]$KeepScratch
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# ---------------------------------------------------------------- prompt + hub-host local-playback gate
if (-not $Prompt -and -not $PromptFile) { throw 'Supply -Prompt or -PromptFile.' }
if ($PromptFile) {
    if (-not (Test-Path -LiteralPath $PromptFile)) { throw "PromptFile not found: $PromptFile" }
    $Prompt = Get-Content -LiteralPath $PromptFile -Raw
}
# LANE-PROMPT-ENV-DIRECT-DISPATCH-1: the ABSOLUTE path of the exact file read above, for the child's MLV_LANE_PROMPT (set at $psi below). The child's
# working directory is -WorkDir, so a relative -PromptFile would not resolve there. $null when the prompt came inline (-Prompt).
$LanePromptPath = if ($PromptFile) { (Resolve-Path -LiteralPath $PromptFile).Path } else { $null }

# HUB-VM-NO-LOCAL-PLAYBACK-1 (owner objection 2026-10-11): no lane on the hub VM (Virtual-Ten, a guest on Ultra-Magnus) is told to run MLVApp playback
# locally -- playback, performance AND exactness, is a venue job. The prompt is linted before any process, run dir or receipt exists, so a prompt that
# says "run it where a GUI desktop session and the clip exist" never starts a lane there. The same lint runs in dispatch-perf-lane.ps1 (producer prompts).
# It sits ahead of every Windows-only path below (the %APPDATA% launcher paths, the job object), so the refusal reads only this script's own folder,
# the tracked host list and the host name on every OS. A missing lint (or host list) refuses every lane: without it the host cannot be checked.
$localPlaybackLint = Join-Path $PSScriptRoot 'lane-local-playback-lint.ps1'
if (-not (Test-Path -LiteralPath $localPlaybackLint -PathType Leaf)) {
    throw "local-playback-lint-missing: HUB_VM_LOCAL_PLAYBACK_REFUSED -- $localPlaybackLint is missing, so the hub-host local-playback check cannot run; refusing the lane (fail closed)"
}
. $localPlaybackLint
if (Test-HubHost) {
    $localPlaybackFindings = @(Get-LocalPlaybackPromptFindings -Text $Prompt)
    if ($localPlaybackFindings.Count -gt 0) {
        throw ("local-playback-prompt-refused: HUB_VM_LOCAL_PLAYBACK_REFUSED -- this host is the hub VM; the prompt tells the lane to run MLVApp playback locally " +
               "(playback runs only as a venue job through the tracked chain): " + (($localPlaybackFindings | Select-Object -First 3) -join " | "))
    }
}

# LANE-CHILD-LOADER-DIALOG-ON-OWNER-DESKTOP-1: a child that cannot load a DLL (or crashes, or hits an empty drive) raises a modal Windows System Error
# box on the owner's desktop, and the child waits on a click nobody makes. A child inherits this process's error mode, so set it before ANY child,
# version probe or MCP enumeration below starts. It sits AFTER the HUB-VM gate above because a refused prompt starts nothing, and on Windows PowerShell
# 5.1 this block's Add-Type can start csc.exe. Same flag set as tools/testing/run-windows-test.ps1: SEM_FAILCRITICALERRORS 0x0001 |
# SEM_NOGPFAULTERRORBOX 0x0002 | SEM_NOOPENFILEERRORBOX 0x8000. 0x0002 stays: the crash box is the thing that hangs a headless lane, and the lane still
# sees the crash as the child's exit code (e.g. 0xC0000005). 0x0002 also suppresses Windows Error Reporting, not only the box, so a crash under a lane
# leaves no WER report and no LocalDumps dump. OR-ed onto the current mode, never a replacement. Fail open with a warning. The platform check sits beside
# $env:OS because a process started with a scrubbed environment has no OS variable, and it would skip this block without a warning.
# test_coordination_guardrails.py extracts this block between the two markers and runs it, and pins gate, then block, then first launch.
# LANE-CHILD-ERROR-MODE-BEGIN
if ($env:OS -eq 'Windows_NT' -or [Environment]::OSVersion.Platform -eq 'Win32NT') {
    try {
        if (-not ('LaneChildErrorMode' -as [type])) {
            Add-Type -TypeDefinition 'using System; using System.Runtime.InteropServices; public static class LaneChildErrorMode { [DllImport("kernel32.dll")] public static extern uint GetErrorMode(); [DllImport("kernel32.dll")] public static extern uint SetErrorMode(uint uMode); }'
        }
        [void][LaneChildErrorMode]::SetErrorMode([LaneChildErrorMode]::GetErrorMode() -bor 0x8003)
    }
    catch { Write-Warning "LANE_CHILD_ERROR_MODE_NOT_SET: $($_.Exception.Message) -- a child that cannot load a DLL may raise a dialog on the desktop" }
}
# LANE-CHILD-ERROR-MODE-END

# ---------------------------------------------------------------- lane table
# Engine, model and effort per lane. This table IS the topology; there is no
# other place a lane's model is decided, so a lane cannot silently drift onto
# the wrong tier the way a registry field could.
#
# LANE-MODEL-CURRENCY-1 (owner ruling 2026-09-26: always the latest model per tier, at
# HIGH effort -- never max/xhigh): no row here names a pinned model id. A claude-engine
# row's `model` is a CLI ALIAS ('opus'/'sonnet'/'fable') -- the alias floats with the
# claude CLI itself (verified 2026-09-26: `--model opus` resolved to canonicalModel
# `claude-opus-5-5`, `--model fable` to `claude-fable-5-1`), so a superseded pinned id
# (`claude-opus-5`, `claude-fable-5`, ...) can never sit here going stale. A codex-engine
# row's `tier` is resolved to the current highest-version slug AT LAUNCH by
# Resolve-CodexModelTier (below), which reads live from ~/.codex/models_cache.json --
# Codex has no floating alias, so this is the equivalent resolution step. Every effort is
# 'high': the owner's ruling is high for every lane, sonnet included, never max/xhigh.
#
# MODEL-POSTURE-R16-1 (owner directive 2026-10-12, hub ruling): the `role` strings below name the
# RULED DUTIES; the engine/model/tier/effort columns are unchanged.
#   opus   -- orchestrator; owns design + implementation plans with sol; implements only hard or
#             diagnosis rounds; review key B unless it implemented the PR (then fable).
#   sonnet -- default implementer (83 % DONE at USD 1.37 vs opus 48 % at USD 7.97).
#   fable  -- planning/guidance lane; fallback review key B (the no-self-review stand-in for opus).
#   sol    -- review key A (found 51 blockers fable missed vs 1 the other way, 191 paired reviews)
#             and co-planner with opus.
#   luna   -- breadth recon.
#   astra  -- optional diversity seat (MODEL-POSTURE-2026-10-22, bus R19.1): never a default, never a
#             gate, never the only Codex seat a procedure waits for; a round using it records
#             `astra: diversity`. Design-pass and arbiter duties go to the sol tier. Never xhigh.
$LANES = @{
    opus   = @{ engine = 'claude'; model = 'opus';   effort = 'high'; role = 'orchestrator-design-planner-review-key-b' }
    sonnet = @{ engine = 'claude'; model = 'sonnet'; effort = 'high'; role = 'default-implementer' }
    fable  = @{ engine = 'claude'; model = 'fable';  effort = 'high'; role = 'planning-guidance-fallback-key-b' }
    sol    = @{ engine = 'codex';  tier = 'sol';     effort = 'high'; role = 'review-key-a-co-planner' }
    luna   = @{ engine = 'codex';  tier = 'luna';    effort = 'high'; role = 'breadth-recon' }
    # LEGACY LABEL: the astra role string below is kept verbatim for receipt compatibility (a
    # guardrail test pins it). It is a machine-readable label, NOT current routing authority; the
    # posture is the comment block above (optional diversity seat; design/arbiter duties -> sol).
    astra  = @{ engine = 'codex';  tier = 'astra';   effort = 'high'; role = 'tie-breaker-design-arbiter' }
    # VISUAL-JUDGE-TERRA-LANE-1 (owner directive 2026-10-31): terra is the visual-judge seat -- it reads image
    # strips (-ImagePaths) and answers a JSON verdict. Read-only like every codex row (codex-lane-never-edits),
    # high effort, tier resolved at launch to the highest listed gpt-<ver>-terra slug.
    terra  = @{ engine = 'codex';  tier = 'terra';   effort = 'high'; role = 'visual-judge' }
    helium   = @{ engine = 'agy';    model = 'gemini-helium-high';     effort = 'high'; role = 'adversarial-diversity-helium' }
    neon     = @{ engine = 'agy';    model = 'gemini-4-neon-high';     effort = 'high'; role = 'adversarial-diversity-neon' }
    carbon   = @{ engine = 'agy';    model = 'gemini-4-carbon-high';   effort = 'high'; role = 'adversarial-diversity-carbon' }
}

# Absolute launcher paths. NEITHER is on the Git Bash PATH on this host, and a
# bare name resolves differently per shell - measured 2026-08-29.
$CLAUDE_EXE = Join-Path $env:APPDATA 'npm\claude.cmd'
$CODEX_EXE  = Join-Path $env:APPDATA 'npm\codex.cmd'
$AGY_EXE    = Join-Path $env:LOCALAPPDATA 'agy\bin\agy.exe'

# LANE-MODEL-CURRENCY-1 round 2 (sol blocker 1): the REAL absolute launcher paths, named and
# computed separately from $CLAUDE_EXE/$CODEX_EXE above so the effort-must-be-high enforcement
# below can tell an actual CLI launch apart from the containment fixture, which reaches this
# launcher ONLY by text-replacing the two exact lines above with a disposable shim path
# (tests/coordination/test_lane_containment.py's prepare()). That substitution can never touch
# these two lines -- different text, never matched by the fixture's literal string replace -- so
# $REAL_CLAUDE_EXE/$REAL_CODEX_EXE always hold the genuine npm-cmd path even inside a
# fixture-patched copy of this script, and a launch whose $CLAUDE_EXE/$CODEX_EXE no longer equals
# its own $REAL_* twin is thereby proven incapable of ever reaching the real CLI.
$REAL_CLAUDE_EXE = Join-Path $env:APPDATA 'npm\claude.cmd'
$REAL_CODEX_EXE  = Join-Path $env:APPDATA 'npm\codex.cmd'
$REAL_AGY_EXE    = Join-Path $env:LOCALAPPDATA 'agy\bin\agy.exe'

# LANE-NO-BACKGROUND-END-TURN-1 round 13 (hub ruling): rounds 8-12 each closed one hole in
# proving that whichever bash.exe/powershell.exe this launcher self-tested was the SAME
# executable Claude Code's own, undocumented shell auto-detection would spawn for a SHELL-FORM
# `--settings` hook command (a bare `command` string with no `args` field) -- a WSL launcher
# stub on PATH, a second Git Bash reachable only via PATH, an inherited
# `CLAUDE_CODE_GIT_BASH_PATH`. The vendor docs name the exit directly (code.claude.com/docs/en/
# hooks, "Exec form and shell form", fetched 2026-09-22; full quote in this round's summary.md):
# "Shell form runs when `args` is absent. The `command` string is passed to a shell... Exec form
# runs when `args` is present. Claude Code resolves `command` as an executable... and spawns it
# directly with `args` as the argument vector. There is no shell." EXEC FORM has no shell to
# resolve, classify, or enumerate candidates for -- so `Resolve-LaneExecutableAllCandidates`, the
# Git Bash and PowerShell resolvers, the per-shell-kind self-test loop, and the
# `MLV_GIT_BASH`/`MLV_LANE_POWERSHELL_EXE` overrides are DELETED, not disabled. See
# docs/lane-containment.md for the full removal rationale.
#
# What still needs resolving: the INTERPRETER (`command` in exec form still names an executable
# this launcher chooses). Resolved the same way rounds 9-10 established, for the reason they
# measured directly against hosted CI (run 35758428267, job 106850299120, 2026-09-22: a pinned
# per-user $PYTHON_EXE broke the runner, a resolved one does not) -- an explicit override env var
# (deterministic, test/operator use only), then curated known install locations, then PATH as a
# last resort. Known-locations-before-PATH guards against the same class of hazard the WSL stub
# was for bash (a PATH-shadowing shim that exists but does not run a real interpreter), even
# though no such Python shim has actually been measured on this host.
function Resolve-LaneExecutable {
    param(
        [Parameter(Mandatory = $true)][string]$OverrideEnvName,
        [Parameter(Mandatory = $true)][string[]]$KnownLocations,
        [Parameter(Mandatory = $true)][string[]]$PathCommandNames
    )
    $override = [Environment]::GetEnvironmentVariable($OverrideEnvName)
    if ($override) {
        # An explicit override is AUTHORITATIVE: it does not fall through to known locations or
        # PATH even when the named path does not exist. A "force unresolvable" test (or an
        # operator ruling out a specific broken install) would not be deterministic if a real
        # known-location/PATH hit could silently rescue a deliberately-wrong override.
        if (Test-Path -LiteralPath $override -PathType Leaf) {
            return [pscustomobject]@{ Path = $override; Source = "override:$OverrideEnvName" }
        }
        return [pscustomobject]@{ Path = $null; Source = "override:$OverrideEnvName=$override (not found)" }
    }
    foreach ($loc in $KnownLocations) {
        if (Test-Path -LiteralPath $loc -PathType Leaf) {
            return [pscustomobject]@{ Path = $loc; Source = "known-location:$loc" }
        }
    }
    foreach ($name in $PathCommandNames) {
        $cmd = Get-Command -Name $name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($cmd -and (Test-Path -LiteralPath $cmd.Source -PathType Leaf)) {
            return [pscustomobject]@{ Path = $cmd.Source; Source = "PATH:$name" }
        }
    }
    return [pscustomobject]@{ Path = $null; Source = 'unresolved (checked override, known locations, PATH)' }
}

$PYTHON_EXE_RESOLUTION = Resolve-LaneExecutable -OverrideEnvName 'MLV_LANE_PYTHON_EXE' `
    -PathCommandNames @('python.exe', 'python3.exe') `
    -KnownLocations @('C:/Users/obabalola/AppData/Local/Python/bin/python.exe')
$PYTHON_EXE = $PYTHON_EXE_RESOLUTION.Path
$LANE_NO_BACKGROUND_HOOK = Join-Path $PSScriptRoot 'lane-no-background.py'
$RESOLVE_CODEX_TIER_SCRIPT = Join-Path $PSScriptRoot 'resolve-codex-tier.py'

# LANE-MODEL-CURRENCY-1: resolves a codex-engine lane's TIER (e.g. 'sol') to the current
# highest-version slug via resolve-codex-tier.py, which reads live from
# ~/.codex/models_cache.json (overridable for tests via MLV_CODEX_MODELS_CACHE). FAILS
# CLOSED -- throws, never returns a guess -- when the interpreter is unresolved, the
# script cannot be invoked, its output does not parse, or it reports "ok": false (no
# cache, or no exact tier match). The caller's own top-level try/catch turns that throw
# into a well-formed 'failed' receipt naming this exact reason, the same pattern the
# background-gate self-test above already uses.
function Resolve-CodexModelTier {
    param(
        [Parameter(Mandatory = $true)][string]$Tier,
        [Parameter(Mandatory = $true)][string]$PythonExe
    )
    $resolverArgs = @($RESOLVE_CODEX_TIER_SCRIPT, '--tier', $Tier)
    if ($env:MLV_CODEX_MODELS_CACHE) { $resolverArgs += @('--cache', $env:MLV_CODEX_MODELS_CACHE) }
    try {
        $resolverOutput = & $PythonExe @resolverArgs 2>&1
        $resolverExit = $LASTEXITCODE
    } catch {
        throw "codex-tier-resolution-failed: interpreter invocation threw for tier '$Tier': $($_.Exception.Message)"
    }
    $resolverOutputText = ($resolverOutput -join "`n")
    try {
        $resolverParsed = $resolverOutputText | ConvertFrom-Json
    } catch {
        throw "codex-tier-resolution-failed: unparseable resolver output for tier '$Tier' (exit $resolverExit): $resolverOutputText"
    }
    # CODEX-RESOLVER-UNTYPED-EDGE-1 (fable hardening): the ok-check and error extraction live
    # INSIDE this try, and use the `.PSObject.Properties[name]` INDEXER -- never bare dot access
    # (`$resolverParsed.ok`, which throws PropertyNotFoundException under this file's own
    # `Set-StrictMode -Version Latest` when the resolver emits valid JSON that simply lacks an
    # `ok` key, e.g. a corrupted resolve-codex-tier.py) and never `.PSObject.Properties.Name
    # -contains name` (which throws enumerating an EMPTY PSMemberInfoCollection, e.g. `{}` -- the
    # exact hazard this file's own modelUsage comment above already documents and works around).
    # Both degenerate shapes now fail closed through the SAME typed 'codex-tier-resolution-failed'
    # token as an ordinary ok:false result, instead of leaking a raw StrictMode exception message.
    try {
        $okProp = $resolverParsed.PSObject.Properties['ok']
        $resolverOk = ($null -ne $okProp) -and [bool]$okProp.Value
        if ($resolverExit -ne 0 -or -not $resolverOk) {
            $errorProp = $resolverParsed.PSObject.Properties['error']
            $resolverError = if ($null -ne $errorProp) { $errorProp.Value } else { 'unknown' }
            throw "codex-tier-resolution-failed: tier '$Tier' did not resolve: $resolverError"
        }
    } catch {
        if ($_.Exception.Message -like 'codex-tier-resolution-failed:*') { throw }
        throw "codex-tier-resolution-failed: tier '$Tier' produced a malformed resolver result: $($_.Exception.Message)"
    }
    # MODEL-POSTURE-R16-1: the resolver also reports the catalogue's own fetched_at, so the
    # receipt can show how old the model list was when this lane's model was chosen. A resolver
    # that predates the field leaves it $null (recorded as such, never invented).
    $fetchedAtProp = $resolverParsed.PSObject.Properties['fetchedAt']
    $clientVersionProp = $resolverParsed.PSObject.Properties['clientVersion']
    return [pscustomobject]@{
        Model         = [string]$resolverParsed.resolvedModel
        FetchedAt     = if ($null -ne $fetchedAtProp) { [string]$fetchedAtProp.Value } else { $null }
        ClientVersion = if ($null -ne $clientVersionProp -and $null -ne $clientVersionProp.Value) { [string]$clientVersionProp.Value } else { $null }
    }
}

# CODEX-KEY-MCP-ESCAPE-1 (HUB RULING wf_d36c1040-11d): MCP servers (node_repl, agent_bridge, ...)
# run OUTSIDE the codex sandbox, so a read-only codex lane whose shell was broken fell back to
# them and routed around the sandbox entirely. Returns the per-call -c overrides that disable
# every MCP server for ONE codex exec. Measured on codex-cli 0.160.1: features.plugins=false
# drops plugin-provided servers (cua_repl, codex_app), features.apps=false drops the codex_apps
# connector (absent from `codex mcp list`), and each server still listed under plugins=false is
# a config.toml server that accepts mcp_servers.<name>.enabled=false (a plugin server named that
# way fails "invalid transport", hence the plugins=false listing). The names are read from
# `codex mcp list --json` at call time -- never a hard-coded list -- and the launch FAILS CLOSED
# (throws 'codex-mcp-list-unreadable') when that list cannot be read. Bounded by $TimeoutMs.
$CODEX_MCP_DISABLED_FEATURES = @('plugins', 'apps')
# MCP-LIST-STREAM-BOUND-1: per-stream cap on what the list probe will read, in decoded characters.
# `codex mcp list --json` is one small object per configured server (a few KB); 1 MiB sits ~2 orders
# of magnitude above any real list yet keeps a runaway stream's memory bounded.
$CODEX_MCP_LIST_STREAM_CAP_CHARS = 1048576
function Get-CodexMcpDisableArgs {
    param(
        # r12 (ADVISORY A3 on c4f381a7, CI run 41644166247): the RESOLVED launch (Resolve-CodexShimLaunch), never the raw shim, so an
        # unsupported shim is refused before this probe and the probe never runs the shim through cmd.exe.
        [Parameter(Mandatory = $true)]$CodexLaunch,
        [Parameter(Mandatory = $true)][string]$WorkDir,
        [Parameter(Mandatory = $true)][int]$TimeoutMs
    )
    $featureArgs = @()
    foreach ($f in $CODEX_MCP_DISABLED_FEATURES) { $featureArgs += @('-c', "features.$f=false") }
    $listPsi = [System.Diagnostics.ProcessStartInfo]::new()
    $listPsi.WorkingDirectory = $WorkDir
    $listPsi.UseShellExecute = $false
    $listPsi.CreateNoWindow = $true
    $listPsi.RedirectStandardInput = $true
    $listPsi.RedirectStandardOutput = $true
    $listPsi.RedirectStandardError = $true
    try {
        # MCP-LIST-STREAM-BOUND-1: ONE shared deadline from the probe start covers the exit wait AND
        # the stream drain (the drain gets what is LEFT of $TimeoutMs, never a fresh timeout, and the
        # budget itself is not shrunk to make room for it). A descendant that keeps the redirected
        # pipe open after the wrapper exits can no longer block the launch in an unbounded
        # `.Result`, and each stream is capped as it arrives; overflow refuses, never truncates.
        $probeBudgetMs = [math]::Max(1, $TimeoutMs)
        $probeSw = [System.Diagnostics.Stopwatch]::StartNew()
        Set-CodexLaunchStartInfo -Psi $listPsi -Launch $CodexLaunch -Argv @('mcp', 'list', '--json', '-c', 'features.plugins=false')
        if ($probeSw.ElapsedMilliseconds -ge $probeBudgetMs) { throw [TimeoutException]::new('launch-budget-exhausted') }
        $listProc = [System.Diagnostics.Process]::Start($listPsi)
        $listProc.StandardInput.Close()
        $pipes = @(
            @{ Name = 'stdout'; Reader = $listProc.StandardOutput; Task = $null; Eof = $false; Buf = [char[]]::new(4096); Text = [System.Text.StringBuilder]::new() },
            @{ Name = 'stderr'; Reader = $listProc.StandardError; Task = $null; Eof = $false; Buf = [char[]]::new(4096); Text = [System.Text.StringBuilder]::new() }
        )
        while ($true) {
            foreach ($pipe in $pipes) {
                if ($pipe.Eof) { continue }
                if ($null -ne $pipe.Task -and $pipe.Task.IsCompleted) {
                    $got = $pipe.Task.Result
                    $pipe.Task = $null
                    if ($got -le 0) { $pipe.Eof = $true; continue }
                    if ($pipe.Text.Length + $got -gt $CODEX_MCP_LIST_STREAM_CAP_CHARS) {
                        try { $listProc.Kill($true) } catch { }
                        throw "codex-mcp-list-unreadable: 'codex mcp list --json' $($pipe.Name) exceeded the $CODEX_MCP_LIST_STREAM_CAP_CHARS character cap"
                    }
                    [void]$pipe.Text.Append($pipe.Buf, 0, $got)
                }
                if (-not $pipe.Eof -and $null -eq $pipe.Task) { $pipe.Task = $pipe.Reader.ReadAsync($pipe.Buf, 0, $pipe.Buf.Length) }
            }
            $listExited = $listProc.HasExited
            if ($listExited -and $pipes[0].Eof -and $pipes[1].Eof) { break }
            if ($probeSw.ElapsedMilliseconds -ge $probeBudgetMs) {
                if (-not $listExited) {
                    try { $listProc.Kill($true) } catch { }
                    throw "codex-mcp-list-unreadable: 'codex mcp list --json' did not exit within $TimeoutMs ms"
                }
                throw "codex-mcp-list-unreadable: output streams did not close within $TimeoutMs ms (a descendant may hold the pipe)"
            }
            $pending = @($pipes | Where-Object { -not $_.Eof -and $null -ne $_.Task } | ForEach-Object { $_.Task })
            $napMs = [int][math]::Max(1, [math]::Min(25, $probeBudgetMs - $probeSw.ElapsedMilliseconds))
            if ($pending.Count -gt 0) { [void][System.Threading.Tasks.Task]::WaitAny([System.Threading.Tasks.Task[]]$pending, $napMs) }
            else { Start-Sleep -Milliseconds $napMs }
        }
        $listProc.WaitForExit()
        $listExit = $listProc.ExitCode
        $listText = $pipes[0].Text.ToString()
        $listErrText = $pipes[1].Text.ToString()
    } catch {
        if ($_.Exception -is [TimeoutException]) { throw }
        if ($_.Exception.Message -like 'codex-mcp-list-unreadable:*' -or $_.Exception.Message -like 'codex-shim-*' -or $_.Exception.Message -like 'codex-args-too-long:*') { throw }
        throw "codex-mcp-list-unreadable: could not run 'codex mcp list --json': $($_.Exception.Message)"
    }
    if ($listExit -ne 0) {
        throw "codex-mcp-list-unreadable: 'codex mcp list --json' exited $listExit`: $listErrText $listText"
    }
    try {
        $listed = ConvertFrom-Json -InputObject $listText -NoEnumerate
    } catch {
        throw "codex-mcp-list-unreadable: unparseable 'codex mcp list --json' output: $listText"
    }
    if ($listed -isnot [array]) {
        throw "codex-mcp-list-unreadable: 'codex mcp list --json' did not return a JSON array: $listText"
    }
    $names = @()
    foreach ($server in $listed) {
        $nameProp = if ($null -ne $server) { $server.PSObject.Properties['name'] } else { $null }
        $name = if ($null -ne $nameProp) { [string]$nameProp.Value } else { '' }
        # A name outside [A-Za-z0-9_-] cannot be addressed as a bare dotted -c key, so it could
        # not be disabled -- refuse rather than launch with that server still live.
        if ($name -notmatch '^[A-Za-z0-9_-]+$') {
            throw "codex-mcp-list-unreadable: MCP server entry without a usable name: $($server | ConvertTo-Json -Compress -Depth 3)"
        }
        $names += $name
    }
    $serverArgs = @()
    foreach ($n in $names) { $serverArgs += @('-c', "mcp_servers.$n.enabled=false") }
    return [pscustomobject]@{ Args = @($featureArgs + $serverArgs); Servers = @($names) }
}

# CODEX-KEY-PRIVATE-PIN-1 (queued 2026-10-09T01:40:00Z after the codex 0.162 EXEC_BLIND incident):
# read-only codex lanes (review keys) ran the SHARED global npm codex above, which CLI-Currency
# reinstalls every ~6 h and other projects hold open -- so a key could change binary between
# rounds, npm could race EBUSY, and no receipt named the binary a verdict ran on. A read-only lane
# now runs a PRIVATE install pinned by the tracked codex-pin.json beside this script:
#   exe = <CodexPinRoot>\<pin.version>\node_modules\.bin\codex.cmd   (derived, never hand-typed)
# used only when the pin file parses, its version is a plain semver, that exe exists, and its own
# `--version` reports the pinned version. Otherwise the lane falls back to the global codex with
# ONE logged line naming why: PIN_ABSENT | PIN_INVALID | PIN_EXE_MISSING | PIN_VERSION_MISMATCH.
# Two further states never consult the pin: PIN_NOT_APPLICABLE (a producer lane, -AllowEdits:
# promotion only measures the read-only sandbox, and producers carry no verdict) and
# PIN_SKIPPED_EXE_OVERRIDDEN ($CODEX_EXE no longer equals $REAL_CODEX_EXE, i.e. the containment
# fixture's shim swap -- a patched launcher must stay provably unable to reach a real CLI, so it
# never promotes itself onto a pinned one). Never throws; the caller stamps the result into the
# receipt as `codexExe`. Promote-CodexPin.ps1 derives the same exe path from the same rule.
$CODEX_PIN_FILE = Join-Path $PSScriptRoot 'codex-pin.json'
$CODEX_PIN_EXE_RELATIVE = 'node_modules\.bin\codex.cmd'
$CODEX_PIN_VERSION_PATTERN = '^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?$'
$CODEX_PIN_WINDOWS_SANDBOXES = @('elevated', 'unelevated')

# `<exe> --version` -> the version string ('codex-cli 0.160.1' -> '0.160.1'), or $null on any
# failure (missing exe, non-zero exit, timeout, unparseable output). Bounded; never throws.
function Get-CodexCliVersion {
    param(
        [Parameter(Mandatory = $true)][string]$CodexExe,
        [int]$TimeoutMs = 15000
    )
    $outerShimDeadline = $script:CodexShimDeadline
    try {
        if (-not (Test-Path -LiteralPath $CodexExe -PathType Leaf)) { return $null }
        $vPsi = [System.Diagnostics.ProcessStartInfo]::new()
        # r12 (ADVISORY A3 on c4f381a7): the probe runs the RESOLVED launch, so an unsupported shim is never run (it answers $null here and
        # the lane refuses it, typed, at its own resolution); the shim is re-hashed immediately before this Process.Start.
        # r12 fix iteration 1 (adversary A2 on 2d55c467): the shim reads count against the same $TimeoutMs as the process wait.
        $vSw = [System.Diagnostics.Stopwatch]::StartNew()
        $script:CodexShimDeadline = Get-CodexShimDeadline -Ms $TimeoutMs
        $vLaunch = Resolve-CodexShimLaunch -Exe $CodexExe
        $vPsi.UseShellExecute = $false
        $vPsi.CreateNoWindow = $true
        $vPsi.RedirectStandardInput = $true
        $vPsi.RedirectStandardOutput = $true
        $vPsi.RedirectStandardError = $true
        Set-CodexLaunchStartInfo -Psi $vPsi -Launch $vLaunch -Argv @('--version')
        $vLeftMs = [int]($TimeoutMs - $vSw.ElapsedMilliseconds)
        if ($vLeftMs -le 0) { return $null }
        $vProc = [System.Diagnostics.Process]::Start($vPsi)
        $vProc.StandardInput.Close()
        $vOut = $vProc.StandardOutput.ReadToEndAsync()
        $vErr = $vProc.StandardError.ReadToEndAsync()
        if (-not $vProc.WaitForExit($vLeftMs)) {
            try { $vProc.Kill($true) } catch { }
            return $null
        }
        $vProc.WaitForExit()
        if ($vProc.ExitCode -ne 0) { return $null }
        if ($vOut.Result -match '(?m)^codex-cli\s+(\S+)\s*$') { return $Matches[1] }
        return $null
    } catch {
        return $null
    } finally {
        # r14 (Dot B4): the narrowing lasts as long as this probe. Left in place, the lane's own deadline (Get-CodexShimDeadline keeps the earlier of the two) inherited this
        # probe's budget, and a later shim read inside a much longer lane budget ended in launch-budget-exhausted.
        $script:CodexShimDeadline = $outerShimDeadline
    }
}

function Resolve-CodexExe {
    param(
        [Parameter(Mandatory = $true)][string]$ConfiguredExe,
        [Parameter(Mandatory = $true)][string]$RealExe,
        [Parameter(Mandatory = $true)][bool]$ReadLane,
        [Parameter(Mandatory = $true)][string]$PinFile,
        [Parameter(Mandatory = $true)][string]$PinRoot
    )
    $r = [ordered]@{
        path = $ConfiguredExe; version = $null; pinState = $null; pinVersion = $null
        pinWindowsSandbox = $null; pinFile = $PinFile; detail = ''; probedModels = @()
    }
    $pinnedExe = $null
    if (-not $ReadLane) {
        $r.pinState = 'PIN_NOT_APPLICABLE'; $r.detail = 'producer lane (-AllowEdits) keeps the global codex'
    } elseif ($ConfiguredExe -ne $RealExe) {
        $r.pinState = 'PIN_SKIPPED_EXE_OVERRIDDEN'; $r.detail = "configured exe '$ConfiguredExe' is not the launcher's own '$RealExe'"
    } elseif (-not (Test-Path -LiteralPath $PinFile -PathType Leaf)) {
        $r.pinState = 'PIN_ABSENT'; $r.detail = "no pin file at $PinFile"
    } else {
        $pin = $null
        try { $pin = Get-Content -LiteralPath $PinFile -Raw | ConvertFrom-Json } catch { $pin = $null }
        $versionProp = if ($null -ne $pin -and $pin -is [System.Management.Automation.PSCustomObject]) { $pin.PSObject.Properties['version'] } else { $null }
        $sandboxProp = if ($null -ne $pin -and $pin -is [System.Management.Automation.PSCustomObject]) { $pin.PSObject.Properties['windowsSandbox'] } else { $null }
        $pinVersion = if ($null -ne $versionProp) { [string]$versionProp.Value } else { '' }
        $pinSandbox = if ($null -ne $sandboxProp) { [string]$sandboxProp.Value } else { '' }
        if ($pinVersion -notmatch $CODEX_PIN_VERSION_PATTERN) {
            $r.pinState = 'PIN_INVALID'; $r.detail = "pin file $PinFile has no plain semver 'version' (got '$pinVersion')"
        } elseif ($CODEX_PIN_WINDOWS_SANDBOXES -cnotcontains $pinSandbox) {
            # Case-exact (PR #339 r2): 'Elevated' would otherwise pass and be forwarded verbatim.
            $r.pinState = 'PIN_INVALID'; $r.detail = "pin file $PinFile 'windowsSandbox' must be one of $($CODEX_PIN_WINDOWS_SANDBOXES -join '|') (got '$pinSandbox')"
        } else {
            $r.pinVersion = $pinVersion
            # MODEL-POSTURE-R16-1: the model slugs Promote-CodexPin actually exec-probed on this
            # pinned version. Only plain strings count; an absent or malformed list is "none probed".
            $probedProp = $pin.PSObject.Properties['probedModels']
            if ($null -ne $probedProp -and $null -ne $probedProp.Value) {
                $r.probedModels = @($probedProp.Value | Where-Object { $_ -is [string] -and $_ })
            }
            # [IO.Path]::Combine, not Join-Path: Join-Path throws for a drive PowerShell does not
            # know, and this function must never throw.
            $candidate = [System.IO.Path]::Combine($PinRoot, $pinVersion, $CODEX_PIN_EXE_RELATIVE)
            if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) {
                $r.pinState = 'PIN_EXE_MISSING'; $r.detail = "pinned exe absent: $candidate"
            } else {
                $actual = Get-CodexCliVersion -CodexExe $candidate
                # Versions compare case-exactly; one that differs only in case is an invalid pin
                # (the promoter writes the exe's own spelling), not a different version.
                if ($null -ne $actual -and $actual -cne $pinVersion -and $actual -ieq $pinVersion) {
                    $r.pinState = 'PIN_INVALID'; $r.detail = "pin file $PinFile 'version' '$pinVersion' differs only in case from the pinned exe's '$actual'"
                } elseif ($actual -cne $pinVersion) {
                    $r.pinState = 'PIN_VERSION_MISMATCH'; $r.detail = "pinned exe $candidate reports '$actual', pin says '$pinVersion'"
                } else {
                    $pinnedExe = $candidate
                    $r.pinState = 'PINNED'; $r.path = $candidate; $r.version = $actual
                    $r.pinWindowsSandbox = $pinSandbox; $r.detail = "pinned codex $actual ($pinSandbox sandbox)"
                }
            }
        }
    }
    if ($null -eq $pinnedExe) { $r.version = Get-CodexCliVersion -CodexExe $ConfiguredExe }
    return $r
}

# MODEL-POSTURE-R16-1: true when the pinned CLI never exec-probed $Model. Case-exact, whole-slug
# match against the pin's probedModels; an empty list (a pin promoted before this field existed)
# probed nothing, so every model is unprobed and the lane runs on the global CLI until the pin is
# re-promoted. Pure; never throws.
function Test-PinModelUnprobed {
    param(
        [Parameter(Mandatory = $true)]$ExeStamp,
        [Parameter(Mandatory = $true)][string]$Model
    )
    return (@($ExeStamp.probedModels) -cnotcontains $Model)
}

# MODEL-POSTURE-R16-1: demote a PINNED stamp to the typed state PIN_MODEL_UNPROBED, pointing it at
# the global CLI. The stamp keeps pinVersion/probedModels so the receipt shows what the pin did
# cover; pinWindowsSandbox is cleared so the launch takes the same unelevated sandbox every other
# fallback takes.
function Set-CodexExeStampModelUnprobed {
    param(
        [Parameter(Mandatory = $true)]$ExeStamp,
        [Parameter(Mandatory = $true)][string]$Model,
        [Parameter(Mandatory = $true)][string]$GlobalExe
    )
    $probedText = if (@($ExeStamp.probedModels).Count -gt 0) { @($ExeStamp.probedModels) -join ', ' } else { 'none recorded' }
    $ExeStamp.pinState = 'PIN_MODEL_UNPROBED'
    $ExeStamp.detail = "resolved model '$Model' is not among the models pinned codex $($ExeStamp.pinVersion) probed ($probedText)"
    $ExeStamp.path = $GlobalExe
    $ExeStamp.version = Get-CodexCliVersion -CodexExe $GlobalExe
    $ExeStamp.pinWindowsSandbox = $null
}

# Every tool that either fans out to another agent (Agent, Task, Workflow, TaskCreate) or
# promises a LATER turn a headless lane cannot receive (Monitor, ScheduleWakeup, CronCreate,
# CronDelete, RemoteTrigger). ONE constant feeds the pre-reservation allowlist rejection, the
# --disallowedTools argv, and the receipt's authority.disallowedTools, so the enforcement
# points cannot drift apart the way sol PR #150 round 1 found them (rejection checked only
# Agent/Task while the deny list covered all seven). Round 3 (fable minor 1): Workflow spawns
# a background-orchestrated fan-out the launching lane cannot supervise, and TaskCreate is the
# same background-promise shape as ScheduleWakeup/CronCreate -- both belong beside the other
# six, not only in a caller's allowlist check.
$DENIED_TOOLS_DISPLAY = @('Agent', 'Task', 'Monitor', 'ScheduleWakeup', 'CronCreate', 'CronDelete', 'RemoteTrigger', 'Workflow', 'TaskCreate')
$DENIED_TOOLS = @($DENIED_TOOLS_DISPLAY | ForEach-Object { $_.ToLowerInvariant() })

# CODEX-UNELEVATED-OVERRIDE-ACK-1: a codex build that does not know the `windows.sandbox` key
# accepts `-c windows.sandbox="<mode>"` with exit 0 (sol, #329 r1, 0.162.0), prints a config
# warning to stderr and keeps running on its default sandbox. Returns the stderr line that says
# the key was ignored, else $null. The documented shape (sol-001.err.txt, #329 r1) is a header
#   warning: Codex is ignoring 1 unrecognized configuration setting. Check for typos ...
# followed by one indented line per key:   <source>: `<key>` is ignored.
# Only codex's own preamble is read: the scan stops at the first bare `codex` line (the
# assistant's first turn), because a transcript can quote the same block from a nested codex
# run, and the echoed prompt is skipped, because a prompt can quote it too. A build that drops
# the whole [windows] table may name the key `windows`, so that spelling matches as well.
# r2 (sol r1 blocker, fable r1 hardening): the echo is skipped BY POSITION, never by substring
# removal. codex 0.162.x prints the prompt verbatim right after its `user` marker line and
# before the warning block (sol-001.err.txt, #329 r1, lines 12-91 and 552-558), so exactly that
# span is cut once. r1's global .Replace(prompt, '') also erased every copy of the prompt text
# inside the genuine warning, so a prompt of `windows.sandbox`, `windows` or the warning block
# itself hid the evidence. When the echo is not at that position (no marker, or not verbatim),
# a line-aligned copy of the whole prompt is cut once, and only when it occurs at least twice:
# a single copy may be codex's own warning, and keeping it can only under-claim containment.
function Get-CodexIgnoredWindowsSandboxLine([string]$StderrText, [string]$Prompt) {
    if ([string]::IsNullOrEmpty($StderrText)) { return $null }
    $scan = $StderrText.Replace("`r`n", "`n")
    if (-not [string]::IsNullOrWhiteSpace($Prompt)) {
        $echo = $Prompt.Replace("`r`n", "`n").Trim()
        $cut = $null
        $marker = [regex]::Match($scan, '(?m)^user[ \t]*\n')
        if ($marker.Success) {
            $at = $marker.Index + $marker.Length
            while ($at -lt $scan.Length -and [char]::IsWhiteSpace($scan[$at])) { $at++ }
            if ($scan.Length - $at -ge $echo.Length -and [string]::CompareOrdinal($scan, $at, $echo, 0, $echo.Length) -eq 0) {
                $cut = @(($marker.Index + $marker.Length), ($at + $echo.Length - $marker.Index - $marker.Length))
            }
        }
        if ($null -eq $cut) {
            $copies = [regex]::Matches($scan, '(?m)^[ \t]*' + [regex]::Escape($echo) + '[ \t]*$')
            if ($copies.Count -ge 2) { $cut = @($copies[0].Index, $copies[0].Length) }
        }
        if ($null -ne $cut) { $scan = $scan.Remove($cut[0], $cut[1]) }
    }
    $inWarning = $false
    foreach ($line in ($scan -split '\r?\n')) {
        if ($line -match '^codex\s*$') { break }
        if ($line -match '^warning:') {
            $inWarning = $true
            if ($line -match 'windows\.sandbox' -and $line -match 'ignor|unrecognized|unknown') { return $line.Trim() }
            continue
        }
        if ($inWarning -and $line -match '^\s+\S') {
            if ($line -match '`windows(\.sandbox)?`' -and $line -match 'ignor|unrecognized|unknown') { return $line.Trim() }
            continue
        }
        $inWarning = $false
    }
    return $null
}

function Get-Sha256([string]$Text) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($Text)
        return ([BitConverter]::ToString($sha.ComputeHash($bytes)) -replace '-', '')
    } finally { $sha.Dispose() }
}

# LANE-NO-BACKGROUND-END-TURN-1 round 3 (sol minor / fable minor 2): a porcelain STATUS LINE
# (e.g. ' M tracked.txt') is the same text before and after a lane makes a SECOND edit to a
# file that was already dirty when the lane started -- the status code does not change, only
# the content does -- so round 2's line-text comparison could not see it. This returns a
# path -> content-identity map instead: the sha256 of `git diff HEAD -- <path>`, which changes
# whenever the path's actual content (staged or unstaged, relative to HEAD) changes, covering
# modify/add/delete uniformly. Callers compare this map's VALUES for a given key, not just key
# presence, so a further edit to an already-dirty path is visible even though the path was
# already in the map.
#
# Round 4 (sol minor / fable minor 3): round 3's parser read `git status --porcelain` (no -z)
# and stripped one leading/trailing '"' per path -- git's default quoting escapes a space with
# nothing (a space needs no quoting) but escapes non-ASCII bytes as C-style octal sequences
# ('\346\226\207...') and wraps the whole path in quotes when it does, so a tracked path with
# both a space AND a non-ASCII character round-tripped through Trim('"') as a still-escaped,
# not-actually-restored string that never matched the real on-disk path. `-z` asks git for
# NUL-separated records with quoting turned OFF entirely: each record is "XY <path>" for an
# ordinary change, or "XY <newpath>\0<origpath>\0" for a rename/copy (two NUL-separated fields,
# no " -> " text to parse). PowerShell's line-based capture of `&` output only ever splits on
# LF, never NUL, so the whole -z stream comes back as one string to split ourselves. `&`-captured
# output is also decoded using [Console]::OutputEncoding, which is not reliably UTF-8 in this
# script's redirected/non-interactive invocation -- measured: a non-ASCII byte in a path
# silently mis-decoded, so the returned path never matched the real on-disk path and the diff
# lookup below found nothing for it. Invoke-GitCaptureUtf8 routes through ProcessStartInfo with
# an explicit StandardOutputEncoding instead (the same mechanism this script already uses for
# provider child processes), which sidesteps console state entirely.
#
# Round 5 (sol minor 1 / fable minor 1): every caller used to receive plain '' on ANY failure --
# process-start failure, a stream-read exception, or (previously unchecked entirely) a non-zero
# git exit -- indistinguishable from '' being git's true, successful, empty output (e.g. `git
# status --porcelain` on a clean tree). A caller could not tell "git could not be asked" from
# "git answered: nothing is dirty", which is exactly the false-clean the dirty-no-commit check
# below exists to rule out. This now returns a result object every caller must check `.ok` on
# before touching `.stdout`; `.error` names WHERE the call failed, not git's raw stderr text (the
# receipt is not the place to surface arbitrary process output as if it were a diagnosis).
function Invoke-GitCaptureUtf8([string]$WorkDir, [string[]]$GitArgs) {
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = 'git'
    foreach ($a in (@('-C', $WorkDir) + $GitArgs)) { [void]$psi.ArgumentList.Add($a) }
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.StandardOutputEncoding = [System.Text.UTF8Encoding]::new($false)
    $psi.StandardErrorEncoding = [System.Text.UTF8Encoding]::new($false)
    try {
        $p = [System.Diagnostics.Process]::Start($psi)
    } catch {
        return [ordered]@{ ok = $false; stdout = $null; exitCode = $null; error = "git-start-failed: $($_.Exception.Message)" }
    }
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()
    $p.WaitForExit()
    try {
        $out = $outTask.GetAwaiter().GetResult()
    } catch {
        return [ordered]@{ ok = $false; stdout = $null; exitCode = $p.ExitCode; error = "git-read-failed: $($_.Exception.Message)" }
    }
    if ($p.ExitCode -ne 0) {
        $errText = try { $errTask.GetAwaiter().GetResult() } catch { '' }
        return [ordered]@{ ok = $false; stdout = $out; exitCode = $p.ExitCode; error = ("git-exit-{0}: {1}" -f $p.ExitCode, $errText).Trim() }
    }
    return [ordered]@{ ok = $true; stdout = $out; exitCode = 0; error = $null }
}

# Round 5 (sol minor 2): content identity of a dirty tracked path is now the git blob hash of the
# WORKING-TREE FILE ITSELF (`git hash-object`), not a hash of rendered `git diff` text. Diff
# rendering passes through config a caller does not control here (textconv filters, whitespace/
# rename-detection options), which can make two DIFFERENT on-disk contents render as the SAME
# diff text -- the opposite of what a content-identity check must guarantee. `hash-object`
# reports the identity of the bytes git would actually commit, with nothing interpretive between
# the file and the hash. A path absent from the working tree (deleted, or a rename's old path
# already consumed below) has no bytes to hash, so it gets a fixed 'DELETED' marker instead --
# distinct from any real hash-object output, so a delete can never collide with a real blob hash.
#
# Returns a result object, never a bare map: a git failure partway through (e.g. `status`
# succeeds but a later `hash-object` fails) must be visible to the caller as "this snapshot could
# not be taken" rather than silently returning whatever partial map had been built so far, which
# would read as "here is the complete truth" when it is not.
function Get-TrackedDirtyContentIdentity([string]$WorkDir) {
    $statusResult = Invoke-GitCaptureUtf8 -WorkDir $WorkDir -GitArgs @('status', '--porcelain=v1', '-z')
    if (-not $statusResult.ok) {
        return [ordered]@{ ok = $false; map = $null; reason = "git status failed: $($statusResult.error)" }
    }
    $raw = $statusResult.stdout
    if ([string]::IsNullOrEmpty($raw)) { return [ordered]@{ ok = $true; map = [ordered]@{}; reason = $null } }
    $fields = @($raw -split "`0" | Where-Object { $_ -ne '' })
    $map = [ordered]@{}
    $i = 0
    while ($i -lt $fields.Count) {
        $entry = $fields[$i]; $i++
        if ($entry.Length -lt 3) { continue }
        $statusCode = $entry.Substring(0, 2)
        $path = $entry.Substring(3)
        if ($statusCode[0] -eq 'R' -or $statusCode[0] -eq 'C') {
            # Rename/copy: $path (just read) is the NEW path -- the one that still exists
            # in the working tree and is what content identity keys on. The ORIGINAL path
            # is the NEXT NUL-separated field; consume it here so it is never mistaken for
            # a separate status entry of its own.
            if ($i -lt $fields.Count) { $i++ }
        }
        if ($statusCode -eq '??') { continue }
        $fullPath = Join-Path $WorkDir $path
        if (-not (Test-Path -LiteralPath $fullPath -PathType Leaf)) {
            $map[$path] = 'DELETED'
            continue
        }
        $hashResult = Invoke-GitCaptureUtf8 -WorkDir $WorkDir -GitArgs @('hash-object', '--', $path)
        if (-not $hashResult.ok) {
            return [ordered]@{ ok = $false; map = $null; reason = "git hash-object failed for '$path': $($hashResult.error)" }
        }
        $map[$path] = $hashResult.stdout.Trim()
    }
    return [ordered]@{ ok = $true; map = $map; reason = $null }
}

# LANE-RUNNER-IDLE-AFTER-CHILD-EXIT-1: a bounded drain of the child's redirected stdout/stderr. The caller starts
# `$proc.StandardOutput.BaseStream.CopyToAsync($buf)` (not ReadToEndAsync) so what has arrived so far is always in a
# MemoryStream. This waits at most $GraceMs for both copies to reach EOF; past that a descendant is holding a pipe open, so
# the read ends are disposed (the copies stop appending) and the bytes read so far are returned with the typed flag
# `timedOut`. Never throws.
function Complete-BoundedOutputDrain {
    param(
        [Parameter(Mandatory = $true)]$OutTask, [Parameter(Mandatory = $true)]$ErrTask,
        [Parameter(Mandatory = $true)]$OutBuf, [Parameter(Mandatory = $true)]$ErrBuf,
        [Parameter(Mandatory = $true)]$OutStream, [Parameter(Mandatory = $true)]$ErrStream,
        [Parameter(Mandatory = $true)][int]$GraceMs,
        [long]$DeadlineQpc = 0,
        [bool]$UseDeadline = $false
    )
    $both = [System.Threading.Tasks.Task[]]@($OutTask, $ErrTask)
    $firstWait = if ($UseDeadline) { [int][math]::Min([double]$GraceMs, [math]::Max(0.0, [math]::Floor((Get-AgyRemainingMs $DeadlineQpc)))) } else { $GraceMs }
    try { [void][System.Threading.Tasks.Task]::WaitAll($both, $firstWait) } catch { }
    $outOpen = -not $OutTask.IsCompleted
    $errOpen = -not $ErrTask.IsCompleted
    if ($outOpen -or $errOpen) {
        foreach ($s in @($OutStream, $ErrStream)) { try { $s.Dispose() } catch { } }
        $cancelWait = if ($UseDeadline) { [int][math]::Min(2000.0, [math]::Max(0.0, [math]::Floor((Get-AgyRemainingMs $DeadlineQpc)))) } else { 2000 }
        if ($cancelWait -gt 0) {
            try { [void][System.Threading.Tasks.Task]::WaitAll($both, $cancelWait) } catch { }
        }
    }
    # PR1145 r30 (sol r29 B3): a completed CopyToAsync task whose status is not RanToCompletion
    # (Faulted/Canceled) must be reported as a capture fault, never a clean EOF.
    $outFaulted = (-not $outOpen) -and ($OutTask.Status -ne [System.Threading.Tasks.TaskStatus]::RanToCompletion)
    $errFaulted = (-not $errOpen) -and ($ErrTask.Status -ne [System.Threading.Tasks.TaskStatus]::RanToCompletion)
    $captureFault = ($outFaulted -or $errFaulted)
    $enc = [System.Text.UTF8Encoding]::new($false)
    $outBytes = $OutBuf.ToArray()
    $outText = try { $enc.GetString($outBytes) } catch { '' }
    $errText = try { $enc.GetString($ErrBuf.ToArray()) } catch { '' }
    $outTrunc = [bool]($OutBuf.PSObject.Properties['Truncated'] -and $OutBuf.Truncated)
    $errTrunc = [bool]($ErrBuf.PSObject.Properties['Truncated'] -and $ErrBuf.Truncated)
    return [ordered]@{ stdout = $outText; stdoutBytes = $outBytes; stderr = $errText; timedOut = ($outOpen -or $errOpen); stdoutOpen = $outOpen; stderrOpen = $errOpen; stdoutTruncated = $outTrunc; stderrTruncated = $errTrunc; stdoutFaulted = $outFaulted; stderrFaulted = $errFaulted; captureFault = $captureFault }
}

function Write-Utf8NoBom([string]$Path, [string]$Content) {
    # UTF-8 WITHOUT BOM: a BOM has broken JSON consumers on this box before.
    [System.IO.File]::WriteAllText($Path, $Content, [System.Text.UTF8Encoding]::new($false))
}

function Clear-FailedLastPath([string]$Path) {
    if ([string]::IsNullOrEmpty($Path)) { return $null }
    try {
        if (Test-Path -LiteralPath $Path) {
            [System.IO.File]::Delete($Path)
        }
        if (Test-Path -LiteralPath $Path) { return $null }
        return $Path
    } catch {
        return $null
    }
}

if (-not ('MlvLedgerIo' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;

public sealed class MlvBoundedMemoryStream : MemoryStream {
    private readonly int _maxBytes;
    public bool Truncated { get; private set; }
    public MlvBoundedMemoryStream(int maxBytes) : base() { _maxBytes = maxBytes; }
    public override void Write(byte[] buffer, int offset, int count) {
        if (count <= 0) return;
        int remain = _maxBytes - (int)Math.Min((long)_maxBytes, this.Length);
        if (remain <= 0) { Truncated = true; return; }
        int take = Math.Min(count, remain);
        if (take < count) Truncated = true;
        base.Write(buffer, offset, take);
    }
    public override void WriteByte(byte value) {
        if (this.Length >= _maxBytes) { Truncated = true; return; }
        base.WriteByte(value);
    }
    public override System.Threading.Tasks.Task WriteAsync(byte[] buffer, int offset, int count, System.Threading.CancellationToken cancellationToken) {
        Write(buffer, offset, count);
        return System.Threading.Tasks.Task.CompletedTask;
    }
    public override System.Threading.Tasks.ValueTask WriteAsync(ReadOnlyMemory<byte> buffer, System.Threading.CancellationToken cancellationToken = default) {
        if (buffer.Length > 0) {
            int remain = _maxBytes - (int)Math.Min((long)_maxBytes, this.Length);
            if (remain <= 0) { Truncated = true; }
            else {
                int take = Math.Min(buffer.Length, remain);
                if (take < buffer.Length) Truncated = true;
                base.Write(buffer.Slice(0, take).Span);
            }
        }
        return default;
    }
}

public sealed class MlvAgyParseResult {
    public bool TimedOut;
    public string InitModel;
    public string Status = "";
    public string Reason = "";
    public string Response = "";
    public bool InitSeen;
    public bool ResultSeen;
    public bool OrderValid = true;
    public bool DuplicateKey;
    public bool ReasonInvalid;
    public bool MalformedJson;
    public long? NumTurns;
    public long? CacheReadTokens;
    public long? OutputTokens;
}

public static class MlvAgyParser {
    private static bool DeadlineExpired(long deadlineQpc) {
        return System.Diagnostics.Stopwatch.GetTimestamp() >= deadlineQpc;
    }

    private static string DecodeUtf8SliceBounded(byte[] utf8, int start, int length, bool isEscaped, long deadlineQpc, out bool timedOut) {
        timedOut = false;
        var enc = new System.Text.UTF8Encoding(false, true);
        var dec = enc.GetDecoder();
        var sb = new System.Text.StringBuilder(length);
        char[] cBuf = new char[enc.GetMaxCharCount(4096)];
        int offset = 0;
        while (offset < length) {
            if (DeadlineExpired(deadlineQpc)) { timedOut = true; return null; }
            int chunk = Math.Min(4096, length - offset);
            bool flush = (offset + chunk >= length);
            int chars = dec.GetChars(utf8, start + offset, chunk, cBuf, 0, flush);
            sb.Append(cBuf, 0, chars);
            offset += chunk;
        }
        if (!isEscaped) return sb.ToString();
        var raw = sb.ToString();
        var unescaped = new System.Text.StringBuilder(raw.Length);
        int uSteps = 0;
        for (int i = 0; i < raw.Length; i++) {
            if ((++uSteps & 4095) == 0 && DeadlineExpired(deadlineQpc)) { timedOut = true; return null; }
            char ch = raw[i];
            if (ch != '\\' || i + 1 >= raw.Length) { unescaped.Append(ch); continue; }
            char esc = raw[++i];
            switch (esc) {
                case '"': unescaped.Append('"'); break;
                case '\\': unescaped.Append('\\'); break;
                case '/': unescaped.Append('/'); break;
                case 'b': unescaped.Append('\b'); break;
                case 'f': unescaped.Append('\f'); break;
                case 'n': unescaped.Append('\n'); break;
                case 'r': unescaped.Append('\r'); break;
                case 't': unescaped.Append('\t'); break;
                case 'u':
                    if (i + 4 < raw.Length) {
                        int code = Convert.ToInt32(raw.Substring(i + 1, 4), 16);
                        i += 4;
                        if (code >= 0xD800 && code <= 0xDBFF) {
                            if (i + 6 >= raw.Length || raw[i + 1] != '\\' || raw[i + 2] != 'u') {
                                throw new FormatException("unpaired high UTF-16 surrogate in JSON escape");
                            }
                            int low = Convert.ToInt32(raw.Substring(i + 3, 4), 16);
                            if (low < 0xDC00 || low > 0xDFFF) {
                                throw new FormatException("invalid low UTF-16 surrogate in JSON escape");
                            }
                            unescaped.Append((char)code);
                            unescaped.Append((char)low);
                            i += 6;
                        } else if (code >= 0xDC00 && code <= 0xDFFF) {
                            throw new FormatException("unpaired low UTF-16 surrogate in JSON escape");
                        } else {
                            unescaped.Append((char)code);
                        }
                    } else {
                        throw new FormatException("truncated unicode JSON escape");
                    }
                    break;
                default: unescaped.Append(esc); break;
            }
        }
        return unescaped.ToString();
    }

    private static bool IsHexByte(byte b) {
        return (b >= (byte)'0' && b <= (byte)'9') || (b >= (byte)'a' && b <= (byte)'f') || (b >= (byte)'A' && b <= (byte)'F');
    }

    private static int SkipJsonWs(byte[] utf8, int pos, int len, long deadlineQpc, out bool timedOut) {
        timedOut = false;
        while (pos < len) {
            if ((pos & 4095) == 0 && DeadlineExpired(deadlineQpc)) { timedOut = true; return pos; }
            byte b = utf8[pos];
            if (b == (byte)' ' || b == (byte)'\t' || b == (byte)'\r' || b == (byte)'\n') pos++;
            else break;
        }
        return pos;
    }

    private static bool ValidateUtf8Char(byte[] utf8, ref int pos, int len) {
        byte b0 = utf8[pos];
        if (b0 < 0x80) { pos++; return true; }
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (pos + 1 >= len) return false;
            if ((utf8[pos + 1] & 0xC0) != 0x80) return false;
            pos += 2; return true;
        }
        if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (pos + 2 >= len) return false;
            byte b1 = utf8[pos + 1], b2 = utf8[pos + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false;
            if (b0 == 0xED && b1 > 0x9F) return false;
            pos += 3; return true;
        }
        if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (pos + 3 >= len) return false;
            byte b1 = utf8[pos + 1], b2 = utf8[pos + 2], b3 = utf8[pos + 3];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false;
            if (b0 == 0xF4 && b1 > 0x8F) return false;
            pos += 4; return true;
        }
        return false;
    }

    private static int HexVal(byte b) {
        if (b >= (byte)'0' && b <= (byte)'9') return b - (byte)'0';
        if (b >= (byte)'a' && b <= (byte)'f') return 10 + (b - (byte)'a');
        if (b >= (byte)'A' && b <= (byte)'F') return 10 + (b - (byte)'A');
        return -1;
    }

    private static bool ScanJsonString(byte[] utf8, ref int pos, int len, long deadlineQpc, out int strStart, out int strLen, out bool hasEscapes, out bool timedOut) {
        strStart = 0; strLen = 0; hasEscapes = false; timedOut = false;
        if (pos >= len || utf8[pos] != (byte)'"') return false;
        pos++;
        strStart = pos;
        int sSteps = 0;
        while (pos < len) {
            if ((++sSteps & 4095) == 0 && DeadlineExpired(deadlineQpc)) { timedOut = true; return false; }
            byte b = utf8[pos];
            if (b == (byte)'"') {
                strLen = pos - strStart;
                pos++;
                return true;
            }
            if (b < 0x20) return false;
            if (b == (byte)'\\') {
                hasEscapes = true;
                pos++;
                if (pos >= len) return false;
                byte esc = utf8[pos++];
                if (esc == (byte)'u') {
                    if (pos + 4 > len) return false;
                    int code = 0;
                    for (int k = 0; k < 4; k++) {
                        int hv = HexVal(utf8[pos++]);
                        if (hv < 0) return false;
                        code = (code << 4) | hv;
                    }
                    // PR1145 r34 (luna r87 A1): reject unpaired UTF-16 surrogates in ALL JSON strings,
                    // including unknown fields skipped by DecodeUtf8SliceBounded.
                    if (code >= 0xD800 && code <= 0xDBFF) {
                        if (pos + 6 > len || utf8[pos] != (byte)'\\' || utf8[pos + 1] != (byte)'u') return false;
                        pos += 2;
                        int low = 0;
                        for (int k = 0; k < 4; k++) {
                            int hv = HexVal(utf8[pos++]);
                            if (hv < 0) return false;
                            low = (low << 4) | hv;
                        }
                        if (low < 0xDC00 || low > 0xDFFF) return false;
                    } else if (code >= 0xDC00 && code <= 0xDFFF) {
                        return false;
                    }
                } else if (esc != (byte)'"' && esc != (byte)'\\' && esc != (byte)'/' && esc != (byte)'b' && esc != (byte)'f' && esc != (byte)'n' && esc != (byte)'r' && esc != (byte)'t') {
                    return false;
                }
            } else if (b >= 0x80) {
                if (!ValidateUtf8Char(utf8, ref pos, len)) return false;
            } else {
                pos++;
            }
        }
        return false;
    }

    private static bool ScanJsonNumber(byte[] utf8, ref int pos, int len, long deadlineQpc, out int numStart, out int numLen, out bool timedOut) {
        numStart = pos; numLen = 0; timedOut = false;
        if (pos < len && utf8[pos] == (byte)'-') pos++;
        if (pos >= len) return false;
        if (utf8[pos] == (byte)'0') {
            pos++;
        } else if (utf8[pos] >= (byte)'1' && utf8[pos] <= (byte)'9') {
            pos++;
            while (pos < len && utf8[pos] >= (byte)'0' && utf8[pos] <= (byte)'9') {
                if ((pos & 4095) == 0 && DeadlineExpired(deadlineQpc)) { timedOut = true; return false; }
                pos++;
            }
        } else {
            return false;
        }
        if (pos < len && utf8[pos] == (byte)'.') {
            pos++;
            if (pos >= len || utf8[pos] < (byte)'0' || utf8[pos] > (byte)'9') return false;
            while (pos < len && utf8[pos] >= (byte)'0' && utf8[pos] <= (byte)'9') {
                if ((pos & 4095) == 0 && DeadlineExpired(deadlineQpc)) { timedOut = true; return false; }
                pos++;
            }
        }
        if (pos < len && (utf8[pos] == (byte)'e' || utf8[pos] == (byte)'E')) {
            pos++;
            if (pos < len && (utf8[pos] == (byte)'+' || utf8[pos] == (byte)'-')) pos++;
            if (pos >= len || utf8[pos] < (byte)'0' || utf8[pos] > (byte)'9') return false;
            while (pos < len && utf8[pos] >= (byte)'0' && utf8[pos] <= (byte)'9') {
                if ((pos & 4095) == 0 && DeadlineExpired(deadlineQpc)) { timedOut = true; return false; }
                pos++;
            }
        }
        numLen = pos - numStart;
        return numLen > 0;
    }

    private sealed class JsonFrame {
        public bool IsObject;
        public HashSet<string> Keys;
        public int State; // 0: start, 1: expect key/end, 2: expect colon, 3: expect value, 4: expect comma/end
        public string ActiveKey;
    }

    private static byte[] EncodeBounded(string s, int start, int count, long deadlineQpc, out bool timedOut, out bool badEncoding) {
        timedOut = false;
        badEncoding = false;
        var enc = new System.Text.UTF8Encoding(false, true);
        try {
            using (var ms = new MemoryStream(count)) {
                var encoder = enc.GetEncoder();
                char[] inBuf = new char[4096];
                byte[] outBuf = new byte[enc.GetMaxByteCount(4096)];
                int offset = 0;
                while (offset < count) {
                    if (DeadlineExpired(deadlineQpc)) { timedOut = true; return null; }
                    int chunk = Math.Min(4096, count - offset);
                    s.CopyTo(start + offset, inBuf, 0, chunk);
                    bool flush = (offset + chunk >= count);
                    int bytesWritten = encoder.GetBytes(inBuf, 0, chunk, outBuf, 0, flush);
                    ms.Write(outBuf, 0, bytesWritten);
                    offset += chunk;
                }
                return ms.ToArray();
            }
        } catch (System.Text.EncoderFallbackException) {
            badEncoding = true;
            return null;
        }
    }

    public static MlvAgyParseResult ParseStdoutBytesBounded(byte[] utf8, long deadlineQpc) {
        var res = new MlvAgyParseResult();
        if (utf8 == null || utf8.Length == 0) return res;
        if (DeadlineExpired(deadlineQpc)) { res.TimedOut = true; return res; }
        int len = utf8.Length;
        int lineStart = 0;
        while (lineStart < len) {
            if (DeadlineExpired(deadlineQpc)) { res.TimedOut = true; return res; }
            int scan = lineStart;
            int nl = -1;
            while (scan < len) {
                if (DeadlineExpired(deadlineQpc)) { res.TimedOut = true; return res; }
                int chunk = Math.Min(4096, len - scan);
                nl = Array.IndexOf(utf8, (byte)'\n', scan, chunk);
                if (nl >= 0) break;
                scan += chunk;
            }
            int lineEnd = (nl >= 0) ? nl : len;
            if (lineEnd > lineStart && utf8[lineEnd - 1] == (byte)'\r') lineEnd--;
            int tStart = lineStart;
            while (tStart < lineEnd && (utf8[tStart] == (byte)' ' || utf8[tStart] == (byte)'\t' || utf8[tStart] == (byte)'\r' || utf8[tStart] == (byte)'\n')) {
                if ((tStart & 4095) == 0 && DeadlineExpired(deadlineQpc)) { res.TimedOut = true; return res; }
                tStart++;
            }
            int tEnd = lineEnd;
            while (tEnd > tStart && (utf8[tEnd - 1] == (byte)' ' || utf8[tEnd - 1] == (byte)'\t' || utf8[tEnd - 1] == (byte)'\r' || utf8[tEnd - 1] == (byte)'\n')) {
                if ((tEnd & 4095) == 0 && DeadlineExpired(deadlineQpc)) { res.TimedOut = true; return res; }
                tEnd--;
            }
            lineStart = (nl >= 0) ? (nl + 1) : len;
            if (tEnd <= tStart) continue;
            var stack = new List<JsonFrame>();
            bool lineDup = false;
            string lineEvent = null;
            bool rootIsObject = false;
            string lineInitModel = null;
            string lineStatus = null, lineReason = null, lineResponse = null;
            bool lineReasonInvalid = false;
            long? lineNumTurns = null, lineCacheRead = null, lineOutputTokens = null;
            bool lineMalformed = false;
            int pos = tStart;
            int uLen = tEnd;
            bool wsTimedOut;
            pos = SkipJsonWs(utf8, pos, uLen, deadlineQpc, out wsTimedOut);
            if (wsTimedOut) { res.TimedOut = true; return res; }
            bool rootDone = false;
            while (!lineMalformed) {
                if (DeadlineExpired(deadlineQpc)) { res.TimedOut = true; return res; }
                pos = SkipJsonWs(utf8, pos, uLen, deadlineQpc, out wsTimedOut);
                if (wsTimedOut) { res.TimedOut = true; return res; }
                if (stack.Count == 0) {
                    if (rootDone) {
                        if (pos < uLen) lineMalformed = true;
                        break;
                    }
                    if (pos >= uLen) { lineMalformed = true; break; }
                    byte ch = utf8[pos];
                    if (ch == (byte)'{') {
                        rootIsObject = true;
                        pos++;
                        stack.Add(new JsonFrame { IsObject = true, Keys = new HashSet<string>(StringComparer.Ordinal), State = 0 });
                    } else if (ch == (byte)'[') {
                        pos++;
                        stack.Add(new JsonFrame { IsObject = false, State = 0 });
                    } else {
                        int dStart, dLen; bool dEsc, dTo;
                        if (ch == (byte)'"') {
                            if (!ScanJsonString(utf8, ref pos, uLen, deadlineQpc, out dStart, out dLen, out dEsc, out dTo)) {
                                if (dTo) { res.TimedOut = true; return res; }
                                lineMalformed = true;
                            }
                        } else if (ch == (byte)'-' || (ch >= (byte)'0' && ch <= (byte)'9')) {
                            if (!ScanJsonNumber(utf8, ref pos, uLen, deadlineQpc, out dStart, out dLen, out dTo)) {
                                if (dTo) { res.TimedOut = true; return res; }
                                lineMalformed = true;
                            }
                        } else if (pos + 4 <= uLen && utf8[pos] == (byte)'t' && utf8[pos + 1] == (byte)'r' && utf8[pos + 2] == (byte)'u' && utf8[pos + 3] == (byte)'e') {
                            pos += 4;
                        } else if (pos + 5 <= uLen && utf8[pos] == (byte)'f' && utf8[pos + 1] == (byte)'a' && utf8[pos + 2] == (byte)'l' && utf8[pos + 3] == (byte)'s' && utf8[pos + 4] == (byte)'e') {
                            pos += 5;
                        } else if (pos + 4 <= uLen && utf8[pos] == (byte)'n' && utf8[pos + 1] == (byte)'u' && utf8[pos + 2] == (byte)'l' && utf8[pos + 3] == (byte)'l') {
                            pos += 4;
                        } else {
                            lineMalformed = true;
                        }
                        rootDone = true;
                    }
                    continue;
                }
                var top = stack[stack.Count - 1];
                if (top.IsObject) {
                    if (top.State == 0 || top.State == 1) {
                        if (pos >= uLen) { lineMalformed = true; break; }
                        if (top.State == 0 && utf8[pos] == (byte)'}') {
                            pos++;
                            stack.RemoveAt(stack.Count - 1);
                            if (stack.Count == 0) rootDone = true;
                            else stack[stack.Count - 1].State = 4;
                            continue;
                        }
                        int kStart, kLen; bool kEsc, kTo;
                        if (!ScanJsonString(utf8, ref pos, uLen, deadlineQpc, out kStart, out kLen, out kEsc, out kTo)) {
                            if (kTo) { res.TimedOut = true; return res; }
                            lineMalformed = true; break;
                        }
                        bool keyTo;
                        string key;
                        try { key = DecodeUtf8SliceBounded(utf8, kStart, kLen, kEsc, deadlineQpc, out keyTo); }
                        catch (FormatException) { lineMalformed = true; break; }
                        if (keyTo) { res.TimedOut = true; return res; }
                        if (!top.Keys.Add(key)) lineDup = true;
                        top.ActiveKey = key;
                        top.State = 2;
                        continue;
                    }
                    if (top.State == 2) {
                        if (pos >= uLen || utf8[pos] != (byte)':') { lineMalformed = true; break; }
                        pos++;
                        top.State = 3;
                        continue;
                    }
                    if (top.State == 4) {
                        if (pos >= uLen) { lineMalformed = true; break; }
                        if (utf8[pos] == (byte)',') { pos++; top.State = 1; continue; }
                        if (utf8[pos] == (byte)'}') {
                            pos++;
                            stack.RemoveAt(stack.Count - 1);
                            if (stack.Count == 0) rootDone = true;
                            else stack[stack.Count - 1].State = 4;
                            continue;
                        }
                        lineMalformed = true; break;
                    }
                } else {
                    if (top.State == 0) {
                        if (pos >= uLen) { lineMalformed = true; break; }
                        if (utf8[pos] == (byte)']') {
                            pos++;
                            stack.RemoveAt(stack.Count - 1);
                            if (stack.Count == 0) rootDone = true;
                            else stack[stack.Count - 1].State = 4;
                            continue;
                        }
                        top.State = 3;
                    } else if (top.State == 4) {
                        if (pos >= uLen) { lineMalformed = true; break; }
                        if (utf8[pos] == (byte)',') { pos++; top.State = 3; continue; }
                        if (utf8[pos] == (byte)']') {
                            pos++;
                            stack.RemoveAt(stack.Count - 1);
                            if (stack.Count == 0) rootDone = true;
                            else stack[stack.Count - 1].State = 4;
                            continue;
                        }
                        lineMalformed = true; break;
                    }
                }
                if (pos >= uLen) { lineMalformed = true; break; }
                byte vch = utf8[pos];
                int depth = stack.Count;
                string p1 = (depth >= 1 && stack[0].IsObject) ? stack[0].ActiveKey : null;
                string p2 = (depth >= 2 && stack[1].IsObject) ? stack[1].ActiveKey : null;
                string p3 = (depth >= 3 && stack[2].IsObject) ? stack[2].ActiveKey : null;
                bool checkReason = (depth == 2 && string.Equals(p1, "result", StringComparison.Ordinal) && string.Equals(p2, "finished_reason", StringComparison.Ordinal));
                if (vch == (byte)'{') {
                    if (checkReason) lineReasonInvalid = true;
                    if (stack.Count >= 4096) { lineMalformed = true; break; }
                    pos++;
                    stack.Add(new JsonFrame { IsObject = true, Keys = new HashSet<string>(StringComparer.Ordinal), State = 0 });
                } else if (vch == (byte)'[') {
                    if (checkReason) lineReasonInvalid = true;
                    if (stack.Count >= 4096) { lineMalformed = true; break; }
                    pos++;
                    stack.Add(new JsonFrame { IsObject = false, State = 0 });
                } else if (vch == (byte)'"') {
                    int sStart, sLen; bool sEsc, sTo;
                    if (!ScanJsonString(utf8, ref pos, uLen, deadlineQpc, out sStart, out sLen, out sEsc, out sTo)) {
                        if (sTo) { res.TimedOut = true; return res; }
                        lineMalformed = true; break;
                    }
                    bool needStr = (depth == 1 && string.Equals(p1, "event", StringComparison.Ordinal)) ||
                                   (depth == 2 && string.Equals(p1, "init", StringComparison.Ordinal) && string.Equals(p2, "model", StringComparison.Ordinal)) ||
                                   (depth == 2 && string.Equals(p1, "result", StringComparison.Ordinal) &&
                                    (string.Equals(p2, "status", StringComparison.Ordinal) ||
                                     string.Equals(p2, "finished_reason", StringComparison.Ordinal) ||
                                     string.Equals(p2, "response", StringComparison.Ordinal)));
                    if (needStr) {
                        bool strTo;
                        string val;
                        try { val = DecodeUtf8SliceBounded(utf8, sStart, sLen, sEsc, deadlineQpc, out strTo); }
                        catch (FormatException) { lineMalformed = true; break; }
                        if (strTo) { res.TimedOut = true; return res; }
                        if (depth == 1 && string.Equals(p1, "event", StringComparison.Ordinal)) lineEvent = val;
                        else if (depth == 2 && string.Equals(p1, "init", StringComparison.Ordinal) && string.Equals(p2, "model", StringComparison.Ordinal)) lineInitModel = val;
                        else if (depth == 2 && string.Equals(p1, "result", StringComparison.Ordinal)) {
                            if (string.Equals(p2, "status", StringComparison.Ordinal)) lineStatus = val ?? "";
                            else if (string.Equals(p2, "finished_reason", StringComparison.Ordinal)) lineReason = val ?? "";
                            else if (string.Equals(p2, "response", StringComparison.Ordinal)) lineResponse = val ?? "";
                        }
                    }
                    top.State = 4;
                } else if (vch == (byte)'-' || (vch >= (byte)'0' && vch <= (byte)'9')) {
                    if (checkReason) lineReasonInvalid = true;
                    int nStart, nLen; bool nTo;
                    if (!ScanJsonNumber(utf8, ref pos, uLen, deadlineQpc, out nStart, out nLen, out nTo)) {
                        if (nTo) { res.TimedOut = true; return res; }
                        lineMalformed = true; break;
                    }
                    if (depth == 2 && string.Equals(p1, "result", StringComparison.Ordinal) && string.Equals(p2, "num_turns", StringComparison.Ordinal)) {
                        if (nLen <= 12) {
                            int nt;
                            if (int.TryParse(System.Text.Encoding.ASCII.GetString(utf8, nStart, nLen), out nt) && nt >= 0) lineNumTurns = nt;
                        }
                    } else if (depth == 3 && string.Equals(p1, "result", StringComparison.Ordinal) && string.Equals(p2, "usage", StringComparison.Ordinal)) {
                        if (nLen <= 22) {
                            long tv;
                            string numStr = System.Text.Encoding.ASCII.GetString(utf8, nStart, nLen);
                            if (string.Equals(p3, "cache_read_tokens", StringComparison.Ordinal) && long.TryParse(numStr, out tv) && tv >= 0) lineCacheRead = tv;
                            else if (string.Equals(p3, "output_tokens", StringComparison.Ordinal) && long.TryParse(numStr, out tv) && tv >= 0) lineOutputTokens = tv;
                        }
                    }
                    top.State = 4;
                } else if (pos + 4 <= uLen && utf8[pos] == (byte)'t' && utf8[pos + 1] == (byte)'r' && utf8[pos + 2] == (byte)'u' && utf8[pos + 3] == (byte)'e') {
                    if (checkReason) lineReasonInvalid = true;
                    pos += 4; top.State = 4;
                } else if (pos + 5 <= uLen && utf8[pos] == (byte)'f' && utf8[pos + 1] == (byte)'a' && utf8[pos + 2] == (byte)'l' && utf8[pos + 3] == (byte)'s' && utf8[pos + 4] == (byte)'e') {
                    if (checkReason) lineReasonInvalid = true;
                    pos += 5; top.State = 4;
                } else if (pos + 4 <= uLen && utf8[pos] == (byte)'n' && utf8[pos + 1] == (byte)'u' && utf8[pos + 2] == (byte)'l' && utf8[pos + 3] == (byte)'l') {
                    if (checkReason) lineReasonInvalid = true;
                    pos += 4; top.State = 4;
                } else {
                    lineMalformed = true; break;
                }
            }
            if (lineMalformed) {
                res.MalformedJson = true;
            } else {
                if (lineDup) res.DuplicateKey = true;
                if (rootIsObject && lineEvent != null) {
                    if (string.Equals(lineEvent, "init", StringComparison.Ordinal)) {
                        if (res.ResultSeen || res.InitSeen) res.OrderValid = false;
                        res.InitSeen = true;
                        if (lineInitModel != null) res.InitModel = lineInitModel;
                    } else if (string.Equals(lineEvent, "result", StringComparison.Ordinal)) {
                        if (!res.InitSeen || res.ResultSeen) res.OrderValid = false;
                        res.ResultSeen = true;
                        if (lineStatus != null) res.Status = lineStatus;
                        if (lineReason != null) res.Reason = lineReason;
                        if (lineReasonInvalid) res.ReasonInvalid = true;
                        if (lineResponse != null) res.Response = lineResponse;
                        if (lineNumTurns.HasValue) res.NumTurns = lineNumTurns.Value;
                        if (lineCacheRead.HasValue) res.CacheReadTokens = lineCacheRead.Value;
                        if (lineOutputTokens.HasValue) res.OutputTokens = lineOutputTokens.Value;
                    }
                }
            }
        }
        return res;
    }
}

public sealed class MlvLedgerAppendResult {
    public bool RowWritten;
    public bool WriteUncertain;
    public bool IoCompleted;
    public Exception Error;
}

public static class MlvLedgerIo {
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CancelSynchronousIo(IntPtr hThread);
    [DllImport("kernel32.dll")]
    private static extern IntPtr GetCurrentThread();
    [DllImport("kernel32.dll")]
    private static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DuplicateHandle(IntPtr hSrcProc, IntPtr hSrc, IntPtr hDstProc, out IntPtr lpDst, uint access, bool inherit, uint opts);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr hObject);

    private static int RemainingMs(long deadlineQpc) {
        long remTicks = deadlineQpc - System.Diagnostics.Stopwatch.GetTimestamp();
        if (remTicks <= 0) return 0;
        double ms = Math.Floor(remTicks * 1000.0 / System.Diagnostics.Stopwatch.Frequency);
        if (ms <= 0) return 0;
        return ms >= int.MaxValue ? int.MaxValue : (int)ms;
    }

    public static MlvLedgerAppendResult AppendBounded(string path, byte[] bytes, long deadlineQpc) {
        var res = new MlvLedgerAppendResult { RowWritten = false, IoCompleted = true, Error = null };
        int remOpenMs = RemainingMs(deadlineQpc);
        if (remOpenMs <= 0) {
            res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
            return res;
        }
        int openGate = 0; // 0 = opening, 1 = handed off to caller, 2 = caller timed out
        object handleLock = new object();
        IntPtr workerHandle = IntPtr.Zero;
        FileStream openedStream = null;
        Task writeTask = null;
        Task flushTask = null;
        using (var cts = new CancellationTokenSource(remOpenMs)) {
            var token = cts.Token;
            var openTask = Task.Run(() => {
                IntPtr hDup = IntPtr.Zero;
                if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), out hDup, 0, false, 2)) {
                    lock (handleLock) { workerHandle = hDup; }
                }
                FileStream fs = null;
                try {
                    token.ThrowIfCancellationRequested();
                    if (RemainingMs(deadlineQpc) <= 0) throw new TimeoutException("dispatch-ledger-budget-exhausted");
                    var dir = Path.GetDirectoryName(path);
                    if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
                    token.ThrowIfCancellationRequested();
                    if (RemainingMs(deadlineQpc) <= 0) throw new TimeoutException("dispatch-ledger-budget-exhausted");
                    fs = new FileStream(path, FileMode.Append, FileAccess.Write, FileShare.Read, 1, true);
                    if (Interlocked.CompareExchange(ref openGate, 1, 0) != 0) {
                        fs.Dispose();
                        fs = null;
                        throw new OperationCanceledException(token);
                    }
                    var handoff = fs;
                    fs = null;
                    return handoff;
                } catch {
                    if (fs != null) fs.Dispose();
                    throw;
                } finally {
                    lock (handleLock) {
                        if (workerHandle != IntPtr.Zero) { CloseHandle(workerHandle); workerHandle = IntPtr.Zero; }
                    }
                }
            });
            try {
                if (!openTask.Wait(RemainingMs(deadlineQpc))) {
                    cts.Cancel();
                    if (Interlocked.CompareExchange(ref openGate, 2, 0) != 0) {
                        openTask.ContinueWith(t => {
                            if (t.Status == TaskStatus.RanToCompletion && t.Result != null) {
                                try { t.Result.Dispose(); } catch { }
                            }
                        }, TaskScheduler.Default);
                    } else {
                        lock (handleLock) {
                            if (workerHandle != IntPtr.Zero) { CancelSynchronousIo(workerHandle); }
                        }
                    }
                    res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
                    return res;
                }
                openedStream = openTask.GetAwaiter().GetResult();
                int remWriteMs = RemainingMs(deadlineQpc);
                if (remWriteMs <= 0) {
                    res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
                    return res;
                }
                cts.CancelAfter(remWriteMs);
                writeTask = openedStream.WriteAsync(bytes, 0, bytes.Length, token);
                remWriteMs = RemainingMs(deadlineQpc);
                if (remWriteMs <= 0) {
                    cts.Cancel();
                    res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
                    return res;
                }
                if (!writeTask.Wait(remWriteMs)) {
                    cts.Cancel();
                    res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
                    return res;
                }
                writeTask.GetAwaiter().GetResult();
                res.RowWritten = true;
                int remFlushMs = RemainingMs(deadlineQpc);
                if (remFlushMs <= 0) {
                    res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
                    return res;
                }
                cts.CancelAfter(remFlushMs);
                flushTask = openedStream.FlushAsync(token);
                remFlushMs = RemainingMs(deadlineQpc);
                if (remFlushMs <= 0) {
                    cts.Cancel();
                    res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
                    return res;
                }
                if (!flushTask.Wait(remFlushMs)) {
                    cts.Cancel();
                    res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
                    return res;
                }
                flushTask.GetAwaiter().GetResult();
            } catch (OperationCanceledException) {
                res.Error = new TimeoutException("dispatch-ledger-budget-exhausted");
            } catch (Exception ex) {
                res.Error = ex;
            } finally {
                if (writeTask != null && writeTask.Status == TaskStatus.RanToCompletion &&
                    flushTask != null && flushTask.Status == TaskStatus.RanToCompletion) {
                    res.RowWritten = true;
                } else if (writeTask != null) {
                    res.RowWritten = false;
                    res.WriteUncertain = true;
                }
                res.IoCompleted = openTask.IsCompleted &&
                                  (writeTask == null || writeTask.IsCompleted) &&
                                  (flushTask == null || flushTask.IsCompleted);
                if (openedStream != null && res.IoCompleted) openedStream.Dispose();
            }
        }
        return res;
    }
}
'@
}

function Add-DispatchLedgerRow([string]$Path, $Row, [int]$WaitTimeoutMs = 30000, [long]$DeadlineQpc = 0, [hashtable]$WriteState = $null, [bool]$UseDeadline = $false) {
    # MLV-DISPATCH-LEDGER-WRITER-V3-SERIALIZED - the product-ratio guard requires this exact token in BOTH ledger writer files of every
    # registered checkout. Change it only together with a change to how rows are serialized.
    # SERIALIZED with every other ledger writer by one machine-wide mutex. FileMode.Append records EOF
    # as each stream's private offset, so two unserialized writers can overwrite each other's row.
    # Invoke-Workstream.ps1's Write-DispatchReservation takes the SAME mutex name; keep them equal.
    $bytes = [Text.UTF8Encoding]::new($false).GetBytes(($Row | ConvertTo-Json -Compress -Depth 4) + "`n")
    if ($WaitTimeoutMs -le 0) { throw [System.TimeoutException]::new('dispatch ledger lock timeout') }
    if ($UseDeadline -and (Get-AgyRemainingMs $DeadlineQpc) -le 0) { throw [System.TimeoutException]::new('dispatch-ledger-budget-exhausted') }
    $lockClock = [System.Diagnostics.Stopwatch]::StartNew()
    $mutex = [Threading.Mutex]::new($false, 'Global\MLV-App-DispatchLedger')
    $held = $false
    $ioCompleted = $true
    try {
        while (-not $held) {
            $capLeftMs = [double]$WaitTimeoutMs - $lockClock.Elapsed.TotalMilliseconds
            if ($capLeftMs -le 0) { throw [System.TimeoutException]::new('dispatch ledger lock timeout') }
            $remWaitMs = $capLeftMs
            if ($UseDeadline) {
                $dlLeftMs = Get-AgyRemainingMs $DeadlineQpc
                if ($dlLeftMs -le 0) { throw [System.TimeoutException]::new('dispatch-ledger-budget-exhausted') }
                $remWaitMs = [math]::Min($remWaitMs, $dlLeftMs)
            }
            $sliceMs = [int][math]::Min(200.0, [math]::Max(0.0, [math]::Floor($remWaitMs)))
            try { $held = $mutex.WaitOne($sliceMs) } catch [Threading.AbandonedMutexException] { $held = $true }
        }
        if ($UseDeadline -and (Get-AgyRemainingMs $DeadlineQpc) -le 0) {
            throw [System.TimeoutException]::new('dispatch-ledger-budget-exhausted')
        }
        if ($lockClock.Elapsed.TotalMilliseconds -ge [double]$WaitTimeoutMs) {
            throw [System.TimeoutException]::new('dispatch ledger lock timeout')
        }
        if ($UseDeadline) {
            $appendRes = [MlvLedgerIo]::AppendBounded($Path, $bytes, $DeadlineQpc)
            $ioCompleted = $appendRes.IoCompleted
            if ($appendRes.RowWritten -and $null -ne $WriteState) { $WriteState['rowWritten'] = $true }
            elseif ($appendRes.WriteUncertain -and $null -ne $WriteState) { $WriteState['writeUncertain'] = $true }
            if ($null -ne $appendRes.Error) { throw $appendRes.Error }
        } else {
            $dir = Split-Path -Parent $Path
            if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
            $stream = [IO.File]::Open($Path, [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::Read)
            try {
                try { $stream.Write($bytes, 0, $bytes.Length) }
                catch {
                    if ($null -ne $WriteState) { $WriteState['writeUncertain'] = $true }
                    throw
                }
                if ($null -ne $WriteState) { $WriteState['rowWritten'] = $true }
                try { $stream.Flush($true) }
                catch {
                    if ($null -ne $WriteState) {
                        $WriteState['rowWritten'] = $false
                        $WriteState['writeUncertain'] = $true
                    }
                    throw
                }
            } finally { $stream.Dispose() }
        }
    } finally {
        if (-not $held -or $ioCompleted) {
            if ($held) { $mutex.ReleaseMutex() }
            $mutex.Dispose()
        } else {
            # Keep the mutex held (and un-disposed) until process exit so a still-running I/O worker
            # cannot race with any concurrent writer; OS process teardown ends both together.
            $script:heldInflightLedgerMutex = $mutex
        }
    }
}

if (-not ('MlvBoundedFileWrite' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Text;
using System.Threading;
public static class MlvBoundedFileWrite {
    public static void WriteUtf8NoBom(string path, string content, int timeoutMs) {
        if (timeoutMs <= 0) throw new TimeoutException("agy final-answer write budget exhausted before temp write");
        var sw = System.Diagnostics.Stopwatch.StartNew();
        Exception failure = null;
        int state = 0; // 0 = running, 1 = timed out (worker deletes temp), 2 = finished in time (caller owns temp)
        var done = new ManualResetEventSlim(false);
        string payload = content ?? string.Empty;
        var worker = new Thread(() => {
            try {
                // Encode inside the bounded worker so large payloads never overrun the caller's deadline budget.
                var bytes = new UTF8Encoding(false).GetBytes(payload);
                if (Volatile.Read(ref state) == 1) return;
                using (var fs = new FileStream(path, FileMode.Create, FileAccess.Write, FileShare.Delete)) {
                    const int chunk = 65536;
                    for (int offset = 0; offset < bytes.Length; offset += chunk) {
                        if (Volatile.Read(ref state) == 1) break;
                        int count = Math.Min(chunk, bytes.Length - offset);
                        fs.Write(bytes, offset, count);
                    }
                    if (Volatile.Read(ref state) == 0) fs.Flush();
                }
            } catch (Exception ex) {
                failure = ex;
            } finally {
                if (Interlocked.CompareExchange(ref state, 2, 0) == 1) {
                    try { if (File.Exists(path)) File.Delete(path); } catch {}
                }
                done.Set();
            }
        });
        worker.IsBackground = true;
        worker.Start();
        int remMs = Math.Max(0, timeoutMs - (int)Math.Min(int.MaxValue, sw.ElapsedMilliseconds));
        if (!done.Wait(remMs)) {
            if (Interlocked.CompareExchange(ref state, 1, 0) != 2) {
                throw new TimeoutException("agy final-answer temp write exceeded deadline");
            }
        }
        if (failure != null) throw failure;
    }

    public static void MoveReplace(string sourcePath, string destPath, int timeoutMs) {
        if (timeoutMs <= 0) throw new TimeoutException("agy final-answer write budget exhausted before move");
        Exception failure = null;
        int state = 0; // 0 = running, 1 = timed out, 2 = finished in time
        var done = new ManualResetEventSlim(false);
        var worker = new Thread(() => {
            try {
                if (Volatile.Read(ref state) == 1) return;
                File.Move(sourcePath, destPath, true);
            }
            catch (Exception ex) { failure = ex; }
            finally {
                if (Interlocked.CompareExchange(ref state, 2, 0) == 1) {
                    try { if (File.Exists(sourcePath)) File.Delete(sourcePath); } catch {}
                    try { if (File.Exists(destPath)) File.Delete(destPath); } catch {}
                }
                done.Set();
            }
        });
        worker.IsBackground = true;
        worker.Start();
        if (!done.Wait(timeoutMs)) {
            if (Interlocked.CompareExchange(ref state, 1, 0) != 2) {
                throw new TimeoutException("agy final-answer move exceeded deadline");
            }
        }
        if (failure != null) throw failure;
    }
}
'@
}

function Write-Utf8NoBomAtomic([string]$Path, [string]$Content, [long]$DeadlineQpc = 0) {
    # PR1145 r43 (luna r96 A1): remove shadowed duplicate above and honor optional DeadlineQpc inside Move retry loop.
    # PR1145 r46 (luna r99 A1): bound the temp-file WriteAllText call with MlvBoundedFileWrite when DeadlineQpc > 0,
    # and skip the finally cleanup if the temp write itself timed out (avoid blocking on a stalled share).
    if ($DeadlineQpc -gt 0 -and (Get-AgyRemainingMs $DeadlineQpc) -le 0) {
        throw [TimeoutException]::new('agy final-answer write budget exhausted before temp write')
    }
    $tmp = "$Path.$([guid]::NewGuid().ToString('N')).tmp"
    $tempWriteTimedOut = $false
    try {
        if ($DeadlineQpc -gt 0) {
            $writeRemMs = [int][math]::Min(2147483647.0, [math]::Floor((Get-AgyRemainingMs $DeadlineQpc)))
            try { [MlvBoundedFileWrite]::WriteUtf8NoBom($tmp, $Content, $writeRemMs) }
            catch [TimeoutException] { $tempWriteTimedOut = $true; throw }
        } else {
            [IO.File]::WriteAllText($tmp, $Content, [Text.UTF8Encoding]::new($false))
        }
        # CI-FLAKE-LANE-CONTAINMENT-OWNER-LOSS-MOVE-1: replacing a file that another process holds open
        # without FILE_SHARE_DELETE (a polling reader such as Python's open(), an AV scan, the indexer)
        # throws "Access to the path is denied" for as long as that handle lives. The lock is transient, and
        # one unretried throw turned a healthy lane into exitCode -999 / state=failed (PR #232, #272, #289).
        # Retry with a short bounded backoff; the final attempt's exception still propagates unchanged.
        $retry = [Diagnostics.Stopwatch]::StartNew(); $delayMs = 10
        while ($true) {
            if ($DeadlineQpc -gt 0 -and (Get-AgyRemainingMs $DeadlineQpc) -le 0) {
                throw [TimeoutException]::new('agy final-answer write budget exhausted before move')
            }
            try {
                if ($DeadlineQpc -gt 0) {
                    $moveRemMs = [int][math]::Min(2147483647.0, [math]::Floor((Get-AgyRemainingMs $DeadlineQpc)))
                    try { [MlvBoundedFileWrite]::MoveReplace($tmp, $Path, $moveRemMs) }
                    catch [TimeoutException] { $tempWriteTimedOut = $true; throw }
                    if ((Get-AgyRemainingMs $DeadlineQpc) -le 0) {
                        throw [TimeoutException]::new('agy final-answer write budget exhausted after move')
                    }
                } else {
                    [IO.File]::Move($tmp, $Path, $true)
                }
                break
            }
            catch [UnauthorizedAccessException], [IO.IOException] {
                if ($retry.ElapsedMilliseconds -ge 2000) { throw }
                $sleepMs = $delayMs
                if ($DeadlineQpc -gt 0) {
                    $remMs = [math]::Floor((Get-AgyRemainingMs $DeadlineQpc))
                    if ($remMs -le 0) { throw [TimeoutException]::new('agy final-answer write budget exhausted during retry') }
                    $sleepMs = [int][math]::Min($delayMs, [math]::Min(2147483647.0, $remMs))
                }
                Start-Sleep -Milliseconds $sleepMs; $delayMs = [Math]::Min($delayMs * 2, 200)
            }
        }
    } finally {
        if (-not $tempWriteTimedOut) {
            try { if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force } } catch {}
        }
    }
}

# Windows job ownership is established around an inert PowerShell host before that
# host receives any provider configuration. Descendants then inherit kill-on-close. This is the Claude-engine path, and (r13, Dot B2) the path of a
# Codex lane that carries -ImagePaths, because its image holds are released by job membership. A Codex lane with no image is still started without a job.
if (-not ('MlvLaneJob' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;
public static class MlvLaneJob {
  [StructLayout(LayoutKind.Sequential)] struct IO_COUNTERS { public UInt64 a,b,c,d,e,f; }
  [StructLayout(LayoutKind.Sequential)] struct BASIC_LIMIT {
    public Int64 PerProcessUserTimeLimit, PerJobUserTimeLimit;
    public UInt32 LimitFlags;
    public UIntPtr MinimumWorkingSetSize, MaximumWorkingSetSize;
    public UInt32 ActiveProcessLimit;
    public UIntPtr Affinity;
    public UInt32 PriorityClass, SchedulingClass;
  }
  [StructLayout(LayoutKind.Sequential)] struct EXTENDED_LIMIT {
    public BASIC_LIMIT BasicLimitInformation;
    public IO_COUNTERS IoInfo;
    public UIntPtr ProcessMemoryLimit, JobMemoryLimit, PeakProcessMemoryUsed, PeakJobMemoryUsed;
  }
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern IntPtr CreateJobObject(IntPtr attributes, string name);
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool SetInformationJobObject(IntPtr job, int infoClass, IntPtr info, uint length);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool CloseHandle(IntPtr handle);
  public static IntPtr CreateKillOnClose() {
    IntPtr job=CreateJobObject(IntPtr.Zero, null);
    if(job==IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateJobObject");
    EXTENDED_LIMIT value=new EXTENDED_LIMIT();
    value.BasicLimitInformation.LimitFlags=0x2000;
    int size=Marshal.SizeOf(value); IntPtr mem=Marshal.AllocHGlobal(size);
    try {
      Marshal.StructureToPtr(value,mem,false);
      if(!SetInformationJobObject(job,9,mem,(uint)size)) {
        int error=Marshal.GetLastWin32Error(); CloseHandle(job);
        throw new Win32Exception(error,"SetInformationJobObject");
      }
    } finally { Marshal.FreeHGlobal(mem); }
    return job;
  }
  public static void AssignOrThrow(IntPtr job, IntPtr process) {
    if(!AssignProcessToJobObject(job,process))
      throw new Win32Exception(Marshal.GetLastWin32Error(),"AssignProcessToJobObject");
  }
  // r13 (Dot B2): a tree kill that does not depend on the direct process being alive, and the job's own count of live members.
  [StructLayout(LayoutKind.Sequential)] struct BASIC_ACCOUNTING {
    public Int64 TotalUserTime, TotalKernelTime, ThisPeriodTotalUserTime, ThisPeriodTotalKernelTime;
    public UInt32 TotalPageFaultCount, TotalProcesses, ActiveProcesses, TotalTerminatedProcesses;
  }
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool TerminateJobObject(IntPtr job, uint exitCode);
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool QueryInformationJobObject(IntPtr job, int infoClass, out BASIC_ACCOUNTING info, uint length, IntPtr returned);
  public static void TerminateOrThrow(IntPtr job) {
    if(!TerminateJobObject(job,1)) throw new Win32Exception(Marshal.GetLastWin32Error(),"TerminateJobObject");
  }
  public static bool WaitJobEmpty(IntPtr job, int timeoutMs) {
    Stopwatch clock=Stopwatch.StartNew();
    bool first=true;
    while(true) {
      long elapsed=clock.ElapsedMilliseconds;
      if(!first && elapsed>=timeoutMs) return false;
      first=false;
      BASIC_ACCOUNTING info;
      if(!QueryInformationJobObject(job,1,out info,(uint)Marshal.SizeOf(typeof(BASIC_ACCOUNTING)),IntPtr.Zero))
        throw new Win32Exception(Marshal.GetLastWin32Error(),"QueryInformationJobObject");
      if(timeoutMs>0 && clock.ElapsedMilliseconds>=timeoutMs) return false;
      if(info.ActiveProcesses==0) return true;
      long left=timeoutMs-clock.ElapsedMilliseconds;
      if(left<=0) return false;
      Thread.Sleep((int)Math.Min(25, left));
    }
  }
  // r13 (Dot B2): an image hold whose readers are not known gone stays open until the lane PROCESS exits. Rooted here so that neither the end of a
  // caller's scope nor a finalizer can close it earlier.
  static readonly List<object> keptToProcessExit=new List<object>();
  public static void KeepToProcessExit(object item) { lock(keptToProcessExit) { keptToProcessExit.Add(item); } }
  // r14 (Dot B3): the descendants of a live process with no job, each already holding a handle, so a wait after the kill reads these exact processes and not a reused pid.
  // A descendant whose parent has already exited has no path from the root, so it is not found. Throws when the snapshot, or a descendant it found, cannot be read.
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] struct PROCESSENTRY32 {
    public UInt32 dwSize, cntUsage, th32ProcessID;
    public IntPtr th32DefaultHeapID;
    public UInt32 th32ModuleID, cntThreads, th32ParentProcessID;
    public Int32 pcPriClassBase;
    public UInt32 dwFlags;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst=260)] public string szExeFile;
  }
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern IntPtr CreateToolhelp32Snapshot(UInt32 flags, UInt32 processId);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern bool Process32FirstW(IntPtr snapshot, ref PROCESSENTRY32 entry);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern bool Process32NextW(IntPtr snapshot, ref PROCESSENTRY32 entry);
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool GetProcessTimes(IntPtr process, out Int64 creation, out Int64 exit, out Int64 kernel, out Int64 user);
  // r14 fix iteration 1 (adversary A1 on 1d4adafb): creation FILETIMEs, which are UTC. Process.StartTime is local time and runs backward when daylight time ends, so a real child read as older than its parent.
  static Int64 CreatedFileTime(Process p) { return CreatedFileTime(p.Handle); }
  static Int64 CreatedFileTime(IntPtr process) {
    Int64 creation,exit,kernel,user;
    if(!GetProcessTimes(process,out creation,out exit,out kernel,out user)) throw new Win32Exception(Marshal.GetLastWin32Error(),"GetProcessTimes");
    return creation;
  }
  public static bool StartedBeforeParent(Int64 kidCreated, Int64 parentCreated) { return kidCreated<parentCreated; }
  // r15 (Dot B5 = adversary A1 on 05e95288): the snapshot only names pids, and a pid can change hands before it is opened. The parent is read from the handle this object keeps,
  // the same one a later Kill or wait uses, so what was checked is what gets killed.
  [StructLayout(LayoutKind.Sequential)] struct PROCESS_BASIC_INFORMATION {
    public IntPtr ExitStatus, PebBaseAddress, AffinityMask, BasePriority, UniqueProcessId, InheritedFromUniqueProcessId;
  }
  [DllImport("ntdll.dll")]
  static extern int NtQueryInformationProcess(IntPtr process, int infoClass, out PROCESS_BASIC_INFORMATION info, int length, out int returned);
  [DllImport("ntdll.dll")]
  static extern int NtQueryInformationProcess(IntPtr process, int infoClass, out UInt64 info, int length, out int returned);
  static int ParentPidOf(IntPtr process) {
    PROCESS_BASIC_INFORMATION info; int returned;
    int status=NtQueryInformationProcess(process,0,out info,Marshal.SizeOf(typeof(PROCESS_BASIC_INFORMATION)),out returned);
    if(status<0) throw new Win32Exception(status,"NtQueryInformationProcess");
    return (int)info.InheritedFromUniqueProcessId.ToInt64();
  }
  // CONTAINMENT-KID-READ-ACCESS-DENIED-1: the reads above need only PROCESS_QUERY_LIMITED_INFORMATION, but Process.Handle opens PROCESS_ALL_ACCESS. A protected process
  // refuses that with 5, even to an elevated, debug-privileged account, and every Windows host keeps some whose parent pid is free (csrss, wininit: their smss instance
  // has exited). Hosted CI read 'ancestry-unreadable:kid-read:5' (PR 420, 766, 775); which process it read is UNKNOWN, since no receipt names it. A protected process
  // listed under a lane process that was handed its recycled parent pid is one possible mechanism, shown by injection only. Candidates are now read on a handle with only
  // that right.
  const uint PROCESS_QUERY_LIMITED_INFORMATION=0x1000;
  const int ERROR_INVALID_PARAMETER=87;
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern IntPtr OpenProcess(uint access, bool inheritHandle, int processId);
  // The kernel numbers every process in creation order (ProcessSequenceNumber, class 92), whatever the clock does; 0 = not read. A process numbered below the pid's
  // current holder existed before that holder, so the holder never created it: its recorded parent pid is a recycled one.
  static UInt64 SequenceOf(IntPtr process) {
    UInt64 sequence; int returned;
    return NtQueryInformationProcess(process,92,out sequence,8,out returned)<0 ? 0UL : sequence;
  }
  public static bool CreatedBeforeBySequence(UInt64 kidSequence, UInt64 parentSequence) { return kidSequence!=0 && parentSequence!=0 && kidSequence<parentSequence; }
  // r15 (Dot B5; adversary A2 = Dot B6): Members are the processes shown to be in the tree. Uncertain says why 'killed' would claim too much; the first reason found stands.
  //   ancestry-unreadable:<parent-read|kid-open|kid-read>:<error code>: a candidate, or a parent, could not be read; the site and the code say which read.
  //   older-than-parent: the parent matches and the child reads older. A backward clock step and a reused parent pid look the same, so it is neither killed nor called gone.
  //   descendant-unreachable: the snapshot saw a process under a pid whose holder has since gone, so that process cannot be shown to be in the tree, or to be gone.
  public sealed class DescendantWalk {
    public readonly List<Process> Members=new List<Process>();
    public string Uncertain;
    internal void Note(string why) { if(Uncertain==null) Uncertain=why; }
    internal void NoteIfAnyBelow(Dictionary<int,List<int>> kids, int id) { if(kids.ContainsKey(id)) Note("descendant-unreachable"); }
  }
  public static DescendantWalk SnapshotDescendants(Process root) {
    Dictionary<int,List<int>> kids=new Dictionary<int,List<int>>();
    IntPtr snap=CreateToolhelp32Snapshot(2,0);
    if(snap==new IntPtr(-1)) throw new Win32Exception(Marshal.GetLastWin32Error(),"CreateToolhelp32Snapshot");
    try {
      PROCESSENTRY32 e=new PROCESSENTRY32(); e.dwSize=(UInt32)Marshal.SizeOf(typeof(PROCESSENTRY32));
      if(!Process32FirstW(snap,ref e)) throw new Win32Exception(Marshal.GetLastWin32Error(),"Process32First");
      do {
        int parent=(int)e.th32ParentProcessID;
        if(!kids.ContainsKey(parent)) kids[parent]=new List<int>();
        kids[parent].Add((int)e.th32ProcessID);
      } while(Process32NextW(snap,ref e));
    } finally { CloseHandle(snap); }
    DescendantWalk seen=new DescendantWalk();
    Queue<Process> walk=new Queue<Process>(); walk.Enqueue(root);
    while(walk.Count>0) {
      Process parent=walk.Dequeue();
      if(!kids.ContainsKey(parent.Id)) continue;
      Int64 parentCreated; UInt64 parentSequence;
      // PR 771 hosted CI saw a bare 'ancestry-unreadable' it could not explain (merge ref 516350c5, job 128440611866). Each note below now names the read that failed and its error code (Win32, or the raw NTSTATUS for the parent-pid read); the outcome is unchanged (uncertain).
      try { parentCreated=CreatedFileTime(parent); parentSequence=SequenceOf(parent.Handle); } catch(Win32Exception ex) { seen.Note("ancestry-unreadable:parent-read:"+ex.NativeErrorCode); continue; }
      foreach(int id in kids[parent.Id]) {
        Process kid;
        try { kid=Process.GetProcessById(id); }
        catch(ArgumentException) { seen.NoteIfAnyBelow(kids,id); continue; }   // exited since the snapshot
        catch(Win32Exception ex) { seen.Note("ancestry-unreadable:kid-open:"+ex.NativeErrorCode); continue; }
        // Every read is on this query-limited handle. It holds the process, and so its pid, until the handle the kill and the wait use is open below, so the reads
        // and any later Kill or wait are about one process.
        IntPtr read=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,false,id);
        if(read==IntPtr.Zero) {
          int error=Marshal.GetLastWin32Error(); kid.Dispose();
          if(error==ERROR_INVALID_PARAMETER) { seen.NoteIfAnyBelow(kids,id); continue; }   // no process holds the pid: exited since the snapshot
          seen.Note("ancestry-unreadable:kid-read:"+error); continue;
        }
        try {
          int parentPid; Int64 created; UInt64 sequence;
          try {
            parentPid=ParentPidOf(read);
            created=CreatedFileTime(read);
            sequence=SequenceOf(read);
          }
          catch(Win32Exception ex) { seen.Note("ancestry-unreadable:kid-read:"+ex.NativeErrorCode); kid.Dispose(); continue; }
          if(parentPid!=parent.Id) { seen.NoteIfAnyBelow(kids,id); kid.Dispose(); continue; }   // the pid changed hands: this process was never in the tree
          // Older than the parent by the kernel's count: a recycled parent pid, never a child. What the snapshot lists under it has the same lineage, none of it this parent's.
          if(CreatedBeforeBySequence(sequence,parentSequence)) { kid.Dispose(); continue; }
          if(StartedBeforeParent(created,parentCreated)) { seen.Note("older-than-parent"); kid.Dispose(); continue; }
          // A member. Its own handle, the one Kill and the waits use, is opened while 'read' still holds the process.
          try { GC.KeepAlive(kid.Handle); }
          catch(InvalidOperationException) { seen.NoteIfAnyBelow(kids,id); kid.Dispose(); continue; }   // exited since the read
          catch(Win32Exception ex) { seen.Note("ancestry-unreadable:kid-read:"+ex.NativeErrorCode); kid.Dispose(); continue; }
          seen.Members.Add(kid); walk.Enqueue(kid);
        } finally { CloseHandle(read); }
      }
    }
    return seen;
  }
}
'@
}

# ---------------------------------------------------------------- resolve inputs
if (-not $WorkDir) { $WorkDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..')).Path }
$WorkDir = (Resolve-Path -LiteralPath $WorkDir).Path
# HOST-FSMONITOR-DAEMON-LEAK-1 (a): every lane the hub dispatches passes through here, whoever created its worktree (the hub's ad hoc setup
# scripts are not tracked). The board's core.fsmonitor=true is inherited by every linked worktree, and the first `git status` below would start a
# `git fsmonitor--daemon` that outlives the lane (65 of them, 61 GiB host commit, 2026-10-17). Worktree-scoped, refuses the main checkout, and
# fail-soft: a lane must never fail to launch over this.
try {
    . (Join-Path $PSScriptRoot 'lane-fsmonitor.ps1')
    $null = Disable-LaneWorktreeFsmonitor -WorkDir $WorkDir
    # r2 (opus r1 note 5): a relaunched worktree may already have a daemon; stop it (by worktree path, over its own IPC) once the config is off.
    $null = Stop-LaneWorktreeFsmonitor -WorkDir $WorkDir
} catch { }

# ---------------------------------------------------------------- 0.1 pre-flight (before any process, before any run dir)
# (a0) r7 (sol B3 / ADV-A3): every native wait on the lane budget (WaitForExit, both image-read CancelAfter) takes Int32 milliseconds. A
# budget above Int32.MaxValue ms was clamped to ONE capped wait whose expiry was booked as timedOut/124 with budget unspent. Instead of
# looping each wait, the accepted budget is capped where every remaining-ms value derives from it: 2147483 s * 1000 <= 2147483647 ms.
$MAX_TIMEOUT_SEC = 2147483
if ($TimeoutSec -gt $MAX_TIMEOUT_SEC) {
    throw "timeout-sec-too-large: -TimeoutSec $TimeoutSec exceeds $MAX_TIMEOUT_SEC (about 24.8 days, the largest budget a native Int32-millisecond wait can hold in one call)"
}
# (a) A codex lane can never be granted write access: no Claude hook is visible to codex exec,
# so nothing here could enforce NA-1..NA-10 against it. Keyed on ENGINE, not an enumerated list
# of lane names -- a new codex row (e.g. astra) refuses edits by construction, with nothing left
# to remember to add to a name list (that omission was the hole this rekey closes).
if ($AllowEdits -and $LANES[$Lane].engine -eq 'codex') {
    throw "codex-lane-never-edits: -Lane $Lane with -AllowEdits (no Claude hook is visible to codex exec)"
}
# (a2) VISUAL-JUDGE-TERRA-LANE-1: -ImagePaths is a codex-engine feature (`codex exec -i <FILE>`); the claude
# argv has no image flag, so a claude lane given one would silently judge nothing. Fail closed, typed, before any
# run dir or receipt exists. Every path must exist as a FileSystem file, be a .png or .jpg and carry no ',' (codex
# 0.160.1 splits an `-i` value on commas, so `strip,one.png` would attach two other files: adversary A1). The path is
# the NATIVE one (.ProviderPath: `Provider::C:/dir/x.png` would pass Test-Path but not File.Exists: A3). Hashing is NOT done
# here: the launch copies each image into the run dir and hashes THAT copy, so the receipt names the exact bytes the
# lane was handed even if the source is replaced after validation (A2). Keyed on ENGINE, not lane name.
$ImageAttachments = @()
# r4 B2: one held read handle per snapshot, kept open from the copy until the codex child has exited (never serialised into the receipt).
$ImageHolds = [System.Collections.Generic.List[object]]::new()
# r13 (Dot B2 on 01fa433d): what the receipt says about releasing those holds: 'released', or 'uncertain:<kill-failed|wait-timeout|tree-unreadable>'.
$imageHoldRelease = $null
# The inert host of a codex lane with images (see the launch below); $null on every other lane.
$codexImageHost = $null
$agyHost = $null
$codexHostSource = @'
$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest
$line=[Console]::In.ReadLine(); if([string]::IsNullOrEmpty($line)){exit 126}
$t=$line.Split('.')
function Text([int]$i){[Text.Encoding]::Unicode.GetString([Convert]::FromBase64String($t[$i]))}
function Fail([string]$kind,$err){
  $path=Text 0; $tmp=$path+'.'+[guid]::NewGuid().ToString('N')+'.tmp'
  [IO.File]::WriteAllText($tmp,"${kind}: $($err.Exception.GetBaseException().Message)",[Text.UTF8Encoding]::new($false)); [IO.File]::Move($tmp,$path); exit 127
}
$p=[Diagnostics.ProcessStartInfo]::new(); $p.WorkingDirectory=Text 2; $p.FileName=Text 3
for($i=4;$i -lt $t.Count;$i++){[void]$p.ArgumentList.Add((Text $i))}
$p.UseShellExecute=$false; $p.RedirectStandardInput=$true
try{$c=[Diagnostics.Process]::Start($p)}catch{Fail 'codex-start-failed' $_}
try{$b=[Convert]::FromBase64String($t[1]);$c.StandardInput.BaseStream.Write($b,0,$b.Length);$c.StandardInput.Close()}catch{Fail 'codex-stdin-write-failed' $_}
$c.WaitForExit(); exit $c.ExitCode
'@
$agyHostSource = @'
$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest
$line=[Console]::In.ReadLine(); if([string]::IsNullOrEmpty($line)){exit 126}
$t=$line.Split('.')
function Text([int]$i){[Text.Encoding]::Unicode.GetString([Convert]::FromBase64String($t[$i]))}
function Fail([string]$kind,$err){
  $baseErr = if ($err -is [System.Management.Automation.ErrorRecord]) { $err.Exception.GetBaseException() } elseif ($err -is [Exception]) { $err.GetBaseException() } else { $err }
  $detail = if ($baseErr -and $baseErr.Message) { $baseErr.Message } else { [string]$err }
  $detail = ($detail -replace '[\r\n]+', ' ').Trim()
  if ([string]::IsNullOrWhiteSpace($detail)) { $detail = 'unknown' }
  $msg="${kind}: $detail"
  $tagged="[mlv-agy-host:$(Text 5)] $msg"
  [Console]::Error.WriteLine($tagged)
  try{$path=Text 0; $tmp=$path+'.'+[guid]::NewGuid().ToString('N')+'.tmp'; [IO.File]::WriteAllText($tmp,$tagged,[Text.UTF8Encoding]::new($false)); [IO.File]::Move($tmp,$path,$true)}catch{}
  exit 127
}
$p=[Diagnostics.ProcessStartInfo]::new(); $p.WorkingDirectory=Text 2; $p.FileName=Text 3
for($i=6;$i -lt $t.Count;$i++){[void]$p.ArgumentList.Add((Text $i))}
$p.UseShellExecute=$false; $p.RedirectStandardInput=$true
$dl=[long](Text 4)
if([Diagnostics.Stopwatch]::GetTimestamp() -ge $dl){Fail 'agy-timeout-before-start' ([TimeoutException]::new('launch-budget-exhausted'))}
try{$c=[Diagnostics.Process]::Start($p)}catch{Fail 'agy-start-failed' $_}
if([Diagnostics.Stopwatch]::GetTimestamp() -ge $dl){try{$c.Kill($true)}catch{}; Fail 'agy-timeout-before-start' ([TimeoutException]::new('launch-budget-exhausted'))}
try{$b=[Convert]::FromBase64String($t[1]);$c.StandardInput.BaseStream.Write($b,0,$b.Length);$c.StandardInput.Close()}catch{Fail 'agy-stdin-write-failed' $_}
$c.WaitForExit(); exit $c.ExitCode
'@
$IMAGE_READER_KILL_WAIT_MS = 15000
# r13 (Dot B2): the readers of a snapshot are the members of the lane's job, not the direct process: a descendant that was handed the path can outlive
# its parent. The tree kill runs whether or not the direct process has exited, and only the job reporting no live member answers 'released'. Never throws.
function Stop-CodexImageReaderTree {
    param([IntPtr]$Job)
    if ($Job -eq [IntPtr]::Zero) { return 'uncertain:tree-unreadable' }
    try { [MlvLaneJob]::TerminateOrThrow($Job) } catch { return 'uncertain:kill-failed' }
    try {
        if (-not ([MlvLaneJob]::WaitJobEmpty($Job, $IMAGE_READER_KILL_WAIT_MS))) { return 'uncertain:wait-timeout' }
    } catch { return 'uncertain:tree-unreadable' }
    return 'released'
}
# Closes the holds on 'released'; on any uncertain outcome they stay open until this process exits, so a reader still alive keeps seeing the held bytes.
function Complete-CodexImageHolds {
    param([Parameter(Mandatory = $true)][string]$Outcome)
    foreach ($hold in $ImageHolds) {
        if ($Outcome -eq 'released') { try { $hold.Dispose() } catch { } } else { [MlvLaneJob]::KeepToProcessExit($hold) }
    }
    $ImageHolds.Clear()
}
# r14 (Dot B3 on afdc228b): a Codex lane with no image has no job, so when its launch path throws only this can stop the child, and only the child's own tree can be reached.
# The answer is what was observed, never what was attempted: 'killed' = the child and every descendant seen before the kill were each seen to exit within the bound.
# 'uncertain:<already-exited|kill-failed|wait-timeout|tree-unreadable|ancestry-unreadable|older-than-parent|descendant-unreachable>' = they are not known to be gone. A child that has already
# exited leaves its descendants out of reach, so that is uncertainty and not a clean stop. A descendant whose parent had already exited is not seen, so 'killed' makes no claim about it.
# r15 (Dot B5): only a process the walk showed to be in the tree is killed here; the root's Kill($true) is the runtime's own walk. Never throws.
$codexDirectChildStop = $null
$CODEX_DIRECT_KILL_WAIT_MS = 15000
function Stop-CodexDirectChildTree {
    param([Parameter(Mandatory = $true)][System.Diagnostics.Process]$Proc, [Parameter(Mandatory = $true)][double]$LimitMs)
    $clock = [System.Diagnostics.Stopwatch]::StartNew()
    try { if ($Proc.HasExited) { return 'uncertain:already-exited' } } catch { return 'uncertain:tree-unreadable' }
    # Before the kill: afterwards the parents are gone and the tree cannot be walked. A snapshot that fails still leaves the kill to do.
    $treeWalk = $null
    try { $treeWalk = [MlvLaneJob]::SnapshotDescendants($Proc) } catch { $treeWalk = $null }
    try { $Proc.Kill($true) } catch { return 'uncertain:kill-failed' }
    if ($null -eq $treeWalk) { return 'uncertain:tree-unreadable' }
    $members = @($treeWalk.Members)
    # r14 fix iteration 1 (adversary A1 on 1d4adafb): Kill($true) walks the tree with local start times, so across the end of daylight time it can miss a real descendant. Everything the walk showed to be in the tree is killed here too.
    foreach ($member in $members) {
        try { if (-not $member.HasExited) { $member.Kill() } } catch { return 'uncertain:kill-failed' }
    }
    foreach ($member in (@($Proc) + $members)) {
        $leftMs = [int][math]::Max(0.0, [math]::Floor($LimitMs - $clock.Elapsed.TotalMilliseconds))
        try { if (-not ($member.WaitForExit($leftMs))) { return 'uncertain:wait-timeout' } } catch { return 'uncertain:tree-unreadable' }
    }
    if ($treeWalk.Uncertain) { return "uncertain:$($treeWalk.Uncertain)" }
    return 'killed'
}
function Stop-AgyJobTree {
    param([Parameter(Mandatory = $true)][IntPtr]$Job, [Parameter(Mandatory = $true)][long]$DeadlineQpc, [switch]$OnlyIfActive)
    if ($Job -eq [IntPtr]::Zero) { return 'uncertain:tree-unreadable' }
    $isEmpty = $false
    try {
        if ($OnlyIfActive) { $isEmpty = [MlvLaneJob]::WaitJobEmpty($Job, 0) }
    } catch {
        return 'uncertain:tree-unreadable'
    }
    if ($OnlyIfActive -and $isEmpty) {
        if ((Get-AgyRemainingMs $DeadlineQpc) -le 0) { return 'uncertain:wait-timeout' }
        return 'empty'
    }
    try { [MlvLaneJob]::TerminateOrThrow($Job) } catch { return 'uncertain:kill-failed' }
    $remWait = [int][math]::Min(15000.0, [math]::Floor((Get-AgyRemainingMs $DeadlineQpc)))
    if ($remWait -le 0) { return 'uncertain:wait-timeout' }
    try {
        if (-not [MlvLaneJob]::WaitJobEmpty($Job, $remWait)) { return 'uncertain:wait-timeout' }
    } catch {
        return 'uncertain:tree-unreadable'
    }
    if ((Get-AgyRemainingMs $DeadlineQpc) -le 0) { return 'uncertain:wait-timeout' }
    return 'killed'
}
# `pwsh -File` cannot bind an array: it hands over ONE string, and a second path would bind positionally to
# -PromptFile. '|' is not a legal Windows file-name character, so it is an unambiguous separator inside a
# single -ImagePaths value (`-ImagePaths 'a.png|b.png'`); a real array from `&`/dot-calls works unchanged.
# r2 adversary A1: an empty or blank element is NOT silently dropped. Dropping it let `-ImagePaths ' '` / `'||'` reach a claude
# lane (or a codex lane) as "no images", bypassing the engine refusal and judging nothing. Any supplied element must be a path.
$ImagePathsGiven = @($ImagePaths | ForEach-Object { [string]$_ -split '\|' })
if ($ImagePathsGiven.Count -gt 0) {
    if ($LANES[$Lane].engine -ne 'codex') {
        throw "image-paths-codex-only: -Lane $Lane is a $($LANES[$Lane].engine)-engine lane; -ImagePaths is accepted only by codex-engine lanes"
    }
    foreach ($imagePath in $ImagePathsGiven) {
        if ([string]::IsNullOrWhiteSpace($imagePath)) {
            throw "image-path-empty: -ImagePaths carries an empty entry (a stray '|' or a blank value); every entry must be a file path"
        }
        if (-not (Test-Path -LiteralPath $imagePath -PathType Leaf)) {
            throw "image-path-missing: -ImagePaths entry is not an existing file: $imagePath"
        }
        $imageResolved = Resolve-Path -LiteralPath $imagePath
        if ($imageResolved.Provider.Name -ne 'FileSystem') {
            throw "image-path-missing: -ImagePaths entry is not on the FileSystem provider ($($imageResolved.Provider.Name)): $imagePath"
        }
        $imageFull = $imageResolved.ProviderPath
        $imageExt = [System.IO.Path]::GetExtension($imageFull).ToLowerInvariant()
        if ($imageExt -ne '.png' -and $imageExt -ne '.jpg') {
            throw "image-path-bad-extension: -ImagePaths accepts only .png or .jpg (got '$imageExt'): $imageFull"
        }
        if ($imageFull.Contains(',')) {
            throw "image-path-bad-character: -ImagePaths entry contains ',' (codex splits an -i value on commas); copy the file to a name without one: $imageFull"
        }
        $ImageAttachments += [ordered]@{ source = $imageFull; path = $null; sha256 = $null; bytes = $null; ext = $imageExt; consumedVerified = $null }
    }
}
# BEGIN Copy-ImageSnapshot (VISUAL-JUDGE-TERRA-LANE-1 r2, adversary A2 + A3)
# Copies Source to Dest in 256 KiB chunks, hashing the very bytes it writes (one read, so sha256/bytes cannot drift from the copy), and
# checks Clock against LimitMs between chunks so a slow share spends the lane's -TimeoutSec budget instead of an unbounded wall (A3).
# Plain .NET streams only: Get-Item without -Force throws on a Hidden snapshot (A2). A failed copy deletes ONLY the partial file this
# call created (pass-2b A1: a Dest that already existed, e.g. the caller's own file, is never touched). The source is read through an
# overlapped FileStream and every read carries a CancellationToken that fires at the deadline, so a read that never returns is cut at
# the lane budget instead of holding the lane (pass-2b A2). The deadline is raised as a TimeoutException, the type the lane books as
# timedOut=true / exit 124 (launch-budget-exhausted uses the same one; pass-2b A3).
# r4 B1 (sol): the destination is opened with FileOptions.DeleteOnClose and share None, so a failed copy is cleaned up BY THE HANDLE
# this call owns -- never by path after the handle is gone (a path delete could remove a file someone moved into the name in that
# window). The delete-on-close flag is cleared through the handle (FileDispositionInfoEx, ON_CLOSE without DELETE) only once the copy is
# complete. r4 B2 (sol): the success result carries a HELD read handle on the snapshot (FileShare.Read: no writer, no delete, so a write
# through any hard link fails) that the caller keeps open until the codex child has exited, then re-hashes (Get-ImageHoldDigest).
# The held handle is opened after the writer closes and its digest is compared with the copy's, so a write that slipped into that gap is
# a typed `image-snapshot-mutated` failure, not a silent pass.
# r3 scope statement: only the source READ is cancellable. The source open, the destination open/write and the flush are synchronous, so
# this is NOT a universal hard-I/O deadline.
# r3 G2: every other I/O failure is typed with the `image-path-` prefix the validation refusals use, so a failed receipt greps the same:
#   image-path-missing: source vanished before snapshot (<source>)    the source was deleted between validation and launch
#   image-path-unreadable: <reason> (<source>)                        the source is locked / unreadable / a read failed
#   image-path-snapshot-collision: ... (<source>)                    the destination path IS the source file (refused before any open)
#   image-path-snapshot-exists: ... (<dest>)                          the destination already existed (left untouched, never deleted)
#   image-snapshot-mutated: ... (<dest>)                             the held snapshot's bytes differ from the digest taken at copy time
#   image-path-snapshot-failed: <reason> (<dest>)                     destination write / flush / close failed
#   image-path-snapshot-unreadable: <reason> (<dest>)                 r5: the held snapshot could not be read back (an I/O error, not a mismatch)
#   image-path-reparse-ancestor: ... (<path>)                         r5: the resolved snapshot path has a reparse point in its ancestry
#   image-digest-timeout: ...                                         r5: a digest read ran past the lane budget (TimeoutException -> timeout/124)
#   image-path-noncanonical: ...                                      r7: the resolved path, once \\?\ is removed, would open a different object
#   image-path-bad-character: ... a cmd.exe metacharacter ...        r7 (sol B1) / r8 (ADV-A1): cmd.exe (the codex .cmd shim) would rewrite the -i argument
#   image-args-too-long: ...                                          r8 (ADV-A2): the codex command line would exceed what cmd.exe accepts
# r7 (sol B1): ProcessStartInfo quotes an argument only when it has a space or a quote, and the codex launcher is a .cmd shim that forwards
# %*, so cmd.exe expands %VAR%, drops '^' and splits at '&' in the attached path. Measured on this host: C:\x\%OS%\f.png reached the child
# as C:\x\Windows_NT\f.png and C:\x\a^b\f.png as C:\x\ab\f.png. The held snapshot would verify while codex read another file: refuse.
# r8 (ADV-A1): the refused set is the CLASS cmd.exe can rewrite in an argument the shim forwards via %*, not a list of observed cases:
#   %        expanded in the command-line and batch phases, quoted or not
#   !        expanded (or, unpaired, deleted) by delayed expansion, quoted or not. Delayed expansion is on for every batch the host runs when
#            HKCU or HKLM 'Software\Microsoft\Command Processor\DelayedExpansion' is 1 (no /V:ON is needed), or when the shim turns it on.
#            Measured: C:\x\!OS!\f.png -> C:\x\Windows_NT\f.png under /V:ON, and unchanged with it off. So '!' is refused exactly when
#            Test-CmdDelayedExpansion says delayed expansion can be on for the codex shim (-RefuseBang), NOT unconditionally: the default
#            -RunDir is under C:\!Layi Wkspc\MLV-App, and an unconditional refusal made every default image launch refuse its own snapshot
#            (r8 iteration-2 adversary A1 on 0f0450d7).
#   ^ & | < > the escape and the command separators / redirections of an unquoted argument
#   ( )      block delimiters; measured unchanged through today's npm shim, refused because a shim that forwards %* inside a block splits on ')'
#   "        quote state: toggles whether every character after it is special
# '|', '<', '>' and '"' cannot occur in a Windows file name, so for them this is defence in depth. Every other file-name-legal character
# (space # $ ' + , - . ; = @ [ ] _ ` { } ~) was measured to reach the child unchanged; ',' is refused separately (codex splits on it).
# r12 (Dot item 4 on c4f381a7): since r11 the codex launch is a direct CreateProcess, never cmd.exe, so the launch path no longer applies this
# pattern or the '!' rule (Copy-ImageSnapshot -RefuseCmdMeta/-RefuseBang $false); both stay here, fail closed by default, for a cmd.exe transport.
$IMAGE_CMD_META_PATTERN = '[%^&|<>()"]'
$IMAGE_CMD_META_TEXT = "a cmd.exe metacharacter (% ^ & | < > ( ) or a double quote; codex is launched through a .cmd shim, and cmd.exe rewrites them -- choose a run dir without them)"
$IMAGE_CMD_BANG_TEXT = "'!' while cmd.exe delayed expansion can be on for the codex shim (Command Processor\DelayedExpansion, or the shim enables it), which rewrites it -- choose a run dir without '!'"
if (-not ('MlvImageSnap' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
public static class MlvImageSnap {
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool SetFileInformationByHandle(SafeFileHandle h, int infoClass, ref uint info, uint size);
  // FileDispositionInfoEx (21) with FILE_DISPOSITION_FLAG_ON_CLOSE (8) and no DELETE (1): cancels the delete-on-close the handle was opened with.
  public static void KeepOnClose(SafeFileHandle h) {
    uint flags = 8;
    if (!SetFileInformationByHandle(h, 21, ref flags, 4)) throw new Win32Exception(Marshal.GetLastWin32Error(), "SetFileInformationByHandle(FileDispositionInfoEx)");
  }
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern uint GetFinalPathNameByHandleW(SafeFileHandle h, StringBuilder buf, uint len, uint flags);
  // r5 B1 (sol A1): the path of the OBJECT the handle holds, with every junction/symlink in the chain already resolved (VOLUME_NAME_DOS),
  // minus the long-path prefix so codex gets an ordinary path (the UNC form becomes \\server\share\...).
  public static string FinalPath(SafeFileHandle h) {
    var sb = new StringBuilder(1024);
    uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0);
    if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0); }
    if (n == 0) throw new Win32Exception(Marshal.GetLastWin32Error(), "GetFinalPathNameByHandle");
    return StripVerbatim(sb.ToString());
  }
  // r7 (opus B1 = sol B2, ADV-A1): removing the \\?\ prefix hands the path back to Win32 normalization, which drops a trailing '.' from a
  // segment. A held object in a native directory `judge.` would then be named by a string that opens the ordinary sibling `judge`. So the
  // stripped string must already be canonical (GetFullPath returns it unchanged, ordinal); otherwise it names some other object: refuse.
  public static string StripVerbatim(string p) {
    string r = p;
    if (p.StartsWith("\\\\?\\UNC\\", StringComparison.Ordinal)) r = "\\\\" + p.Substring(8);
    else if (p.StartsWith("\\\\?\\", StringComparison.Ordinal)) r = p.Substring(4);
    string full = System.IO.Path.GetFullPath(r);
    if (!string.Equals(full, r, StringComparison.Ordinal)) {
      throw new System.IO.IOException("image-path-noncanonical: the held image snapshot's resolved path '" + p + "' is not canonical once its \\\\?\\ prefix is removed (Win32 would open '" + full + "'), so codex could read a different file");
    }
    return r;
  }
}
'@
}
# Re-reads a held snapshot from the start through the handle itself and returns its digest.
# r5 H1 (sol/ADV-A2): every read is cancellable and checked against Clock/LimitMs (the hold is opened FileOptions.Asynchronous), so a
# stalled share ends as a TimeoutException (`image-digest-timeout`) instead of holding the lane. Any other failure propagates as the raw I/O error.
function Get-ImageHoldDigest {
    param([System.IO.FileStream]$Hold, [System.Diagnostics.Stopwatch]$Clock, [double]$LimitMs)
    $h = [System.Security.Cryptography.SHA256]::Create()
    try {
        $null = $Hold.Seek(0, [System.IO.SeekOrigin]::Begin)
        $b = New-Object byte[] 262144; $len = [long]0
        while ($true) {
            $remainingMs = $LimitMs - $Clock.Elapsed.TotalMilliseconds
            if ($remainingMs -le 0) { throw [System.TimeoutException]::new("image-digest-timeout: re-reading the held image snapshot spent the lane's -TimeoutSec budget") }
            $cts = [System.Threading.CancellationTokenSource]::new()
            try {
                $cts.CancelAfter([int][math]::Min(2147483647.0, [math]::Ceiling($remainingMs)))
                $n = $Hold.ReadAsync($b, 0, $b.Length, $cts.Token).GetAwaiter().GetResult()
            } catch {
                if ($cts.IsCancellationRequested -or $Clock.Elapsed.TotalMilliseconds -ge $LimitMs -or $_.Exception.GetBaseException() -is [System.OperationCanceledException]) {
                    throw [System.TimeoutException]::new("image-digest-timeout: a read of the held image snapshot did not return inside the lane's -TimeoutSec budget")
                }
                throw
            } finally { $cts.Dispose() }
            if ($n -le 0) { break }
            [void]$h.TransformBlock($b, 0, $n, $null, 0); $len += $n
            # hold-digest-read-tick
        }
        [void]$h.TransformFinalBlock($b, 0, 0)
        return [pscustomobject]@{ sha256 = ([System.BitConverter]::ToString($h.Hash).Replace('-', '').ToLowerInvariant()); bytes = $len }
    } finally { $h.Dispose() }
}
# r5 B1: the first ancestor directory of Path that is a reparse point (junction / symlink / mount point), or $null. The hold is opened
# with a name that may pass through one; GetFinalPathNameByHandle resolves it, so a non-null answer for the RESOLVED path is anomalous.
function Get-ImageReparseAncestor {
    param([string]$Path)
    $dir = [System.IO.Path]::GetDirectoryName($Path)
    while (-not [string]::IsNullOrEmpty($dir)) {
        if (([System.IO.File]::GetAttributes($dir) -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { return $dir }
        $dir = [System.IO.Path]::GetDirectoryName($dir)
    }
    return $null
}
function Get-ImageIoException {
    param([System.Management.Automation.ErrorRecord]$Err, [string]$Source, [string]$Dest, [string]$Side)
    $base = $Err.Exception.GetBaseException()
    if ($base -is [System.TimeoutException]) { return $base }
    if ($Side -eq 'dest') {
        if ($base -is [System.IO.IOException] -and [System.IO.File]::Exists($Dest) -and (($base.HResult -band 0xFFFF) -eq 80 -or ($base.HResult -band 0xFFFF) -eq 183)) {   # ERROR_FILE_EXISTS / ERROR_ALREADY_EXISTS, locale-independent
            return [System.IO.IOException]::new("image-path-snapshot-exists: the image snapshot destination already exists and was left untouched ($Dest): $($base.Message)")
        }
        return [System.IO.IOException]::new("image-path-snapshot-failed: $($base.Message) ($Dest)")
    }
    if ($base -is [System.IO.FileNotFoundException] -or $base -is [System.IO.DirectoryNotFoundException]) {
        return [System.IO.IOException]::new("image-path-missing: source vanished before snapshot ($Source)")
    }
    return [System.IO.IOException]::new("image-path-unreadable: $($base.Message) ($Source)")
}
function Copy-ImageSnapshot {
    # -RefuseBang: refuse '!' in the resolved path (the launcher passes Test-CmdDelayedExpansion's answer; unset = refuse, fail closed).
    # -RefuseCmdMeta (r12): refuse the cmd.exe metacharacters only when cmd.exe would forward the path; unset = refuse (fail closed). The
    # codex launch is a direct CreateProcess and passes $false.
    param([string]$Source, [string]$Dest, [System.Diagnostics.Stopwatch]$Clock, [double]$LimitMs, [bool]$RefuseBang = $true, [bool]$RefuseCmdMeta = $true)
    if ([string]::Equals([System.IO.Path]::GetFullPath($Source), [System.IO.Path]::GetFullPath($Dest), [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "image-path-snapshot-collision: the image snapshot path is the source file itself: $Source"
    }
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $in = $null; $out = $null; $hold = $null; $total = [long]0; $ok = $false; $created = $false; $finalPath = $null
    try {
        try {
            $in = [System.IO.FileStream]::new($Source, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read, 4096, [System.IO.FileOptions]::Asynchronous)
        } catch { throw (Get-ImageIoException -Err $_ -Source $Source -Dest $Dest -Side 'source') }
        try {
            $out = [System.IO.FileStream]::new($Dest, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None, 4096, [System.IO.FileOptions]::DeleteOnClose)
        } catch { throw (Get-ImageIoException -Err $_ -Source $Source -Dest $Dest -Side 'dest') }
        # $created turns true only AFTER CreateNew succeeded: a destination that already existed is never this call's to delete (Grok G3).
        $created = $true
        $buf = New-Object byte[] 262144
        while ($true) {
            $remainingMs = $LimitMs - $Clock.Elapsed.TotalMilliseconds
            if ($remainingMs -le 0) { throw [System.TimeoutException]::new("image-copy-timeout: copying the image snapshot spent the lane's -TimeoutSec budget: $Source") }
            $cts = [System.Threading.CancellationTokenSource]::new()
            try {
                $cts.CancelAfter([int][math]::Min(2147483647.0, [math]::Ceiling($remainingMs)))
                $n = $in.ReadAsync($buf, 0, $buf.Length, $cts.Token).GetAwaiter().GetResult()
            } catch {
                if ($cts.IsCancellationRequested -or $Clock.Elapsed.TotalMilliseconds -ge $LimitMs -or $_.Exception.GetBaseException() -is [System.OperationCanceledException]) {
                    throw [System.TimeoutException]::new("image-copy-timeout: a read of the image snapshot source did not return inside the lane's -TimeoutSec budget: $Source")
                }
                throw (Get-ImageIoException -Err $_ -Source $Source -Dest $Dest -Side 'source')
            } finally { $cts.Dispose() }
            if ($n -le 0) { break }
            try { $out.Write($buf, 0, $n) } catch { throw (Get-ImageIoException -Err $_ -Source $Source -Dest $Dest -Side 'dest') }
            [void]$sha.TransformBlock($buf, 0, $n, $null, 0)
            $total += $n
            # copy-loop-tick
        }
        [void]$sha.TransformFinalBlock($buf, 0, 0)
        $copySha = ([System.BitConverter]::ToString($sha.Hash).Replace('-', '').ToLowerInvariant())
        # Flush, cancel delete-on-close and close are part of the copy: a quota failure at close must fail the copy (typed), not escape
        # from the finally below. Until KeepOnClose has run, closing the handle deletes the partial file BY HANDLE (r4 B1).
        try { $out.Flush(); [MlvImageSnap]::KeepOnClose($out.SafeFileHandle); $out.Dispose() } catch { throw (Get-ImageIoException -Err $_ -Source $Source -Dest $Dest -Side 'dest') }
        # r4 B2: hold the snapshot read-only (FileShare.Read: no writer, no delete) from here until the caller releases it, then prove the
        # held bytes are the bytes that were hashed while copying. The file is no longer delete-on-close, so a mismatch is reported, not deleted.
# writer-closed-pre-hold-tick
        try {
            $hold = [System.IO.FileStream]::new($Dest, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read, 4096, [System.IO.FileOptions]::Asynchronous)
        } catch { throw (Get-ImageIoException -Err $_ -Source $Source -Dest $Dest -Side 'dest') }
        # r5 B2 (sol/ADV-A3): a digest I/O failure is a typed image-path error (never a raw exception), and a deadline is the lane's timeout.
        try {
            $held = Get-ImageHoldDigest -Hold $hold -Clock $Clock -LimitMs $LimitMs
        } catch {
            $hb = $_.Exception.GetBaseException()
            if ($hb -is [System.TimeoutException]) { throw $hb }
            throw [System.IO.IOException]::new("image-path-snapshot-unreadable: the held image snapshot could not be read back: $($hb.Message) ($Dest)")
        }
        if ($held.sha256 -ne $copySha -or $held.bytes -ne $total) {
            throw [System.IO.IOException]::new("image-snapshot-mutated: the image snapshot changed between the copy and the hold (copied $copySha/$total bytes, held $($held.sha256)/$($held.bytes) bytes) ($Dest)")
        }
        # r5 B1 (sol A1): hand codex the path of the OBJECT this handle holds (junctions resolved), not the name the copy went through. A
        # pathname that crosses a junction can be retargeted between the hold and codex's open; the resolved path cannot, because every
        # directory in it is an ancestor of a file this handle keeps open (Windows refuses to rename or replace such a directory).
        try {
            $finalPath = [MlvImageSnap]::FinalPath($hold.SafeFileHandle)
            $reparse = Get-ImageReparseAncestor -Path $finalPath
        } catch {
            $fb = $_.Exception.GetBaseException()
            if ($fb.Message.StartsWith('image-path-noncanonical:', [System.StringComparison]::Ordinal)) { throw $fb }
            throw [System.IO.IOException]::new("image-path-snapshot-failed: could not resolve the held image snapshot path: $($fb.Message) ($Dest)")
        }
        if ($null -ne $reparse) { throw [System.IO.IOException]::new("image-path-reparse-ancestor: the resolved image snapshot path has a reparse point in its ancestry ($reparse) ($finalPath)") }
        if ($finalPath.Contains(',')) { throw [System.IO.IOException]::new("image-path-bad-character: the resolved image snapshot path contains ',' (codex splits an -i value on commas): $finalPath") }
        if ($RefuseCmdMeta -and $finalPath -match $IMAGE_CMD_META_PATTERN) { throw [System.IO.IOException]::new("image-path-bad-character: the resolved image snapshot path contains ${IMAGE_CMD_META_TEXT}: $finalPath") }
        if ($RefuseBang -and $finalPath.Contains('!')) { throw [System.IO.IOException]::new("image-path-bad-character: the resolved image snapshot path contains ${IMAGE_CMD_BANG_TEXT}: $finalPath") }
        $ok = $true
    } finally {
        # Each handle is released on its own, so one Dispose that throws can neither replace the original error nor skip the other
        # handle (pass-4 A3). There is NO delete by path here: a partial destination is removed by closing its delete-on-close handle (r4 B1).
        if ($null -ne $out) { try { $out.Dispose() } catch { } }
        if ($null -ne $in) { try { $in.Dispose() } catch { } }
        if (-not $ok -and $null -ne $hold) { try { $hold.Dispose() } catch { } }
    }
    return [pscustomobject]@{ sha256 = $copySha; bytes = $total; Hold = $hold; Path = $finalPath }
}
# END Copy-ImageSnapshot
# BEGIN Assert-CodexCommandLineFits (VISUAL-JUDGE-TERRA-LANE-1 r8, adversary ADV-A2)
# Every accepted -ImagePaths entry adds one `-i <path>` pair, and a codex launch through a .cmd/.bat shim is bounded by cmd.exe's 8191-character
# line, so enough images made cmd.exe answer "The command line is too long." and nothing ran. The length is computed EXACTLY as .NET builds it from
# ProcessStartInfo.ArgumentList ("<FileName>" then each argument, quoted and backslash-escaped only when it is empty or carries whitespace or a quote:
# PasteArguments.AppendArgument), and refused, typed, before the child is started. The shim's own expanded line (`... "%_prog%" "%dp0%\...\codex.js" %*`)
# is longer than the line .NET hands it, so a reserve of (FileName length + 512) is kept: measured on this host, an npm-shaped shim whose path is
# 101 characters launched an outer line of 7996 characters and failed at 7997 (195 characters of shim overhead; the reserve there is 613).
# A native executable is held to CreateProcess's 32767-character limit instead.
# r8 iteration 2 (adversary A1 on 7ba1883b): the computed length is the length BEFORE cmd.exe expands it. Through a shim, %NAME% in ANY argument
# (-ModelOverride, -C, -o, an MCP name ...) is replaced by the variable's value, quoted or not, and with :~ / :a=b modifiers its length is not
# knowable from the argument, so `-ModelOverride '%PAD%'` measured 332 characters before expansion and 8419 after: the guard accepted, cmd.exe refused.
# Through a shim an argument carrying '%' is therefore refused (codex-arg-cmd-expansion), and so is one carrying '!' whenever delayed expansion
# can be on (Test-CmdDelayedExpansion). '!' is NOT refused unconditionally here: every run dir under C:\!Layi Wkspc puts one in `-o`, and with
# delayed expansion off cmd.exe passes it through unchanged (measured, probe-cmd-meta.txt). Every other cmd.exe rewrite only removes characters
# ('^') or splits the line ('&', '|', '<', '>'), so it cannot make the line longer than counted.
$CMD_LINE_LIMIT_SHIM = 8191
$CMD_LINE_LIMIT_NATIVE = 32766
$CMD_SHIM_RESERVE = 512
function Get-NativeCommandLineLength {
    param([Parameter(Mandatory = $true)][string]$Exe, [string[]]$Argv = @())
    $n = $Exe.Length + 2
    foreach ($a in @($Argv)) {
        $s = [string]$a
        $n++
        # .NET's ContainsNoWhitespaceOrQuotes is char.IsWhiteSpace or '"'; the .NET regex class \s is the same set.
        if ($s.Length -gt 0 -and $s -notmatch '[\s"]') { $n += $s.Length; continue }
        $n += 2
        $i = 0
        while ($i -lt $s.Length) {
            $c = $s[$i]; $i++
            if ($c -eq [char]'\') {
                $bs = 1
                while ($i -lt $s.Length -and $s[$i] -eq [char]'\') { $i++; $bs++ }
                if ($i -eq $s.Length) { $n += 2 * $bs }
                elseif ($s[$i] -eq [char]'"') { $n += 2 * $bs + 2; $i++ }
                else { $n += $bs }
                continue
            }
            if ($c -eq [char]'"') { $n += 2; continue }
            $n++
        }
    }
    return $n
}
function Get-CmdRegistryDelayedExpansion {
    # r9 (sol B1): the EFFECTIVE registry setting, not "either hive". cmd.exe /? on this host:
    #   "HKEY_LOCAL_MACHINE\Software\Microsoft\Command Processor\DelayedExpansion and/or
    #    HKEY_CURRENT_USER\Software\Microsoft\Command Processor\DelayedExpansion to either 0x1 or 0x0. The user specific setting takes
    #    precedence over the machine setting. The command line switches take precedence over the registry settings."
    # So HKCU decides when it holds the value; HKLM decides only when HKCU does not. A missing key or value is "not set" (next hive); a value
    # that is not an integer, or a read that fails for any other reason, is unknowable and counts as ON (fail closed).
    foreach ($hive in 'HKCU:', 'HKLM:') {
        try {
            $props = Get-ItemProperty -LiteralPath "$hive\Software\Microsoft\Command Processor" -ErrorAction Stop
        } catch {
            if ($_.Exception -is [System.Management.Automation.ItemNotFoundException]) { continue }
            return $true
        }
        $p = if ($null -ne $props) { $props.PSObject.Properties['DelayedExpansion'] } else { $null }
        if ($null -eq $p) { continue }
        $v = $p.Value
        if ($v -is [int] -or $v -is [long] -or $v -is [uint32] -or $v -is [uint64]) { return ([int64]$v -ne 0) }
        return $true
    }
    return $false
}
function Test-CmdShimTextEnablesDelayedExpansion {
    # r9 (sol B2, fable hardening 2): match the shim the way cmd.exe parses it, not as raw text.
    # - A physical line ending in an odd run of '^' continues onto the next one; the joined logical line is matched whole and is never
    #   treated as a comment (measured: 'rem x ^' does not swallow a following 'setlocal enabledelayedexpansion').
    # - Every '^' is removed before matching. cmd.exe removes the escaping carets outside quotes ('setlocal enable^delayedexpansion' and
    #   'cmd /v:o^n' both turned expansion on, measured); removing ALL of them can only add matches, never lose one, because no pattern
    #   below contains a caret.
    # - A logical line whose first token is literally 'rem' or '::' is a comment and is skipped (measured: 'rem x & setlocal
    #   enabledelayedexpansion' and ':: x & setlocal ...' leave expansion off). 'r^em' is not skipped (fail closed).
    # - r9 fix iteration 1 (adversary A1 on 0da1f4ef): cmd.exe turns delayed expansion on for EVERY '/v' switch except one starting
    #   '/v:off' (measured: /v /von /v1 /voff /v:of on; /v:off /V:OFF /v:offx off), so that is the only spelling read as off.
    # - r9 fix iteration 1 (adversary A2 on 0da1f4ef): a static reading cannot see a command built at run time ('%L%local %E%expansion',
    #   'setlocal %E%', a for variable, call, start, or a nested .cmd/.bat that may enable it before forwarding). Any such construct counts
    #   as ON (fail closed). Only the forwarded positional references (%*, %0-%9, %~...) are static here.
    # - The npm cmd-shim template (the real codex.cmd) uses %dp0% / %_prog% / %COMSPEC%, so it is recognised by its exact text instead
    #   (Test-NpmShimForwardsToNativeNode) and is OFF only when the 'node' it runs is a native .exe/.com, never another batch file.
    param([AllowEmptyString()][string]$Text, [string]$ShimDir = '', [string]$WorkingDirectory = '')
    $npm = [regex]::Match(($Text -replace '\r\n', "`n"), $NPM_CMD_SHIM_PATTERN)
    if ($npm.Success) { return (-not (Test-NpmShimForwardsToNativeNode -ShimDir $ShimDir -WorkingDirectory $WorkingDirectory)) }
    $logical = [System.Collections.Generic.List[object]]::new()
    $buf = $null; $joined = $false; $sawNative = $false
    foreach ($phys in ($Text -split '\r?\n')) {
        $tail = [regex]::Match($phys, '\^+$')
        $continues = $tail.Success -and ($tail.Length % 2 -eq 1)
        if ($continues) { $phys = $phys.Substring(0, $phys.Length - 1) }
        if ($null -eq $buf) { $buf = $phys } else { $buf += $phys; $joined = $true }
        if ($continues) { $joined = $true; continue }
        $logical.Add(@($buf, $joined)); $buf = $null; $joined = $false
    }
    if ($null -ne $buf) { $logical.Add(@($buf, $true)) }
    foreach ($entry in $logical) {
        $raw = [string]$entry[0]
        if (-not [bool]$entry[1] -and $raw -match '^[\s@;,=]*(?i:rem(\s|$)|::)') { continue }
        $t = $raw.Replace('^', '')
        if ($t -match '(?i)enabledelayedexpansion') { return $true }
        if ($t -match '(?i)/v(?!:off)') { return $true }
        # dynamic text: a percent reference other than %*, %0-%9 and %~... (this includes %NAME%, %NAME:x=y% and a %%x for variable)
        if ($t -match '%[^%*~0-9\s]') { return $true }
        if ($t -match '(?i)\.(cmd|bat)(?![a-z0-9_])') { return $true }
        # keywords outside quoted spans (a quoted internal command is not recognised by cmd.exe, measured with '"setlocal"')
        $u = [regex]::Replace($t, '"[^"]*("|$)', '""')
        if ($u -match '(?i)(?<![a-z0-9_.\\/:-])(call|for|start)(?![a-z0-9_.-])') { return $true }
        # r9 fix iteration 2 (adversary A1 on 353df92c): 'C:\pins\inner %*' runs inner.cmd, which can enable it before forwarding. Every
        # command a shim runs must be a harmless internal command or name a native program by its .exe/.com extension; anything else (an
        # extensionless or batch target, or if/else, whose inner command is not at the segment start) counts as ON.
        # r10 (sol r9 B1, fable r9 B1): the shim is OFF only when EVERY segment is POSITIVELY recognised; the default is ON. cmd.exe runs
        # the command that follows leading '@' and redirections ('2>nul C:\pins\inner %*' runs inner.cmd), so those are stripped and the
        # remainder is classified; a redirection-only segment runs nothing. A redirection target, or a command token, this reading cannot
        # parse (an unquoted ',;=/', text glued to a quote) counts as ON. '>&1' / '<&0' is a handle duplication, not a command separator.
        $class = Get-CmdLineClass -Line $t
        if ($class -eq 'on') { return $true }
        if ($class -eq 'native') { $sawNative = $true }
    }
    # r10: a shim that runs no native program at all (a 0-byte shim, only internal commands) is not positively recognised either: ON.
    return (-not $sawNative)
}
function Get-CmdLineClass {
    # r10: classifies one logical command line (carets already removed): 'on' when any segment is not positively recognised, else 'native'
    # when some segment runs a native program, else 'none'. r10 fix iteration 1 (adversary A1 on b04222df): a native cmd.exe target runs
    # ANOTHER command line ('cmd.exe /d /c C:\pins\inner %*' runs inner.cmd), so the text after its /c or /k is classified the same way;
    # cmd.exe with neither switch, nested past depth 2, or with a quoting its /c rules may rewrite, counts as ON.
    param([string]$Line, [int]$Depth = 0)
    $sawNative = $false
    foreach ($seg in [regex]::Split($Line, '(?:(?<![<>])&|(?<=[<>])&(?!\d)|[|()])(?=(?:[^"]*"[^"]*")*[^"]*$)')) {
        $s = $seg.Trim()
        if ($s.TrimStart('@').TrimStart().StartsWith(':')) { continue }
        while ($true) {
            $s = $s.TrimStart()
            if ($s.StartsWith('@')) { $s = $s.Substring(1); continue }
            if ($s -notmatch '\A\d?(>>?|<)') { break }
            $r = [regex]::Match($s, '\A\d?(?:>>?|<)\s*(?:&\d|"[^"]*"|[A-Za-z0-9_.:\\~-]+)(?=\s|\z)')
            if (-not $r.Success) { return 'on' }
            $s = $s.Substring($r.Length)
        }
        if ($s -eq '') { continue }
        $m = [regex]::Match($s, '\A(?:"(?<q>[^"]*)"|(?<w>[^\s"]+))(?=\s|\z)')
        if (-not $m.Success) { return 'on' }
        $cmd = if ($m.Groups['q'].Success) { $m.Groups['q'].Value } else { $m.Groups['w'].Value }
        # r10 fix iteration 2 (adversary A1 on b0a71c84): a QUOTED name is never an internal command (measured with '"setlocal"'); cmd.exe
        # searches PATH for it, so '"setlocal" %*' runs a setlocal.cmd. Only an unquoted name is read as internal.
        if (-not $m.Groups['q'].Success -and $cmd -match '(?i)\A(echo|echo\.|set|setlocal|endlocal|title|exit|goto|rem|cd|chdir|pushd|popd|shift|cls|ver)\z') { continue }
        if (-not ($cmd -match '(?i)\.(exe|com)\z' -and ($cmd -ireplace '%~dp0', '') -notmatch '%' -and ($m.Groups['q'].Success -or $cmd -notmatch '[,;=/]'))) { return 'on' }
        if ([regex]::Replace($cmd, '\A.*[\\/:]', '') -match '(?i)\Acmd\.(exe|com)\z') {
            $sw = [regex]::Match($s.Substring($m.Length), '(?i)/[ck]')
            if ($Depth -ge 2 -or -not $sw.Success) { return 'on' }
            $inner = $s.Substring($m.Length).Substring($sw.Index + 2).TrimStart()
            # cmd /? : with a leading quote, /c may strip the first and the last quote of the line. Only the shape that strips to the same
            # text is read (exactly two quotes around a first token with no whitespace or special character); any other leading quote is ON.
            if ($inner.StartsWith('"')) {
                $q = [regex]::Match($inner, '\A"(?<t>[^"\s&<>()@^|]+)"(?=\s|\z)')
                if (-not $q.Success -or ($inner.Length - $inner.Replace('"', '').Length) -ne 2) { return 'on' }
            }
            $nested = Get-CmdLineClass -Line $inner -Depth ($Depth + 1)
            if ($nested -ne 'native') { return 'on' }
        }
        $sawNative = $true
    }
    if ($sawNative) { return 'native' }
    return 'none'
}
# The npm cmd-shim template, exactly as npm writes it (the real %APPDATA%\npm\codex.cmd), with LF line ends; only the target path varies.
$NPM_CMD_SHIM_PATTERN = '\A@ECHO off\nGOTO start\n:find_dp0\nSET dp0=%~dp0\nEXIT /b\n:start\nSETLOCAL\nCALL :find_dp0\n\nIF EXIST "%dp0%\\node\.exe" \(\n  SET "_prog=%dp0%\\node\.exe"\n\) ELSE \(\n  SET "_prog=node"\n  SET PATHEXT=%PATHEXT:;\.JS;=;%\n\)\n\nendLocal & goto #_undefined_# 2>NUL \|\| title %COMSPEC% & "%_prog%"  "%dp0%\\[^"%!^&|<>\n]+" %\*\n?\z'
function Test-NpmShimForwardsToNativeNode {
    # The template runs "<shim dir>\node.exe" when it exists, else the first 'node' cmd.exe finds: the working directory first, then each
    # PATH entry, trying each PATHEXT extension in order. The FULL PATHEXT is searched (the template's .JS removal is undone by the
    # endLocal that runs before the search), which can only find more candidates. True only when that first hit is a native .exe/.com;
    # a node.cmd / node.bat would parse the forwarded arguments again under its own settings, and no hit at all is unknowable: both false.
    param([string]$ShimDir, [string]$WorkingDirectory = '')
    if ([string]::IsNullOrEmpty($ShimDir)) { return $false }
    try { if ([System.IO.File]::Exists([System.IO.Path]::Combine($ShimDir, 'node.exe'))) { return $true } } catch { return $false }
    $pathExt = if ([string]::IsNullOrEmpty($env:PATHEXT)) { '.COM;.EXE;.BAT;.CMD' } else { $env:PATHEXT }
    $exts = @($pathExt -split ';' | Where-Object { $_ })
    # r10 (sol r9 B2): empty entries are KEPT so the search below can refuse them (they used to be dropped silently).
    $pathDirs = @(([string]$env:PATH) -split ';' | ForEach-Object { $_.Trim().Trim('"') })
    # r9 fix iteration 2 (adversary A2 on 353df92c): NoDefaultCurrentDirectoryInExePath makes cmd.exe skip the working directory. Rather
    # than model that switch, both searches (with and without the working directory first) must find a native node.
    $searches = @(, $pathDirs)
    if (-not [string]::IsNullOrEmpty($WorkingDirectory)) { $searches += , (@($WorkingDirectory) + $pathDirs) }
    foreach ($dirs in $searches) {
        $native = $false
        :search foreach ($d in $dirs) {
            # r10 (sol r9 B2): File.Exists resolves a relative entry against THIS process's directory, while the codex child runs in its own
            # working directory, so the two can pick different 'node' files. Only absolute entries are searched: an empty or relative entry
            # ('rel', '.', '.\bin', 'C:rel', '\bin') reached before the hit makes the exemption unavailable (ON), resolved against neither.
            $qualified = $false
            try { $qualified = (-not [string]::IsNullOrEmpty($d)) -and [System.IO.Path]::IsPathFullyQualified($d) } catch { $qualified = $false }
            if (-not $qualified) {
                Write-Warning "npm-shim-node-path-relative: the search for the 'node' the npm codex shim runs reached the empty or relative entry '$d' (PATH or working directory) before any node, so the native-node exemption is unavailable and delayed expansion counts as on"
                return $false
            }
            foreach ($e in $exts) {
                try { $c = [System.IO.Path]::Combine($d, 'node' + $e) } catch { continue }
                if ([System.IO.File]::Exists($c)) { $native = ($e -ieq '.exe' -or $e -ieq '.com'); break search }
            }
        }
        if (-not $native) { return $false }
    }
    return $true
}
function Test-CmdDelayedExpansion {
    # Delayed expansion is on for the shim's %* forwarding when the effective registry setting is on (Get-CmdRegistryDelayedExpansion) or
    # the shim turns it on itself (Test-CmdShimTextEnablesDelayedExpansion). An unreadable shim counts as ON (fail closed). A shim that
    # enables it and later ends that scope with endlocal still counts as ON: a static reading cannot follow goto/call, so this over-refuses
    # (typed, visible) rather than guessing. -WorkingDirectory is the codex child's working directory (cmd.exe searches it first).
    param([Parameter(Mandatory = $true)][string]$Shim, [string]$WorkingDirectory = '')
    if (Get-CmdRegistryDelayedExpansion) { return $true }
    try { $text = [System.IO.File]::ReadAllText($Shim) } catch { return $true }
    $shimDir = try { [System.IO.Path]::GetDirectoryName([System.IO.Path]::GetFullPath($Shim)) } catch { '' }
    return (Test-CmdShimTextEnablesDelayedExpansion -Text $text -ShimDir $shimDir -WorkingDirectory $WorkingDirectory)
}
function Assert-CodexCommandLineFits {
    param([Parameter(Mandatory = $true)][string]$Exe, [string[]]$Argv = @(), [int]$ImageCount = 0, [object]$DelayedExpansion = $null, [string]$WorkingDirectory = '')
    $len = Get-NativeCommandLineLength -Exe $Exe -Argv $Argv
    $ext = [System.IO.Path]::GetExtension($Exe).ToLowerInvariant()
    $isShim = ($ext -eq '.cmd' -or $ext -eq '.bat')
    if ($isShim) {
        $bad = @($Argv | Where-Object { ([string]$_).Contains('%') })
        if ($bad.Count -eq 0) {
            if ($null -eq $DelayedExpansion) { $DelayedExpansion = Test-CmdDelayedExpansion -Shim $Exe -WorkingDirectory $WorkingDirectory }
            if ([bool]$DelayedExpansion) { $bad = @($Argv | Where-Object { ([string]$_).Contains('!') }) }
        }
        if ($bad.Count -gt 0) {
            throw "codex-arg-cmd-expansion: the codex argument '$($bad[0])' carries a character cmd.exe expands ('%', or '!' with delayed expansion on) in '$Exe', so neither the argument codex would receive nor the command-line length is knowable; refused before launch"
        }
    }
    # r10 fix iteration 1 (adversary A2 on b04222df): the measured 512 is a floor, not a bound. A shim's own literal text is forwarded with the
    # arguments, so a shim longer than that (1001 spaces before %*) is charged its whole text plus every %~dp0 / %dp0% expansion (its directory).
    # r10 fix iteration 2 (adversary A2 on b0a71c84): a shim that forwards the arguments more than once ('codex.exe %* %*', or %1..%9 references)
    # puts them on its line that many times, so the counted length is charged once per forwarding reference (every %* and %1-%9 in the text).
    $reserve = $CMD_SHIM_RESERVE
    $forwards = 1
    if ($isShim) {
        try {
            $shimText = [System.IO.File]::ReadAllText($Exe)
            $dirLen = [System.IO.Path]::GetDirectoryName([System.IO.Path]::GetFullPath($Exe)).Length + 1
            $dp0 = [regex]::Matches($shimText, '(?i)%~dp0|%dp0%').Count
            $reserve = [Math]::Max($CMD_SHIM_RESERVE, $shimText.Length + $dp0 * $dirLen)
            $forwards = [Math]::Max(1, [regex]::Matches($shimText, '%\*|%~?[a-zA-Z]*[1-9]').Count)
        } catch { $reserve = $CMD_SHIM_RESERVE; $forwards = 1 }
    }
    $limit = if ($isShim) { $CMD_LINE_LIMIT_SHIM - ($Exe.Length + $reserve) } else { $CMD_LINE_LIMIT_NATIVE }
    $charged = [int64]$len * $forwards
    if ($charged -gt $limit) {
        $kind = if ($ImageCount -gt 0) { 'image-args-too-long' } else { 'codex-args-too-long' }
        throw "${kind}: the codex command line would be $charged characters with $ImageCount image(s) attached; the limit through '$Exe' is $limit (attach fewer -ImagePaths entries or use a shorter -RunDir)"
    }
    return $len
}
# r11 (sol r10 B1, sol r10 B2, fable r10 B1; hub step E): rounds 7-10 each read one more cmd.exe parsing shape and each left a sibling.
# The codex launch no longer runs a .cmd/.bat through cmd.exe at all, so no shim-side expansion, redirection, delayed expansion,
# registry setting or later rewrite of the shim can change the arguments codex receives or the length of its command line:
# - the standard npm cmd-shim template is launched as the native node it would run plus its script (Resolve-CodexShimLaunch, kind
#   'npm-node');
# - any other shim must be exactly ONE command line '<native .exe/.com> <literal args> %*' (optional '@echo off' and blank lines), and
#   that program is launched directly with the literal args (kind 'single-exe');
# - every other shim is refused, typed 'codex-shim-unsupported', before launch: a '%' other than the one '%*' (and a leading '%~dp0'),
#   any '!', any '<' '>' '|' '&' '^' '(' ')', more than one command line, a target that is not a native program, or an unparsable token.
# The shim bytes are hashed when they are read here and re-hashed immediately before Process.Start ('codex-shim-changed' on a change).
$CODEX_SHIM_MAX_BYTES = 65536
# r12 fix iteration 1 (adversary A2 on 2d55c467): a shim on a slow share made the synchronous read (and the re-hash) unbounded, ahead of every
# probe timeout and the lane deadline. r13: the OPEN is bounded too; an asynchronous read only covered the read. The whole open-and-read runs on a pool
# thread that this call stops waiting for at the deadline, and one that does not finish is refused, typed.
$CODEX_SHIM_READ_TIMEOUT_MS = 5000
if (-not ('MlvBoundedRead' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Threading.Tasks;
public static class MlvBoundedRead {
  public static byte[] ReadFile(string path, long maxBytes, int timeoutMs) {
    Task<byte[]> work=Task.Run(() => {
      using(FileStream fs=new FileStream(path,FileMode.Open,FileAccess.Read,FileShare.Read,4096)) {
        if(fs.Length>maxBytes) throw new InvalidDataException("larger than "+maxBytes+" bytes");
        MemoryStream ms=new MemoryStream(); byte[] buf=new byte[81920]; int n;
        while((n=fs.Read(buf,0,buf.Length))>0) {
          ms.Write(buf,0,n);
          if(ms.Length>maxBytes) throw new InvalidDataException("larger than "+maxBytes+" bytes");
        }
        return ms.ToArray();
      }
    });
    if(!work.Wait(timeoutMs)) throw new TimeoutException("the open and read did not finish within "+timeoutMs+" ms");
    return work.Result;
  }
}
'@
}
# r13 fix iteration 2 (adversary A1 on afdc228b): a read gets what is left of its caller's budget, not a fresh 5000 ms. The deadline is a monotonic timestamp: the lane
# sets it when its stopwatch starts, and a probe narrows it for its own duration. A read cut short by that budget is a timeout of the caller, not an unreadable shim.
$script:CodexShimDeadline = $null
function Get-CodexShimDeadline {
    param([Parameter(Mandatory = $true)][double]$Ms)
    $d = [System.Diagnostics.Stopwatch]::GetTimestamp() + [int64]($Ms * [System.Diagnostics.Stopwatch]::Frequency / 1000.0)
    if ($null -ne $script:CodexShimDeadline -and $script:CodexShimDeadline -lt $d) { return $script:CodexShimDeadline }
    return $d
}
function Read-CodexShimBytes {
    # One read through one handle that denies writers, so the hashed bytes are a single version of the file.
    param([Parameter(Mandatory = $true)][string]$Path)
    $limitMs = $CODEX_SHIM_READ_TIMEOUT_MS; $budgetBinds = $false
    if ($null -ne $script:CodexShimDeadline) {
        $leftMs = [math]::Floor(($script:CodexShimDeadline - [System.Diagnostics.Stopwatch]::GetTimestamp()) * 1000.0 / [System.Diagnostics.Stopwatch]::Frequency)
        if ($leftMs -le $limitMs) { $limitMs = [int][math]::Max(0.0, $leftMs); $budgetBinds = $true }
    }
    if ($budgetBinds -and $limitMs -eq 0) { throw [TimeoutException]::new('launch-budget-exhausted') }
    try {
        $bytes = [MlvBoundedRead]::ReadFile($Path, $CODEX_SHIM_MAX_BYTES, $limitMs)
    } catch {
        if ($budgetBinds -and $_.Exception.GetBaseException() -is [TimeoutException]) { throw [TimeoutException]::new('launch-budget-exhausted') }
        throw "codex-shim-unreadable: the codex shim '$Path' could not be read ($($_.Exception.GetBaseException().Message)); refused before launch"
    }
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try { $hash = ([System.BitConverter]::ToString($sha.ComputeHash($bytes)) -replace '-', '').ToLowerInvariant() } finally { $sha.Dispose() }
    $printable = $true
    foreach ($b in $bytes) { if (($b -lt 0x20 -and $b -ne 9 -and $b -ne 10 -and $b -ne 13) -or $b -gt 0x7E) { $printable = $false; break } }
    return [pscustomobject]@{ Text = [System.Text.Encoding]::ASCII.GetString($bytes); Sha256 = $hash; PrintableAscii = $printable }
}
function Find-CodexProgramOnPath {
    # The first existing <dir>\<Name><ext> over the ABSOLUTE PATH entries, in PATH order and then $Extensions order. An empty or relative
    # entry is skipped: the program is launched by the absolute path returned here, never searched for again by anyone else.
    # r11 fix iteration 2 (adversary A1 on 06b68082): PATHEXT '.EXE;\..\cmd.exe' made 'node' + '\..\cmd.exe' resolve to cmd.exe. A candidate
    # counts only when it is a plain leaf name (no separator, ':' or '..') whose full path is exactly <entry>\<Name><ext>.
    # r12 (adversary A1 on c4f381a7): the check compares FULL candidate paths, never trimmed directory strings. GetDirectoryName('C:\node.exe')
    # is 'C:\' while GetFullPath('C:\').TrimEnd('\') is 'C:', so a drive-root PATH entry was skipped and a later node selected.
    param([Parameter(Mandatory = $true)][string]$Name, [string[]]$Extensions = @(''))
    foreach ($raw in (([string]$env:PATH) -split ';')) {
        $d = $raw.Trim().Trim('"')
        $qualified = $false
        try { $qualified = (-not [string]::IsNullOrEmpty($d)) -and [System.IO.Path]::IsPathFullyQualified($d) } catch { $qualified = $false }
        if (-not $qualified) { continue }
        foreach ($e in $Extensions) {
            $leaf = $Name + $e
            if ($leaf -match '[\\/:]' -or $leaf.Contains('..') -or $leaf.Trim() -ne $leaf -or $leaf.EndsWith('.')) { continue }
            try {
                $want = [System.IO.Path]::Combine([System.IO.Path]::GetFullPath($d), $leaf)
                $c = [System.IO.Path]::GetFullPath($want)
                $same = [string]::Equals($c, $want, [System.StringComparison]::OrdinalIgnoreCase)
            } catch { continue }
            if (-not $same) { continue }
            if ([System.IO.File]::Exists($c)) { return $c }
        }
    }
    return $null
}
function Resolve-CodexShimLaunch {
    # Returns { Kind; FileName; PrefixArgs; Shim; ShimSha256 }: the program Process.Start runs and the literal arguments placed before the
    # codex argv. A native -Exe is returned unchanged (Kind 'native'). Throws 'codex-shim-unsupported' / 'codex-shim-unreadable'.
    param([Parameter(Mandatory = $true)][string]$Exe)
    $ext = [System.IO.Path]::GetExtension($Exe).ToLowerInvariant()
    if ($ext -ne '.cmd' -and $ext -ne '.bat') {
        return [pscustomobject]@{ Kind = 'native'; FileName = $Exe; PrefixArgs = @(); Shim = $null; ShimSha256 = $null }
    }
    $read = Read-CodexShimBytes -Path $Exe
    $shimDir = [System.IO.Path]::GetDirectoryName([System.IO.Path]::GetFullPath($Exe))
    $lf = $read.Text -replace '\r\n', "`n"
    $refuse = { param($why) throw "codex-shim-unsupported: the codex shim '$Exe' $why; refused before launch (only the npm cmd-shim template or ONE command line '<native .exe/.com> <literal args> %*' is launched)" }
    # r11 fix iteration 1 (adversary A2 on 9de900bd): what a byte above 0x7F means to cmd.exe depends on the code page, and an ASCII decode
    # turned UTF-8 'cafe-acute' into 'caf??', a different literal argument. Any byte outside printable ASCII (plus TAB, CR, LF) is refused.
    if (-not $read.PrintableAscii) { & $refuse "holds a byte outside printable ASCII (TAB, CR, LF and 0x20-0x7E only)" }
    if ([regex]::IsMatch($lf, $NPM_CMD_SHIM_PATTERN)) {
        $rel = [regex]::Match($lf, '"%dp0%\\(?<rel>[^"%!^&|<>\n]+)" %\*\n?\z').Groups['rel'].Value
        # r11 fix iteration 2 (adversary A2 on 06b68082): Path.Combine drops the shim directory when rel is rooted ('\codex.js' from
        # '"%dp0%\\codex.js"'), so the text is joined exactly as cmd.exe builds it: '<shim dir>\' + '\' + rel. A ':' (a drive or a stream
        # name) is refused.
        if ($rel.Contains(':')) { & $refuse "is the npm template but its script '$rel' holds ':'" }
        $script = try { [System.IO.Path]::GetFullPath($shimDir.TrimEnd('\') + '\\' + $rel) } catch { $null }
        if (-not $script -or -not [System.IO.File]::Exists($script)) { & $refuse "is the npm template but its script '$rel' does not exist beside it" }
        $node = $null
        try { $adj = [System.IO.Path]::Combine($shimDir, 'node.exe'); if ([System.IO.File]::Exists($adj)) { $node = $adj } } catch { $node = $null }
        if (-not $node) {
            $pathExt = if ([string]::IsNullOrEmpty($env:PATHEXT)) { '.COM;.EXE;.BAT;.CMD' } else { $env:PATHEXT }
            $node = Find-CodexProgramOnPath -Name 'node' -Extensions @($pathExt -split ';' | Where-Object { $_ })
        }
        if (-not $node) { & $refuse "is the npm template but no 'node' is on an absolute PATH entry" }
        if ([System.IO.Path]::GetFileName($node) -notmatch '(?i)\Anode\.(exe|com)\z') { & $refuse "is the npm template but the first 'node' on PATH is '$node', not a native node.exe/node.com" }
        return [pscustomobject]@{ Kind = 'npm-node'; FileName = $node; PrefixArgs = @($script); Shim = $Exe; ShimSha256 = $read.Sha256 }
    }
    $lines = @($lf -split "`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne '' -and $_ -notmatch '\A(?i)@echo\s+off\z' })
    if ($lines.Count -ne 1) { & $refuse "holds $($lines.Count) command lines" }
    $line = [string]$lines[0]
    if ($line -match '[!<>|&^()]') { & $refuse "has a cmd.exe operator or '!' ('$($Matches[0])') in '$line'" }
    $tokens = [System.Collections.Generic.List[object]]::new()
    $at = 0
    while ($at -lt $line.Length) {
        $m = [regex]::new('\G\s*(?:"(?<q>[^"]*)"|(?<w>[^\s"]+))(?=\s|\z)').Match($line, $at)
        if (-not $m.Success -or $m.Length -eq 0) { & $refuse "has a token that is not a plain or fully quoted word in '$line'" }
        $tokens.Add([pscustomobject]@{ Quoted = $m.Groups['q'].Success; Value = $(if ($m.Groups['q'].Success) { $m.Groups['q'].Value } else { $m.Groups['w'].Value }) })
        $at = $m.Index + $m.Length
        while ($at -lt $line.Length -and [char]::IsWhiteSpace($line[$at])) { $at++ }
    }
    if ($tokens.Count -lt 2 -or $tokens[$tokens.Count - 1].Quoted -or $tokens[$tokens.Count - 1].Value -ne '%*') { & $refuse "does not end in exactly one unquoted '%*'" }
    $head = @($tokens | Select-Object -SkipLast 1)
    for ($i = 0; $i -lt $head.Count; $i++) {
        $v = [string]$head[$i].Value
        $probe = if ($i -eq 0) { [regex]::Replace($v, '(?i)\A%~dp0', '') } else { $v }
        if ($probe.Contains('%')) { & $refuse "has a '%' expansion other than the one forwarding '%*' ('$v')" }
        if (-not $head[$i].Quoted -and $v -match '[,;=]') { & $refuse "has an unquoted cmd.exe separator in '$v'" }
        if ($head[$i].Quoted -and ($v -eq '' -or $v.EndsWith('\'))) { & $refuse "has a quoted argument a program would read differently ('`"$v`"')" }
    }
    $target = [string]$head[0].Value
    if ($target -match '(?i)\A%~dp0') { $target = $shimDir.TrimEnd('\') + '\' + $target.Substring(5) }
    if ($target -notmatch '(?i)\.(exe|com)\z') { & $refuse "runs '$target', which is not named as a native .exe/.com program" }
    $prefix = @($head | Select-Object -Skip 1 | ForEach-Object { [string]$_.Value })
    # r11 fix iteration 1 (adversary A1 on 9de900bd): a native program that parses its own command line again (cmd.exe /c, a PowerShell
    # -Command, forfiles /c, wscript, node -e) re-reads the forwarded arguments, so 'C:\Review&QA' after -C split at '&'. Only an ALLOWLIST
    # is launched: codex.exe with any literal args; node.exe with exactly one script; pwsh.exe / powershell.exe with only -NoProfile,
    # -NonInteractive, -NoLogo and then -File <script> last. Any other program is refused, so an interpreter nobody listed is refused too.
    $leaf = [regex]::Replace($target, '\A.*[\\/:]', '').ToLowerInvariant()
    $n = $prefix.Count
    $allowed = switch ($leaf) {
        'codex.exe' { $true }
        'node.exe' { $n -eq 1 -and -not $prefix[0].StartsWith('-') }
        { $_ -eq 'pwsh.exe' -or $_ -eq 'powershell.exe' } {
            $ok = $n -ge 2 -and $prefix[$n - 2] -ieq '-File' -and -not $prefix[$n - 1].StartsWith('-')
            for ($k = 0; $ok -and $k -lt $n - 2; $k++) { $ok = $prefix[$k] -in @('-NoProfile', '-NonInteractive', '-NoLogo') }
            $ok
        }
        default { $false }
    }
    if (-not $allowed) { & $refuse "runs '$leaf' with [$($prefix -join ' ')], which is not a launchable program (codex.exe; node.exe <script>; pwsh.exe or powershell.exe [-NoProfile] [-NonInteractive] [-NoLogo] -File <script>)" }
    $file = $null
    $qualified = $false
    try { $qualified = [System.IO.Path]::IsPathFullyQualified($target) } catch { $qualified = $false }
    if ($qualified) {
        if ([System.IO.File]::Exists($target)) { $file = $target }
    } elseif ($target -notmatch '[\\/:]') {
        $file = Find-CodexProgramOnPath -Name $target
    } else {
        & $refuse "runs the relative path '$target'"
    }
    if (-not $file) { & $refuse "runs '$target', which does not exist (absolute PATH entries searched for a bare name)" }
    return [pscustomobject]@{ Kind = 'single-exe'; FileName = $file; PrefixArgs = $prefix; Shim = $Exe; ShimSha256 = $read.Sha256 }
}
# r12 (adversary A2 on c4f381a7, Dot B1 on c4f381a7; hub step E): ONE binding model. The shim is read once (Resolve-CodexShimLaunch), the launch
# (program + full argv) is derived from that read, THAT command line is bounded for the transport that runs it, the shim is re-hashed
# immediately before Process.Start, and only then is the process started. r11 bounded the ORIGINAL .cmd with the cmd.exe allowance (~7.6k)
# before resolving, so a direct native launch that fits CreateProcess's 32767 was refused, and a shim replaced between that check and the
# resolver's read was never bounded at all. A resolved launch is always a native program, so its transport is CreateProcess; a resolved
# batch file is not a launch this model knows and is refused (fail closed). Every codex process (the --version and 'mcp list' probes and
# the lane itself) is started through Set-CodexLaunchStartInfo, so none of them runs the raw shim through cmd.exe.
# r15 fix iteration 1 (adversary A1 on 82faecd9): CreateProcess reads its command line up to the first NUL, so a NUL in one argument drops every argument after it (a sandbox, the MCP disables, a
# deny list) while the receipt records them. `pwsh -File` cannot carry one, the call operator can. Both engines' argv pass through here before anything is told what to run.
function Assert-ArgvHasNoNul {
    param([string[]]$Argv = @())
    foreach ($a in @($Argv)) {
        if (([string]$a).IndexOf([char]0) -ge 0) {
            throw "argv-nul-refused: the argument '$(([string]$a).Replace([string][char]0, '\0'))' carries a NUL, which would cut the command line there and drop every argument after it; refused before launch"
        }
    }
}
# r16 (OPEN A1 on feeea1f9): UTF-8 and the image host's Encoding.Unicode frame turn a lone surrogate into U+FFFD, which names a DIFFERENT path, so the child could read another directory's file while the held
# snapshot verifies. Refused where a path enters and at the codex launch bound, so no frame or sibling encoder sees one. `pwsh -File` has already replaced it before this script runs; see docs/lane-containment.md.
function Assert-NoLoneSurrogate {
    param([string[]]$Text = @())
    $lone = '[\uD800-\uDBFF](?![\uDC00-\uDFFF])|(?<![\uD800-\uDBFF])[\uDC00-\uDFFF]'
    foreach ($t in @($Text)) {
        if ([regex]::IsMatch([string]$t, $lone)) {
            throw "lone-surrogate-refused: '$([regex]::Replace([string]$t, $lone, { param($m) '\u{0:X4}' -f [int]$m.Value[0] }))' holds a lone surrogate, which would reach the provider as a different path; refused before launch"
        }
    }
}
function Assert-CodexLaunchFits {
    param([Parameter(Mandatory = $true)]$Launch, [string[]]$Argv = @(), [int]$ImageCount = 0)
    $file = [string]$Launch.FileName
    $ext = [System.IO.Path]::GetExtension($file).ToLowerInvariant()
    if ($ext -eq '.cmd' -or $ext -eq '.bat') {
        throw "codex-shim-unsupported: the resolved codex launch '$file' is itself a batch file, which only cmd.exe runs; refused before launch"
    }
    Assert-ArgvHasNoNul -Argv (@($Launch.PrefixArgs) + @($Argv))
    Assert-NoLoneSurrogate -Text (@($file) + @($Launch.PrefixArgs) + @($Argv))
    return (Assert-CodexCommandLineFits -Exe $file -Argv (@($Launch.PrefixArgs) + @($Argv)) -ImageCount $ImageCount)
}
function Set-CodexLaunchStartInfo {
    # Bounds the resolved command line, re-hashes the shim it was derived from, and only then sets FileName and ArgumentList. The caller
    # calls Process.Start on $Psi next, with nothing in between.
    param([Parameter(Mandatory = $true)]$Psi, [Parameter(Mandatory = $true)]$Launch, [string[]]$Argv = @(), [int]$ImageCount = 0)
    $null = Assert-CodexLaunchFits -Launch $Launch -Argv $Argv -ImageCount $ImageCount
    if ($Launch.Shim) {
        $shimNow = (Read-CodexShimBytes -Path $Launch.Shim).Sha256
        if ($shimNow -ne $Launch.ShimSha256) {
            throw "codex-shim-changed: the codex shim '$($Launch.Shim)' changed between inspection (sha256 $($Launch.ShimSha256)) and launch (sha256 $shimNow); refused before launch"
        }
    }
    $Psi.FileName = [string]$Launch.FileName
    $Psi.ArgumentList.Clear()
    foreach ($a in (@($Launch.PrefixArgs) + @($Argv))) { [void]$Psi.ArgumentList.Add([string]$a) }
}
# END Assert-CodexCommandLineFits
# LANE-CHILD-LOADER-DIALOG-CODEX-SANDBOX-1: the error mode set above reaches a claude lane's children but NOT what the codex sandbox starts for the model
# (measured 2026-11-06, System log 'Application Popup': green2.exe 09:56:51Z and red.exe 09:57:28Z, "libstdc++-6.dll / libgcc_s_seh-1.dll was not found", on the
# owner's desktop, after the error-mode fix merged). Mechanism chosen: (a), the MinGW bin directory on the codex child's PATH, so a MinGW-built exe the model
# runs finds its runtime DLLs and the loader failure that raises the box never happens. Why (a) and not (b): codex's shell_environment_policy inherits the
# launcher's environment by default (config.toml sets only NODE_REPL_*), so PATH is the one channel known to cross the sandbox spawn, while an error mode is
# per-process state the sandbox's spawn does not carry; a wrapper or config that sets a mode inside the sandbox is codex-version-specific and cannot be
# tested without starting codex. The directory is APPENDED, so every tool already on PATH resolves exactly as before. A directory is appended whether or not it
# exists, and NOTHING here touches the filesystem (r3, hub ruling): a missing directory on PATH is harmless (the loader skips it), while the existence lookup
# that r1 and r2 carried was the source of 12 introduced findings (a stall in SMB behind a UNC path, a mapped drive or a junction; a runspace that outlives
# the lookup; a budget that bounded the wait but not the work). One already present (the drive letter in either case, the rest compared exactly, with or without a trailing backslash; an inherited
# spelling longer than 240 characters is not counted) is not added twice. Returns the directories added. Candidates: $env:MINGW_ROOT\bin (the build docs' name for the toolchain, docs/02-developer-guide.md), then the
# default Qt-installer toolchain C:\Qt\Tools\mingw1310_64\bin that build-guard and tools\testing\run-windows-test.ps1 use.
function Add-CodexLaneRuntimePath {
    param(
        [Parameter(Mandatory = $true)]$Psi,
        [string[]]$Candidates = $null
    )
    # ONLY ASCII blanks are trimmed. .Trim() with no argument also strips U+00A0 and the other Unicode spaces, which are legal directory-name characters, so
    # MINGW_ROOT='C:\toolchains\mingw<U+00A0>' became a different directory and the configured one was omitted (adversary A1 on 6a05d587).
    $blanks = [char[]]@(32, 9, 10, 13)
    if ($null -eq $Candidates) {
        $Candidates = @()
        # String concatenation, NOT Join-Path: Join-Path throws DriveNotFound for a MINGW_ROOT on a drive that is gone, which failed the whole lane
        # before codex started (adversary A1 on 6372cc4e). A retired MINGW_ROOT now only costs its own candidate.
        if (-not [string]::IsNullOrEmpty($env:MINGW_ROOT) -and $env:MINGW_ROOT.Trim($blanks).Length -gt 0) { $Candidates += ($env:MINGW_ROOT.Trim($blanks).TrimEnd('\', '/') + '\bin') }
        $Candidates += 'C:\Qt\Tools\mingw1310_64\bin'
    }
    # EVERY string comparison below is ordinal. PowerShell's -eq/-ne/-in/-contains and a @{} hashtable compare with the current culture, which ignores
    # U+00AD (soft hyphen): a path segment holding only U+00AD was `-eq ''`, was dropped, and made a nonexistent inherited directory collide with the real one
    # (adversary A1 on e370ba86, ADDED=0). Path keys live in an ordinal HashSet; the segment tests use [string]::Equals(..., Ordinal) and .Length.
    $ordinal = [System.StringComparison]::Ordinal
    # ONE lexical normalisation for both sides of the duplicate check, and for what is appended: '/' is '\', '.' and '..' segments are resolved (Windows
    # does the same before it touches the disk), repeated separators collapse (adversary A2 on 56281b89, A3 on 7688a2a3). REDUCTION COMES FIRST and every
    # check runs on what SURVIVES it (r4, Sol r3 + adversary A1 on 071338fa: C:\toolchains\discard.\..\mingw names C:\toolchains\mingw, but 'discard.' was
    # refused before the '..' could remove it, so the configured toolchain was omitted; a canceled space, ';', '"' or reserved-character segment failed the
    # same way). It returns $null for a spelling the loader may not match to the directory it names: a segment that survives and ends in space or dot or
    # holds a reserved character, ';' or '"', or a non-drive-letter path. No whole-input blank test is needed: leading blanks fail the drive-letter match
    # and a trailing blank is the end of the last segment, which always survives. An INHERITED entry in such a spelling is not counted as present
    # (adversary A1 on 7688a2a3: 'C:\x\bin ' was trimmed into the seen-set, so the usable directory was never added); a false "absent" costs a harmless
    # duplicate, a false "present" costs the whole fix.
    $dirNorm = {
        param([string]$d)
        if ([string]::IsNullOrEmpty($d)) { return $null }
        $p = $d.Replace('/', '\')
        if ($p -cnotmatch '^[A-Za-z]:\\') { return $null }
        $stack = [System.Collections.Generic.List[string]]::new()
        foreach ($seg in $p.Substring(3).Split('\')) {
            if ($seg.Length -eq 0 -or [string]::Equals($seg, '.', $ordinal)) { continue }
            if ([string]::Equals($seg, '..', $ordinal)) {
                # The root has no parent: C:\..\x is C:\x, which is how Windows canonicalises it (adversary A2 on 6a05d587).
                if ($stack.Count -gt 0) { $stack.RemoveAt($stack.Count - 1) }
                continue
            }
            $stack.Add($seg)
        }
        # Validation over the SURVIVORS only. ';' would serialize as two PATH entries (adversary A1 on e284b182) and '"' is PATH's own quoting.
        foreach ($seg in $stack) {
            if ($seg -cmatch '[ .]$' -or $seg -cmatch '[<>:|?*;"\x00-\x1f]') { return $null }
        }
        $result = $p.Substring(0, 3) + ($stack -join '\')
        # ... and over the serialized result, which is what PATH will carry.
        if ($result.Contains(';') -or $result.Contains('"')) { return $null }
        return $result
    }
    $current = if ($Psi.Environment.ContainsKey('PATH')) { [string]$Psi.Environment['PATH'] } else { '' }
    # The comparison key folds the case of the DRIVE LETTER only; everything after it is compared exactly (adversary A1 on ff7ec6c5). A directory can be
    # case-sensitive on NTFS (per-directory flag), where C:\case\MINGW\bin and C:\case\mingw\bin are two directories and only one holds the DLLs; folding the
    # whole path let an inherited spelling of the unusable one suppress the usable one. A false "absent" is a harmless duplicate PATH entry, a false "present"
    # costs the fix, so the key errs toward absent. (Earlier rounds folded ASCII letters and, before that, ToLowerInvariant, which also folded U+212A: adversary
    # A2 on 834f307b.) The drive letter is an ASCII letter by the caller's -cmatch, so ToUpperInvariant cannot reach a non-ASCII character.
    $dirKey = {
        param([string]$d)
        return ($d.Substring(0, 1).ToUpperInvariant() + $d.Substring(1).TrimEnd('\'))
    }
    $seen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    foreach ($entry in ($current -split ';')) {
        # An inherited entry counts as present only when its RAW spelling is one the loader can search: the entry, a '\' and the longest runtime DLL name
        # (libgcc_s_seh-1.dll, 18 characters) must fit MAX_PATH (260 with the terminator), so 240 characters at most. Reduction makes a padded spelling
        # ('C:\Qt\Tools\mingw1310_64\bin\' + '.\' * 16330, 32 KB) look like the canonical directory while LoadLibraryExW fails on the raw string, which
        # suppressed the usable candidate (adversary A1 on fb022797). A false "absent" costs a ~30 byte duplicate; a false "present" costs the fix.
        if ($entry.Length -gt 240) { continue }
        $norm = & $dirNorm $entry
        if ($norm) { [void]$seen.Add((& $dirKey $norm)) }
    }
    $added = @()
    foreach ($dir in $Candidates) {
        if ([string]::IsNullOrEmpty($dir)) { continue }
        $dir = $dir.Trim($blanks)
        # A DRIVE-LETTER path only (X:\... or X:/...): a relative PATH entry is searched from the CHILD's working directory, not the launcher's
        # (adversary A2 on 6372cc4e), and a UNC path is skipped by name (adversary A1 on 56281b89). Skipped by name, with no filesystem call.
        if ($dir -cnotmatch '^[A-Za-z]:[\\/]') { continue }
        # A name PATH cannot carry intact (';' would serialize as two entries, C:\toolchains;child\bin -> C:\toolchains plus a relative child\bin, adversary
        # A1 on e284b182; '"' is PATH's own quoting) is refused by $dirNorm, AFTER '.' and '..' are resolved, so one inside a canceled segment no longer
        # refuses the candidate (r4); one that survives reduction still does.
        $dir = & $dirNorm $dir
        if (-not $dir) { continue }
        # HashSet.Add is false when the key is already there: an inherited entry, or an earlier candidate in another spelling.
        if (-not $seen.Add((& $dirKey $dir))) { continue }
        $added += $dir
    }
    if ($added.Count -gt 0) {
        $Psi.Environment['PATH'] = if ($current.Trim(';')) { '{0};{1}' -f $current.TrimEnd(';'), ($added -join ';') } else { $added -join ';' }
    }
    return $added
}
# (b) An editing lane's tool grant must be an explicit, auditable list. 'ALL' is
# never accepted - that is the exact grant this whole patch exists to narrow.
if ($AllowEdits -and ([string]::IsNullOrWhiteSpace($AllowedTools) -or $AllowedTools -eq 'ALL')) {
    throw "allowlist-required: -AllowEdits requires -AllowedTools <comma-separated list>; 'ALL' is never granted"
}
# Nested agent dispatch and every background-promise tool are forbidden even when embedded in a
# caller-supplied editing allowlist. Checked against the SAME $DENIED_TOOLS list the
# --disallowedTools argv is built from below, not a re-enumerated Agent/Task pair -- sol PR #150
# round 1 found the two lists had drifted (rejection: Agent/Task only; deny list: seven tools).
# Normalize comma tokens for the decision; preserve the original argv text.
# Round 4 (sol major 1): explicitly gated to engine -eq 'claude', not just $AllowEdits. Today the
# codex-never-edits throw at (a) above always fires first for any codex+-AllowEdits combination,
# so this block is already unreachable for codex in practice -- but that unreachability was an
# ACCIDENT of check ORDER, not a stated invariant, and DENIED_TOOLS/DENIED_TOOLS_DISPLAY are
# claude-CLI tool names (Agent/Task/Monitor/... are claude flags; codex has no --disallowedTools
# equivalent and its own $AllowedTools value is never consumed for argv -- see the codex argv
# branch below, which hardcodes authority.allowedTools = 'ALL'). Codex lanes keep their previous
# behaviour: this check never applies to them, explicitly, independent of check order elsewhere.
if ($AllowEdits -and $LANES[$Lane].engine -eq 'claude') {
    $forbiddenTools = @($AllowedTools -split ',' | ForEach-Object { $_.Trim().ToLowerInvariant() } |
        Where-Object { $DENIED_TOOLS -contains $_ })
    if ($forbiddenTools.Count -gt 0) {
        throw "nested-agent-tool-forbidden: -AllowedTools cannot contain $($forbiddenTools -join ', ')"
    }
}
# MLV_BOARD_ROOT: only a test sets it (a tmp-dir board fixture); the default is the
# real board (mirrors Start-EditingLane.ps1's own resolution, O107).
$RepoRoot = if ($env:MLV_BOARD_ROOT) { $env:MLV_BOARD_ROOT } else { 'C:\!Layi Wkspc\MLV-App' }
$HookEnforcedReceipt = Join-Path $RepoRoot '.claude-state\coordination\dual-lane\receipts\0.05-hook-enforced.json'
$DispatchLedgerPath  = Join-Path $RepoRoot '.claude-state\coordination\dual-lane\receipts\dispatch-reservations.jsonl'
# Invoke-Workstream passes its reservation id through the environment so it also crosses
# Start-EditingLane.ps1. It is consumed here and removed from the child's environment below, so a
# process the lane starts can never claim the dispatcher's reservation.
if (-not $DispatchReservationId -and $env:MLV_DISPATCH_RESERVATION_ID) { $DispatchReservationId = $env:MLV_DISPATCH_RESERVATION_ID }
$WorkDirHookPath     = Join-Path $WorkDir 'tools\hooks\mlv-never-authorized.py'
# hookSha256 is computed unconditionally (when the file exists) so the receipt can
# always carry it, per 0.1's receipt-fields requirement - not only on editing lanes.
$WorkDirHookSha256 = if (Test-Path -LiteralPath $WorkDirHookPath) {
    (Get-FileHash -LiteralPath $WorkDirHookPath -Algorithm SHA256).Hash.ToLowerInvariant()
} else { $null }
# (e) The worktree's OWN hook copy is what actually governs an editing lane's
# session (Claude Code loads it from -WorkDir), so this checks THAT copy against
# the board's receipt of what the ratified hook hashes to - never the board root's
# own copy, which the lane never runs against.
if ($AllowEdits) {
    if (-not (Test-Path -LiteralPath $HookEnforcedReceipt)) {
        throw "hook-not-enforced: receipt missing at $HookEnforcedReceipt"
    }
    if ($null -eq $WorkDirHookSha256) {
        throw "hook-not-enforced: hook script missing in worktree: $WorkDirHookPath"
    }
    $hookEnforcedRec = Get-Content -LiteralPath $HookEnforcedReceipt -Raw | ConvertFrom-Json
    $receiptHookSha256 = ([string]$hookEnforcedRec.hookSha256).ToLowerInvariant()
    if ($WorkDirHookSha256 -ne $receiptHookSha256) {
        throw ("hook-not-enforced: worktree hook sha256={0} != receipt hookSha256={1}" -f $WorkDirHookSha256, $receiptHookSha256)
    }
}
# Round 7 (sol minor): routed through Invoke-GitCaptureUtf8 instead of a bare `& git ...`
# catch, so a failed rev-parse is distinguishable from "this gate does not apply to this
# lane" downstream -- the old form read a failed call and a legitimately-inapplicable gate
# as the same falsy $BaseSha, which the post-exit block then misclassified as 'not-applicable'
# instead of 'unavailable' (or, at post-exit, as "HEAD moved").
$BaseShaCapture = Invoke-GitCaptureUtf8 -WorkDir $WorkDir -GitArgs @('rev-parse', 'HEAD')
$BaseSha = $null
$BaseShaCaptureFailureReason = $null
if ($BaseShaCapture.ok) {
    $trimmed = $BaseShaCapture.stdout.Trim()
    if (-not [string]::IsNullOrWhiteSpace($trimmed)) { $BaseSha = $trimmed }
} else {
    $BaseShaCaptureFailureReason = "pre-launch rev-parse HEAD failed: $($BaseShaCapture.error)"
}
# LANE-NO-BACKGROUND-END-TURN-1 round 2 (sol major 1 / fable minor 3): the dirty-no-commit
# override below applies ONLY to editing Claude lanes, and only to tracked dirt the LANE
# ITSELF introduced. Snapshot a per-path CONTENT IDENTITY (round 3: sol minor / fable minor 2 --
# a raw status line cannot tell a further edit of an already-dirty path from no edit at all)
# HERE, before the child ever starts, so pre-existing dirt in a shared or already-dirty
# worktree can never be mistaken for work the lane left behind. Nothing between here and
# process launch touches $WorkDir's tracked files (settings.json and the prompt file are
# written under $RunDir / the board root, not $WorkDir), so this snapshot is equivalent to
# "immediately before launch".
$InitialTrackedDirt = $null
# Round 5 (sol minor 1): a failed PRE-launch snapshot must never read as "nothing was dirty" --
# that reading is a false-clean the post-exit comparison could then act on as ground truth. Kept
# separate from $InitialTrackedDirt itself (rather than folding a sentinel into the map) so the
# post-exit block below can distinguish "captured, empty" from "never captured" without
# inspecting map contents.
$InitialTrackedDirtUnavailableReason = $null
if ($AllowEdits -and $LANES[$Lane].engine -eq 'claude' -and -not $BaseShaCaptureFailureReason -and $BaseSha) {
    $preSnapshot = Get-TrackedDirtyContentIdentity -WorkDir $WorkDir
    if ($preSnapshot.ok) {
        $InitialTrackedDirt = $preSnapshot.map
    } else {
        $InitialTrackedDirtUnavailableReason = $preSnapshot.reason
    }
}

if (-not $RunDir) {
    $stamp = (Get-Date).ToUniversalTime().ToString('yyyyMMddTHHmmssZ')
    # The BOARD's fleet-runs, not the worktree's: a receipt inside a worktree vanishes with it, and the
    # product-ratio guard's coverage check reads the board tree first.
    $RunDir = Join-Path $RepoRoot ".claude-state\fleet-runs\$stamp"
}
Assert-NoLoneSurrogate -Text (@($RunDir, $WorkDir) + @($ImagePathsGiven))
if (-not (Test-Path -LiteralPath $RunDir)) { New-Item -ItemType Directory -Path $RunDir -Force | Out-Null }
$RunDir = (Resolve-Path -LiteralPath $RunDir).Path
Assert-NoLoneSurrogate -Text @($RunDir)

$cfg = $LANES[$Lane].Clone()
if ($ReasoningEffort) { $cfg.effort = $ReasoningEffort }

# ---------------------------------------------------------------- model identity (LANE-MODEL-CURRENCY-1)
# requestedModel is the lane's IDENTITY as authored in the table: an alias for a claude
# lane, a tier for a codex lane. Recorded even when -ModelOverride bypasses the normal
# resolution below, so a receipt always shows what was ASKED for beside what actually
# ran. resolvedModel starts 'unknown' -- a third state, never the requested string
# copied over -- and is filled in per engine below: a codex lane fills it the instant
# its tier resolves (or its override is accepted); a claude lane fills it only after the
# child exits, from the canonicalModel(s) its own JSON output reports it actually ran as.
$RequestedModel = if ($cfg.engine -in @('claude', 'agy')) { $cfg.model } else { $cfg.tier }
$PinnedByOverride = [bool]$ModelOverride
$ResolvedModel = 'unknown'
$AuxiliaryModels = @()
# LANE-MODEL-CURRENCY-1 round 2 (sol blocker 2): selectedModel is the PRE-LAUNCH choice (the
# exact `--model`/`-m` argument value) -- filled in per engine below, the instant that choice is
# made, never mistaken for proof the child ran. resolvedModel is filled in ONLY from evidence
# gathered after the child is known to have run (a codex lane: after WaitForExit, from a clean
# exit that produced real output; a claude lane: from its own JSON modelUsage, unchanged from
# above). A launch that never starts (Process.Start throws) still leaves selectedModel recorded,
# so a reader can always see what was ASKED to start, but resolvedModel stays 'unknown' -- never
# copied from selectedModel before the child is proven to have run.
$SelectedModel = $null
# MODEL-POSTURE-R16-1: the models catalogue's fetched_at behind a codex tier resolution (null for
# a claude lane, a -ModelOverride launch, or a resolution that never ran).
$CodexModelsFetchedAt = $null
$CodexModelsClientVersion = $null

# LANE-MODEL-CURRENCY-1 round 2 (sol blocker 1): owner ruling 2026-09-26 is that EVERY lane runs
# at high effort. $cfg.effort is already the fully-resolved effective value at this point (table
# default, then any -ReasoningEffort override just above), so this is the one place that can
# refuse a non-high value before it ever reaches a real provider process. The refusal is skipped
# only when $CLAUDE_EXE/$CODEX_EXE no longer equal their own $REAL_* twins declared beside them --
# the one way that happens is the containment fixture's text-replace of those two lines with a
# disposable shim (tests/coordination/test_lane_containment.py's prepare()), which by
# construction can never reach a real model regardless of what effort value is requested. The
# actual `throw` is deferred to just inside the main try below, so a refusal still produces a
# normal 'failed' receipt and non-zero exit rather than a silent pre-reservation script error.
# CODEX-KEY-PRIVATE-PIN-1: a codex lane resolves its exe FIRST, so this check -- and every later
# use of $exe (the MCP list probe, the launch) -- sees the binary that will actually run. A PINNED
# private install IS a real CLI, so $REAL_CODEX_EXE follows it and the high-effort refusal still
# applies to it; a fallback leaves both variables exactly as declared above.
$CodexExeStamp = $null
$CODEX_EXE_GLOBAL = $null
if ($cfg.engine -eq 'codex') {
    $CodexExeStamp = Resolve-CodexExe -ConfiguredExe $CODEX_EXE -RealExe $REAL_CODEX_EXE `
        -ReadLane (-not $AllowEdits) -PinFile $CODEX_PIN_FILE -PinRoot $CodexPinRoot
    if ($CodexExeStamp.pinState -eq 'PINNED') {
        # MODEL-POSTURE-R16-1: the one [codex-pin] line for a pinned lane is written once the model
        # is resolved (the codex branch below), because a pinned exe that never probed that model
        # is demoted to the global CLI first. $CODEX_EXE_GLOBAL is that fallback.
        $CODEX_EXE_GLOBAL = $CODEX_EXE
        $CODEX_EXE = $CodexExeStamp.path
        $REAL_CODEX_EXE = $CodexExeStamp.path
    } else {
        Write-Host ("[codex-pin] {0}: {1}; using {2} (codex {3})" -f $CodexExeStamp.pinState, $CodexExeStamp.detail,
            $CodexExeStamp.path, $(if ($CodexExeStamp.version) { $CodexExeStamp.version } else { 'version unknown' }))
    }
}
$RealExeForLane = switch ($cfg.engine) { 'claude' { $REAL_CLAUDE_EXE } 'agy' { $REAL_AGY_EXE } default { $REAL_CODEX_EXE } }
$ConfiguredExeForLane = switch ($cfg.engine) { 'claude' { $CLAUDE_EXE } 'agy' { $AGY_EXE } default { $CODEX_EXE } }
$LaneEffortMustBeHighRefusal = $null
if ($ConfiguredExeForLane -eq $RealExeForLane -and $cfg.effort -ne 'high') {
    $LaneEffortMustBeHighRefusal = "lane-effort-must-be-high: a real lane may only run at 'high' effort (owner ruling 2026-09-26); refusing effort '$($cfg.effort)' for lane '$Lane'."
}

# ATOMIC SLOT RESERVATION. The previous form was
#     while (Test-Path <candidate>) { $n++ }
# which is CHECK-THEN-ACT: two lanes launched concurrently into the same run dir
# both see the slot free, both pick it, and the second silently overwrites the
# first one's evidence. This session ran concurrent lanes, so the race was live.
# FileMode::CreateNew is a SINGLE filesystem operation that FAILS if the path
# already exists, so the winner is decided by the OS, not by our timing.
$base = $null
for ($n = 1; $n -le 999; $n++) {
    $candidate = Join-Path $RunDir ("{0}-{1:d3}" -f $Lane, $n)
    try {
        $fs = [System.IO.File]::Open(
            "$candidate.receipt.json",
            [System.IO.FileMode]::CreateNew,
            [System.IO.FileAccess]::Write,
            [System.IO.FileShare]::None)
        $fs.Dispose()
        $base = $candidate
        break
    } catch [System.IO.IOException] {
        continue   # someone else owns this slot; try the next
    }
}
if ($null -eq $base) { throw "Could not reserve a receipt slot in $RunDir after 999 attempts." }
$promptPath = "$base.prompt.txt"
$outPath    = "$base.out.txt"
$errPath    = "$base.err.txt"
$lastPath   = "$base.last.txt"
$rcptPath   = "$base.receipt.json"
$settingsPath = "$base.settings.json"

# RESERVED MARKER, written the instant the slot is taken and before ANY work.
# The atomic reservation above creates an EMPTY file, which is a valid claim but
# INVALID JSON - anything reading receipts while a lane is in flight crashes on
# it, and a crash between reservation and completion would leave that empty file
# as the only record. This is PEN-GAP-1's concern in receipt form: durable
# mutation must not precede durable explanation. The slot now always parses and
# always says what it is.
Write-Utf8NoBom $rcptPath (([ordered]@{
    schema   = 'mlv-app/fleet-lane-receipt/v1'
    state    = 'reserved'
    complete = $false
    lane     = $Lane
    card     = $Card
    reservedUtc = (Get-Date).ToUniversalTime().ToString('o')
} | ConvertTo-Json -Depth 4))

# CRASH-TOTAL RECEIPT. Every field the receipt needs is initialised BEFORE the
# try, so a failure anywhere still produces a well-formed receipt instead of
# nothing. The old code wrote the receipt only on the normal tail, outside any
# try/finally, with $ErrorActionPreference='Stop' - so any throw yielded ZERO
# receipt and a failed run was indistinguishable from one that never ran. That
# is the exact defect this runner's own card list called SWEEP-RECEIPT-1.
$startedUtc = (Get-Date).ToUniversalTime()
$swStartQpc = [System.Diagnostics.Stopwatch]::GetTimestamp()
$sw         = [System.Diagnostics.Stopwatch]::StartNew()
$deadlineQpc = $swStartQpc + [long]($TimeoutSec * [System.Diagnostics.Stopwatch]::Frequency)
$agyNoChildTimeout = $false
function Get-AgyRemainingMs { param([long]$Deadline) (([double]($Deadline - [System.Diagnostics.Stopwatch]::GetTimestamp())) * 1000.0) / [double][System.Diagnostics.Stopwatch]::Frequency }
$script:CodexShimDeadline = Get-CodexShimDeadline -Ms ($TimeoutSec * 1000.0)
$exitCode   = -999
$timedOut   = $false
$final      = ''
$failure    = $null
# Initialized here, before the try, so the finally never resolves a parent-scope $scratchDir
# (dynamic scoping) and removes a path this run did not create.
$scratchDir = $null
# A PROVIDER REFUSAL is a third outcome beside ran/threw: the child exited cleanly and
# the provider did no work. Detected from raw output after harvest; see lane-provider-refusal.ps1.
$providerRefusal = $null
# Set at the top of the try; initialised here so the finally's receipt never reads an unset variable.
$dispatchLedgerState = $null
$dispatchLedgerReservationId = $null
# Harvested child stdout; initialised here so the finally can classify work evidence on every path.
$stdout = ''
$stdoutTruncated = $false
$stderrTruncated = $false
$captureFault = $false
$agyDeadlineExpired = $false
$preAgyWorkEvidence = $null
# Codex answer (last-message file, else stdout) set at harvest; '' on every path that never harvested one.
$codexAnswerEvidence = ''
$authority  =[ordered]@{ permissionMode = 'unset'; allowedTools = 'unset'; sandbox = 'unset'; writableRoot = $null }
$denyRules  = @()
# LANE-NO-BACKGROUND-END-TURN-1 round 7: set here so a codex lane (which never enters the
# claude branch below) can be checked against $null under Set-StrictMode without a separate
# engine test at every read site.
$hookCopyPath = $null
$backgroundHookLaunchSha256 = $null
$backgroundInterpreterLaunchSha256 = $null
$jobHandle = [IntPtr]::Zero
$jobAssigned = $false
$promptDelivered = $false
$containedHost = $null
# Set to $true the INSTANT Process::Start returns for the claude engine (a plain
# boolean assignment cannot throw), BEFORE the pid/dictionary construction that
# builds $containedHost -- which CAN throw (PR #105 round 4). $containedHost alone
# cannot tell "Start was never called/never returned" apart from "Start returned
# but the record of it never got built"; $hostStarted can, because it is set
# unconditionally the moment a host process exists.
$hostStarted = $false
# Captured on its OWN line the instant Start returns (PR #105 round 5, this
# packet): a bare property read on a live Process, which the .NET contract
# binds before Start returns and which therefore cannot throw. Kept separate
# from $containedHost (whose own dictionary/build CAN still throw) so the
# post-start-unrecorded fallback always has a pid to report -- the pid is the
# only channel by which anyone later learns an orphan existed.
$hostPid = $null
# Fixed tokens for containment.ownerAbsentReason, chosen by WHERE the failure
# happened rather than by what its exception message said -- free text is not
# admissible evidence about a safety property (PR #105 round 4). Kept in one
# place; tests/coordination/test_lane_containment.py pins these as literals
# since it cannot import a .ps1 file, with a comment pointing back here.
$OWNER_ABSENT_NO_HOST_BUDGET = 'launch-budget-exhausted'  # unchanged text: line ~471's throw message, asserted verbatim since PR #105 round 3
$LAUNCH_NO_CHILD = 'launch-no-child'                      # receipt.failure when the claude child was never created (LANE-LAUNCH-NO-CHILD-TYPED-1)
$launchNoChild = $null
$outputDrain = $null          # LANE-RUNNER-IDLE-AFTER-CHILD-EXIT-1: set at harvest; stays null on a path that never reached it
$outputDrainTimedOut = $false
$awaitingChild = $false  # true only from the launch-frame write until the child control file is seen (r2: phase, not message, decides "no child")
$OWNER_ABSENT_NO_HOST_START_THREW = 'start-threw'        # Process::Start itself threw; no host was ever created
$OWNER_ABSENT_POST_START_UNRECORDED = 'post-start-unrecorded'  # Start returned (a host EXISTS) but $containedHost's own construction threw -- the genuinely ambiguous state
# Outcome of the PRE-ASSIGNMENT kill at line ~677 (host started but never
# joined the job, so a swallowed kill failure there is a genuine orphan, unlike
# the post-timeout kill at line ~602 where the job is kill-on-close and the
# tree is already terminated). A kill cannot be made infallible, but its
# failure can be made visible instead of vanishing into a bare `catch { }`
# (PR #105 round 5, sol PR #105 blocker).
$ownerKillAttempted = $false
$ownerKillOutcome = $null
$ownerKillDetail = $null
$OWNER_KILL_OUTCOME_ALREADY_EXITED = 'already-exited'  # host had already exited before the pre-assignment kill was attempted
$OWNER_KILL_OUTCOME_KILLED = 'killed'                  # Kill() did not throw AND WaitForExit's own return value was $true -- the host was OBSERVED to exit within the bounded wait
$OWNER_KILL_OUTCOME_KILL_WAIT_TIMEOUT = 'kill-wait-timeout'  # Kill() did not throw, but WaitForExit's return value was $false -- the bounded wait expired before the host was observed to exit. It MAY STILL BE ALIVE. (PR #105 final: WaitForExit(Int32) returns a bool and round 5 discarded it with [void], so a host that outlived the wait was misreported as 'killed' -- worse than the bare catch{} it replaced, since it manufactured false evidence instead of merely omitting true evidence.)
# LANE-RUNNER-IDLE-AFTER-CHILD-EXIT-1: how long a runner (and the contained host) keeps draining the child's stdout/stderr AFTER the
# direct child has exited. A descendant that inherited those pipes (an MCP server, a node helper) keeps them open long after the child is gone,
# and a bare `ReadToEndAsync().Result` waits for EOF, not for the process (Process.WaitForExit() does NOT: measured 27 ms against a
# pipe-holding descendant that kept ReadToEndAsync open for 20 s). Keep the literal on its own line: test_lane_containment.py shortens it.
$OUTPUT_DRAIN_GRACE_MS = 10000
# r5 H1: the post-exit re-read of a held image snapshot gets whatever lane budget is left, but never less than this, so a child that used
# the whole budget can still be verified (a few MB hash in well under a second); a stalled share is still cut at this bound.
$IMAGE_VERIFY_FLOOR_MS = 5000
# LANE-CONTAINED-CHILD-START-DEADLINE-1: how long the runner waits for the contained host to write <base>.child.json before it books
# contained-child-start-timeout (-> failure=launch-no-child). It was a fixed 10 s; PR 726 r2/r2b lost the launch after 13.3 s and 28.8 s
# on a loaded host (commit charge 75-78 %, worktreeSweep 205 s) although the host was merely slow, not broken. Bounded, never unbounded: the
# wait is still capped by -TimeoutSec at the call site. A retry was rejected because a second host could double-run the prompt.
# Keep the literal on its own line: test_lane_containment.py shortens it to reach the bound inside a test budget.
$CONTAINED_CHILD_START_WINDOW_MS = 45000.0
$OWNER_KILL_OUTCOME_KILL_THREW = 'kill-threw'         # Kill() or WaitForExit itself threw -- see ownerKillDetail for the raw message
$childIdentity = $null
$deadlineUtc = $startedUtc.AddSeconds($TimeoutSec)
$containment = $null
$proc = $null
# $null, never 0. An engine that does not REPORT cost and a run that cost nothing are
# different facts and this receipt will not merge them - the same rule the dispatcher's
# malformed-row counter follows.
$costUsd = $null; $numTurns = $null
$cacheCreateTokens = $null; $cacheReadTokens = $null; $outputTokens = $null
. (Join-Path $PSScriptRoot 'lane-provider-refusal.ps1')

try {

# LANE-MODEL-CURRENCY-1 round 2 (sol blocker 1): thrown here, first thing inside the main try --
# after the receipt slot is reserved (so this refusal gets a normal 'failed' receipt and non-zero
# exit, not a silent pre-reservation script error) but before the dispatch ledger row or any
# provider process, so a refused launch is never counted as an attempt.
if ($LaneEffortMustBeHighRefusal) { throw $LaneEffortMustBeHighRefusal }

# DISPATCH LEDGER ROW (plan 0.6: version-enforced all-venue accounting). Written after the receipt
# slot exists, so the row can name it, and before any provider process starts. A direct launch
# writes 'reserved' and counts toward the product-ratio guard's rate; a launch that
# Invoke-Workstream already reserved writes 'linked' and does not. A row that cannot be written
# refuses the launch, because a launch the ledger does not show breaks coverage for seven days.
if ($cfg.engine -eq 'agy' -and $AllowEdits) {
    throw "agy-edits-unsupported: agy diversity lanes are read-only (--mode plan --sandbox)"
}
$dispatchLedgerState = $null
$dispatchLedgerReservationId = $null
$pendingLedgerState = if ($DispatchReservationId) { 'linked' } else { 'reserved' }
$pendingLedgerReservationId = if ($DispatchReservationId) { $DispatchReservationId } else { [guid]::NewGuid().ToString() }
$ledgerWriteState = @{ rowWritten = $false; writeUncertain = $false }
try {
    $ledgerWaitMs = 30000
    $ledgerDeadlineQpc = if ($cfg.engine -eq 'agy') { $deadlineQpc } else { 0L }
    Add-DispatchLedgerRow -Path $DispatchLedgerPath -WaitTimeoutMs $ledgerWaitMs -DeadlineQpc $ledgerDeadlineQpc -UseDeadline:($cfg.engine -eq 'agy') -WriteState $ledgerWriteState -Row ([ordered]@{
        schemaVersion = 2
        venue         = 'invoke-lane'
        reservationId = $pendingLedgerReservationId
        state         = $pendingLedgerState
        card          = $Card
        lane          = $Lane
        allowEdits    = [bool]$AllowEdits
        runDir        = $RunDir
        receiptPath   = $rcptPath
        recordedUtc   = (Get-Date).ToUniversalTime().ToString('o')
    })
    $dispatchLedgerState = $pendingLedgerState
    $dispatchLedgerReservationId = $pendingLedgerReservationId
    if ($cfg.engine -eq 'agy' -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {
        throw [System.TimeoutException]::new('dispatch-ledger-budget-exhausted')
    }
} catch [System.TimeoutException] {
    if ($ledgerWriteState['rowWritten']) {
        $dispatchLedgerState = $pendingLedgerState
        $dispatchLedgerReservationId = $pendingLedgerReservationId
    } elseif ($ledgerWriteState['writeUncertain']) {
        $dispatchLedgerState = 'uncertain'
        $dispatchLedgerReservationId = $pendingLedgerReservationId
    }
    if ($cfg.engine -eq 'agy' -and (Get-AgyRemainingMs $deadlineQpc) -le 0) { throw }
    throw "dispatch-ledger-write-failed: $($_.Exception.Message)"
} catch {
    if ($ledgerWriteState['rowWritten']) {
        $dispatchLedgerState = $pendingLedgerState
        $dispatchLedgerReservationId = $pendingLedgerReservationId
    } elseif ($ledgerWriteState['writeUncertain']) {
        $dispatchLedgerState = 'uncertain'
        $dispatchLedgerReservationId = $pendingLedgerReservationId
    }
    if ($cfg.engine -eq 'agy' -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {
        throw [System.TimeoutException]::new("dispatch-ledger-budget-exhausted: $($_.Exception.Message)")
    }
    throw "dispatch-ledger-write-failed: $($_.Exception.Message)"
}

Write-Utf8NoBom $promptPath $Prompt

# ---------------------------------------------------------------- build argv
# Argument ARRAYS, never a concatenated string: this repo has paths with spaces
# and a '!' in them, and string-built command lines have mis-split here before.
if ($cfg.engine -eq 'claude') {
    $exe  = $CLAUDE_EXE
    $claudeLaunchModel = if ($ModelOverride) { $ModelOverride } else { $cfg.model }
    # LANE-MODEL-CURRENCY-1 round 2: the pre-launch choice, same discipline as the codex branch
    # below -- resolvedModel is still filled in only from the child's own modelUsage, never copied
    # from this.
    $SelectedModel = $claudeLaunchModel
    $argv = @('-p', '--model', $claudeLaunchModel, '--output-format', 'json', '--add-dir', $WorkDir)
    if ($ExtraReadDir) { $argv += @('--add-dir', $ExtraReadDir) }
    if ($MaxTurns -gt 0) { $argv += @('--max-turns', [string]$MaxTurns) }
    # Settings file written to the RUN DIR so the grant is auditable beside the receipt that
    # it produced, rather than being an invisible property of the invocation. Round 6
    # (swarm ruling, 2026-09-22): every Claude-engine lane now gets this file -- previously
    # only a non-bulk-reads lane did -- because it is now also how the lane-no-background
    # PreToolUse hook is wired; the Read deny rules stay conditional on -AllowBulkReads exactly
    # as before.
    # Round 7 (sol major 3): docs/Start-EditingLane.ps1 resolves and runs Invoke-Lane.ps1 FROM
    # $WorkDir for every editing lane, so $PSScriptRoot -- and $LANE_NO_BACKGROUND_HOOK beside
    # it -- is INSIDE the lane's own writable worktree; an editing lane keeps Write/Edit/Bash
    # for its whole session and could alter its own gate script before ever calling Bash. Copy
    # the source into THIS run's reserved, board-rooted slot (never $WorkDir, unlike
    # $PSScriptRoot) before it is ever registered, and point the registration at the copy, not
    # at the source. Hashed immediately so the receipt records exactly what shipped.
    $hookCopyPath = "$base.lane-no-background.py"
    try {
        Copy-Item -LiteralPath $LANE_NO_BACKGROUND_HOOK -Destination $hookCopyPath -Force -ErrorAction Stop
        $backgroundHookLaunchSha256 = (Get-FileHash -LiteralPath $hookCopyPath -Algorithm SHA256).Hash.ToLowerInvariant()
    } catch {
        throw "background-gate-copy-failed: $($_.Exception.Message)"
    }
    # Round 9: resolution can come back empty (checked override, PATH, and known locations, and
    # none of them exist on this host). An unrunnable hook command denies nothing, so refuse the
    # launch here, before ever building the registered string or running the self-test against a
    # command that could never have worked -- same fail-closed posture the self-test itself
    # enforces below, just one step earlier because there is no command to even attempt yet.
    if (-not $PYTHON_EXE) {
        throw "background-gate-interpreter-not-found: no Python interpreter resolved ($($PYTHON_EXE_RESOLUTION.Source)); an unrunnable hook command denies nothing, so the launch is refused rather than registering one that cannot run."
    }
    # Round 14 (sol major, r13): the hook COPY gets a launch-hash/post-run-rehash tamper check
    # (below and at the post-run section), but the INTERPRETER named as exec form's `command` --
    # a user-writable executable this launcher only ever proves ONCE, at self-test time -- got
    # none. An editing lane's own allowed foreground Bash/PowerShell call can delete or replace
    # that executable after the self-test passes; every later hook spawn then fails, which the
    # vendor docs this PR already cites (round 7 comment above) treat as a NON-BLOCKING error, so
    # `run_in_background: true` would proceed while the receipt still read `denied-by-settings-
    # hook`. Same treatment as the hook copy: hash it now, before it is ever spawned, and compare
    # again after the run (post-run section, below `background-gate-tampered` for the hook copy).
    # Hashed BEFORE the self-test below so the recorded hash is provably of the exact bytes the
    # self-test itself just proved deny -- not a later, possibly-already-different file at the
    # same path.
    try {
        $backgroundInterpreterLaunchSha256 = (Get-FileHash -LiteralPath $PYTHON_EXE -Algorithm SHA256).Hash.ToLowerInvariant()
    } catch {
        throw "background-gate-interpreter-not-found: resolved interpreter $PYTHON_EXE could not be hashed: $($_.Exception.Message)"
    }
    # Round 13 (hub ruling): registered in EXEC FORM (`args` present) -- Claude Code resolves
    # `command` as an executable and spawns it directly with `args` as the argument vector, "no
    # shell" (code.claude.com/docs/en/hooks, "Exec form and shell form", quoted in full above
    # $PYTHON_EXE's resolver and in this round's summary.md). There is no shell kind to select,
    # classify, or fall back between, so rounds 10-12's Git-Bash-preferred/PowerShell-fallback
    # loop, and round 9's "neither shell resolved" refusal, are gone entirely -- the only
    # remaining executable is the already-resolved interpreter.
    #
    # Round 7 (sol major 2): a missing or wrong-path interpreter cannot be detected FROM INSIDE
    # the hook -- Claude Code treats a failed hook COMMAND as a non-blocking error and the tool
    # call proceeds, so a receipt claiming the gate denies background work could be false while
    # every route stayed open. Prove it, synchronously, before this lane is ever launched: invoke
    # the EXACT executable-plus-argv the settings file registers and require the fail-closed deny
    # (exit 2, lane-no-background.py's own protocol). A launch whose self-test does not pass never
    # starts the provider -- the throw below is caught by this script's own top-level try/catch,
    # which still writes a well-formed 'failed' receipt naming this exact reason.
    #
    # Round 11 (sol minor / fable minor 2), still true under exec form: exit 2 ALONE is not proof
    # the hook ran and denied THIS payload -- lane-no-background.py's own fail-closed empty-stdin
    # path also exits 2, and Python itself exits 2 when the registered script path is missing or
    # misquoted (it prints its own "can't open file" message and nothing the hook would ever say).
    # The hook's own DENY_REASON text ("headless lane: ... a headless lane has no later turn")
    # only ever reaches stdout/stderr on the genuine `run_in_background: true` branch -- neither
    # fail-closed-input path nor a Python launch failure prints it -- so requiring it in the
    # captured self-test output is a positive proof the DENY branch itself ran, not merely that
    # something upstream returned 2.
    $backgroundGateExpectedDenySubstring = 'headless lane'
    $backgroundGateSelfTestDenyPayload = '{"tool_name":"Bash","tool_input":{"command":"echo x","run_in_background":true}}'
    # Round 11 (sol minor / fable minor 2): a deny-only self-test cannot distinguish "the gate
    # discriminates on run_in_background" from "this executable always exits 2 no matter what" --
    # a subject and a control that differ is the only thing that proves discrimination. Run the
    # SAME executable-plus-argv against a non-background payload and require it to be ALLOWED
    # (exit 0) before trusting the deny result above.
    $backgroundGateSelfTestAllowPayload = '{"tool_name":"Bash","tool_input":{"command":"echo x","run_in_background":false}}'
    # Round 13: PowerShell's call operator with an ARGUMENT ARRAY ($PYTHON_EXE, $hookCopyPath as
    # two distinct elements, never a joined string) invokes the exact same executable-plus-argv
    # pair exec form itself performs -- no shell tokenizes either side. One executable, one argv,
    # one proof; there is no candidate list left to enumerate.
    try {
        $denyOutput = $backgroundGateSelfTestDenyPayload | & $PYTHON_EXE $hookCopyPath 2>&1
        $denyExit = $LASTEXITCODE
    } catch {
        throw "background-gate-selftest-failed: interpreter invocation threw: $($_.Exception.Message)"
    }
    $denyOutputText = ($denyOutput -join ' | ')
    if ($denyExit -ne 2 -or $denyOutputText -notlike "*$backgroundGateExpectedDenySubstring*") {
        throw "background-gate-selftest-failed: expected exit 2 with a deny reason containing '$backgroundGateExpectedDenySubstring' from the exact registered executable and argv, got exit $denyExit; output: $denyOutputText"
    }
    try {
        $allowOutput = $backgroundGateSelfTestAllowPayload | & $PYTHON_EXE $hookCopyPath 2>&1
        $allowExit = $LASTEXITCODE
    } catch {
        throw "background-gate-selftest-failed: positive-control invocation threw: $($_.Exception.Message)"
    }
    if ($allowExit -ne 0) {
        throw "background-gate-selftest-failed: positive control failed -- a non-background payload through the exact registered executable and argv was expected to be ALLOWED (exit 0) but got exit $allowExit; output: $($allowOutput -join ' | '); a self-test that cannot show BOTH a deny and an allow does not prove the gate discriminates"
    }
    # Matcher covers BOTH shell tools carrying `run_in_background` (round 7, sol major 1 /
    # fable major): PowerShell has the same parameter Bash does, and the sanctioned editing
    # dispatch (docs/Start-EditingLane.ps1) grants PowerShell to every editing lane. The
    # script's own should_deny check is now tool-name-agnostic as a second, independent gate
    # (see lane-no-background.py), so this matcher narrows WHICH calls invoke the hook at all,
    # not which calls the hook is capable of denying.
    # Round 13: `args` present makes this EXEC FORM -- `command` is the executable
    # (code.claude.com/docs/en/hooks, "Command hook fields": "With `args`, the executable to
    # spawn directly"), `args` is the argument vector, and `shell` is "ignored when `args` is
    # set" -- omitted rather than written misleadingly.
    $settingsObj = [ordered]@{
        hooks = [ordered]@{
            PreToolUse = @(
                [ordered]@{
                    matcher = 'Bash|PowerShell'
                    hooks   = @(
                        [ordered]@{
                            type    = 'command'
                            command = $PYTHON_EXE
                            args    = @($hookCopyPath)
                        }
                    )
                }
            )
        }
    }
    # LANE-AUTO-MEMORY-OFF-1: headless lanes should not use Claude Code auto memory (the NA-7 machine-memory deny class).
    # The generated settings turn auto memory off (settings key only, hub decision 2026-11-20T10:50Z; honored through
    # --settings, measured 2026-11-20T13:03Z) UNLESS the launching environment already carries the inherited
    # auto-memory override variable with a value that forces memory on. This launcher does not clear, pin or detect
    # that variable (owner boundary NA-3 forbids touching that variable family) and no current launcher sets it.
    # A higher-precedence administrator-managed policy settings file that turns memory on would also win over this key.
    $settingsObj.autoMemoryEnabled = $false
    if (-not $AllowBulkReads) {
        $denyRules = @(
            'Read(**/gpu-lane-impl-review-sync.md)',
            'Read(**/queue.json)',
            'Read(**/claude-resume-CURRENT.md)',
            'Read(**/fable-resume-CURRENT.md)',
            'Read(**/orchestrator-resume-CURRENT.md)'
        )
        $settingsObj.permissions = [ordered]@{ deny = $denyRules }
    }
    Write-Utf8NoBom $settingsPath ($settingsObj | ConvertTo-Json -Depth 6)
    $argv += @('--settings', $settingsPath)
    if ($AllowEdits) {
        # 0.1: acceptEdits still takes an explicit --allowedTools list - the mode
        # decides HOW an allowed tool behaves (auto-accept vs prompt), the list
        # decides WHICH tools are allowed at all. 'ALL' was refused above.
        $argv += @('--permission-mode', 'acceptEdits', '--allowedTools', $AllowedTools)
    } else {
        # No read-only permission mode exists, so restrict the TOOLS instead.
        # COMMA-SEPARATED, ONE TOKEN: --allowedTools is VARIADIC, so passing the
        # tools as separate arguments makes it swallow the positional prompt that
        # follows and the CLI dies with "Input must be provided...".
        $argv += @('--permission-mode', 'dontAsk',
                   '--allowedTools', 'Read,Grep,Glob')
        # A permission allowlist does not hide other tools from the model. A
        # readonly review previously burned its turn cap retrying denied shells.
        $capabilityNotice = 'This read-only lane has permission to use only Read, Grep, and Glob. Bash, PowerShell, editing tools, Agent, and Task are unavailable: do not call or retry them. Inspect hub-exported diffs and evidence with the available read tools. If a required export is missing, name that missing evidence and return an unmeasured finding; do not claim you ran shell commands or tests.'
        $argv += @('--append-system-prompt', $capabilityNotice)
    }
    # Prevent nested provider fan-out through the CLI's supported deny surface, AND
    # deny every tool that hands a headless lane a LATER turn it does not have.
    # LANE-NO-BACKGROUND-END-TURN-1 (2026-09-22): four headless `claude -p` implementer
    # lanes ended their final turn on "I'll resume when the background job completes" --
    # a headless lane gets no later turn, so the work sat uncommitted with no receipt.
    # Monitor/ScheduleWakeup/CronCreate/CronDelete/RemoteTrigger/TaskCreate all promise a
    # callback this process cannot receive, and Workflow fans out background-orchestrated
    # work the launching lane cannot supervise. One comma-separated token avoids the same
    # variadic swallowing hazard as allowedTools. Built from $DENIED_TOOLS_DISPLAY, the same
    # list the pre-reservation rejection above checks against.
    $argv += @('--disallowedTools', ($DENIED_TOOLS_DISPLAY -join ','))
    # PROMPT GOES VIA STDIN, NOT AS A POSITIONAL ARGUMENT. Several claude flags
    # (--allowedTools, --add-dir) are VARIADIC and keep consuming every following
    # token that does not start with '-', so a trailing positional prompt is
    # silently absorbed into the flag's value list and the CLI then dies with
    # "Input must be provided either through stdin or as a prompt argument".
    # stdin has no such ambiguity and no command-line length limit.
    $stdinContent = $Prompt
    # CAUSAL-REACH-1: the receipt used to record only allowEdits, which says what a
    # lane may WRITE and nothing about what it may CAUSE. Record the actual granted
    # authority so a receipt can be audited against the policy that produced it.
    $authority = [ordered]@{
        permissionMode = if ($AllowEdits) { 'acceptEdits' } else { 'dontAsk' }
        allowedTools   = if ($AllowEdits) { $AllowedTools } else { 'Read,Grep,Glob' }
        sandbox        = 'n/a (claude)'
        writableRoot   = if ($AllowEdits) { $WorkDir } else { $null }
        maxTurns       = if ($MaxTurns -gt 0) { $MaxTurns } else { 'unset' }
        bulkReads      = if ($AllowBulkReads) { 'ALLOWED' } else { 'DENIED' }
        denyRules      = if ($AllowBulkReads) { @() } else { $denyRules }
        disallowedTools = $DENIED_TOOLS_DISPLAY
        capabilityNotice = if ($AllowEdits) { $null } else { $capabilityNotice }
        # Round 6 (swarm ruling): --disallowedTools cannot reach run_in_background -- it is a
        # parameter of a tool call, not a separate tool name -- so the settings-file
        # PreToolUse hook wired above is the actual mechanism, with the dirty-no-commit receipt
        # check as the after-the-fact backstop. See docs/lane-containment.md.
        # Round 7: renamed from backgroundBash now that the matcher and the hook's own check
        # both cover PowerShell (and, for the hook's own check, any tool) alongside Bash. The
        # self-test above already proved the copy denies before this lane ever started;
        # backgroundHookSha256 is the copy's hash at that instant -- compared again after the
        # run below, where a mismatch overwrites this value with 'background-gate-tampered'.
        backgroundGate       = 'denied-by-settings-hook'
        backgroundHookSha256 = $backgroundHookLaunchSha256
        # Round 9: the resolved interpreter path (never a pin) plus WHERE it came from --
        # override, PATH, or a known location -- so a receipt can be audited against what
        # actually ran the gate on this host, not what a stale comment claims is pinned.
        # Round 13: rounds 9-12's backgroundGateShellKind/-Path/-Source/-ValidatedCandidates are
        # GONE -- there is no shell kind, no shell executable, and no candidate list once the
        # hook is registered in exec form (see the round-13 comment above the settings object).
        # backgroundGateForm records that fact directly: 'exec' means Claude Code spawns
        # backgroundGateInterpreterPath with backgroundGateHookArgs as its argv, with no shell
        # auto-detection step this launcher had to out-guess.
        backgroundGateInterpreterPath   = $PYTHON_EXE
        backgroundGateInterpreterSource = $PYTHON_EXE_RESOLUTION.Source
        backgroundGateForm              = 'exec'
        backgroundGateHookArgs          = @($hookCopyPath)
        # Round 14: same treatment, same field shape, as backgroundHookSha256 above -- the
        # resolved interpreter's own hash at the instant the self-test proved it denies. Compared
        # again post-run below; a mismatch or a now-missing interpreter overwrites
        # backgroundGate to 'background-gate-tampered' exactly the way a hook-copy mismatch does,
        # never a separate state -- both are "this run's proof no longer describes what could
        # have run" and are not distinguishable in severity, so this reuses that one literal
        # rather than inventing an 'unverified' third state that would only blur the same fact.
        backgroundGateInterpreterSha256 = $backgroundInterpreterLaunchSha256
    }
} elseif ($cfg.engine -eq 'agy') {
    if ($AllowEdits) { throw "agy-edits-unsupported: agy diversity lanes are read-only (--mode plan --sandbox)" }
    $exe = $AGY_EXE
    if (-not (Test-Path -LiteralPath $exe)) { throw "launcher missing: $exe" }
    $SelectedModel = if ($ModelOverride) { $ModelOverride } else { $RequestedModel }
    $launchFile = $exe
    $launchArgv = @(
        '--input-format', 'stream-json',
        '--output-format', 'stream-json',
        '--model', $SelectedModel,
        '--mode', 'plan',
        '--sandbox',
        '--print-timeout', ("{0}s" -f $TimeoutSec),
        '-p='
    )
    $stdinContent = (@{
        event   = 'user'
        message = @{
            role    = 'user'
            content = $Prompt
        }
    } | ConvertTo-Json -Compress -Depth 4)
    $authority = [ordered]@{
        permissionMode = 'plan'
        allowedTools   = 'READ_ONLY'
        sandbox        = 'sandbox'
        writableRoot   = $null
        maxTurns       = 'n/a (agy stream-json)'
        denyRules      = @()
    }
} else {
    $exe  = $CODEX_EXE
    $sandbox = if ($AllowEdits) { 'workspace-write' } else { 'read-only' }
    # LANE-MODEL-CURRENCY-1: the table names a TIER, never a pinned slug, so it is
    # resolved to the current highest-version model HERE, at launch -- fail closed
    # (throws) rather than falling back to a guess. -ModelOverride bypasses this
    # resolution entirely for an explicit, auditable pin (recorded as pinnedByOverride).
    $codexLaunchModel = if ($ModelOverride) {
        $ModelOverride
    } else {
        if (-not $PYTHON_EXE) {
            throw "codex-tier-resolution-failed: no Python interpreter resolved ($($PYTHON_EXE_RESOLUTION.Source)) to resolve tier '$($cfg.tier)'."
        }
        $tierResolution = Resolve-CodexModelTier -Tier $cfg.tier -PythonExe $PYTHON_EXE
        $CodexModelsFetchedAt = $tierResolution.FetchedAt
        $CodexModelsClientVersion = $tierResolution.ClientVersion
        $tierResolution.Model
    }
    # MODEL-POSTURE-R16-1: a PINNED private codex only ever proved the models Promote-CodexPin
    # probed. A newer model (e.g. gpt-6.1-sol appearing in the catalogue) may be one the pinned
    # CLI silently cannot run, so a pinned read-only lane whose resolved model is not among the
    # pin's probed slugs runs on the global CLI instead, with the typed state PIN_MODEL_UNPROBED.
    if ($CodexExeStamp -and $CodexExeStamp.pinState -eq 'PINNED') {
        $unprobed = Test-PinModelUnprobed -ExeStamp $CodexExeStamp -Model $codexLaunchModel
        if ($unprobed) {
            Set-CodexExeStampModelUnprobed -ExeStamp $CodexExeStamp -Model $codexLaunchModel -GlobalExe $CODEX_EXE_GLOBAL
            $CODEX_EXE = $CODEX_EXE_GLOBAL
            $REAL_CODEX_EXE = $CODEX_EXE_GLOBAL
            $exe = $CODEX_EXE
        }
        Write-Host ("[codex-pin] {0}: {1}{2}" -f $CodexExeStamp.pinState, $CodexExeStamp.detail,
            $(if ($unprobed) { "; using $($CodexExeStamp.path) (codex $(if ($CodexExeStamp.version) { $CodexExeStamp.version } else { 'version unknown' }))" } else { '' }))
    }
    # LANE-MODEL-CURRENCY-1 round 2 (sol blocker 2): this is the PRE-LAUNCH choice, recorded as
    # selectedModel -- NOT resolvedModel. The previous code assigned this straight to
    # resolvedModel here, before Process.Start below, so a missing/unstartable codex executable
    # (Process.Start throws) produced a 'failed' receipt that still named this slug as
    # resolvedModel -- a model that never ran. resolvedModel is now filled in only after the
    # child is proven to have run (see the harvest section below), and stays 'unknown' on any
    # start failure.
    $SelectedModel = $codexLaunchModel
    # -s and -c are set EXPLICITLY per call. ~/.codex/config.toml carries
    # approval_policy=never + sandbox_mode=danger-full-access globally, which is
    # fine for a watched interactive session and NOT fine for automated fan-out.
    # CODEX-READONLY-SANDBOX-UNELEVATED-1 (HUB RULING 2026-10-09T00:20:00Z): on Windows the
    # ELEVATED sandbox setup runs a read/execute validation that fails with os error 32 on an
    # in-use node_repl.exe ("setup refresh had errors"), so exec_command is rejected and a
    # read-only lane reviews nothing while still exiting 0. A read-only lane therefore runs the
    # UNELEVATED Windows sandbox, set per call here and never in the user-global config.toml.
    # workspace-write is untouched. Recorded as authority.windowsSandbox.
    # CODEX-KEY-PRIVATE-PIN-1: a PINNED read-only lane runs the sandbox its pin was promoted on
    # (elevated where that version's elevated setup measured working, which enforces deny-read);
    # every fallback keeps #329's unelevated choice. Always explicit, never left to config.toml.
    $windowsSandbox = if ($sandbox -eq 'read-only' -and [Environment]::OSVersion.Platform -eq [PlatformID]::Win32NT) {
        if ($CodexExeStamp -and $CodexExeStamp.pinState -eq 'PINNED') { $CodexExeStamp.pinWindowsSandbox } else { 'unelevated' }
    } else { 'default' }
    $windowsSandboxArgs = if ($windowsSandbox -ne 'default') { @('-c', ('windows.sandbox="{0}"' -f $windowsSandbox)) } else { @() }
    # CODEX-KEY-MCP-ESCAPE-1 (HUB RULING wf_d36c1040-11d): a read-only lane gets NO MCP tool,
    # since every MCP server runs outside the sandbox (see Get-CodexMcpDisableArgs). Throws, so
    # the launch is refused, when the server list cannot be read. workspace-write is untouched.
    # r11 (sol r10 B1/B2, fable r10 B1): the codex child is never a cmd.exe running the shim (see Resolve-CodexShimLaunch); an
    # unsupported shim is refused here, typed, before launch, and the bytes read here are re-hashed immediately before Process.Start.
    # r12 (CI run 41644166247, ADVISORY A3 on c4f381a7): resolved BEFORE the 'mcp list' probe, which runs this same launch. r11 ran the
    # probe on the raw shim through cmd.exe first: on Windows Server 2025 'nul.exe' is no longer the NUL device, so the fixture shim
    # '<inner><nul.exe %*' failed inside cmd.exe, the probe refused the lane as codex-mcp-list-unreadable (exit 127), and the resolver's
    # typed refusal never ran. On Windows 10 'nul.exe' is still NUL, which is why the same test passed locally.
    $codexLaunch = Resolve-CodexShimLaunch -Exe $exe
    $mcpServers = 'default'; $mcpDisabledServers = @(); $mcpArgs = @()
    if ($sandbox -eq 'read-only') {
        $mcpListTimeoutMs = [int][math]::Min(60000.0, [math]::Max(1.0, ($TimeoutSec * 1000.0) - $sw.Elapsed.TotalMilliseconds))
        $mcpDisable = Get-CodexMcpDisableArgs -CodexLaunch $codexLaunch -WorkDir $WorkDir -TimeoutMs $mcpListTimeoutMs
        $mcpServers = 'disabled'; $mcpDisabledServers = @($mcpDisable.Servers); $mcpArgs = @($mcpDisable.Args)
    }
    # VISUAL-JUDGE-TERRA-LANE-1: `-i, --image <FILE>...` is VARIADIC on codex 0.160.1 (codex-image-flag.txt), so
    # each `-i <path>` pair sits BEFORE `-m` (a flag token always ends the list) and is never the last option
    # before the '-' stdin marker, which a trailing variadic could otherwise swallow as one more "file".
    # Snapshot every image into the run dir and attach THE COPY, hashed after the copy: the receipt's sha256/bytes
    # describe the very bytes codex reads, whatever happens to the source afterwards (adversary A2). The copies stay
    # in the run dir as evidence of exactly what the judge saw.
    $imageSeq = 0
    # r12 (Dot improvement on c4f381a7, item 4): the cmd.exe metacharacter ('%' '^' '&' '(' ')') and delayed-expansion ('!') refusals were
    # for an argument cmd.exe forwards via %*. The codex launch is a direct CreateProcess (Assert-CodexLaunchFits refuses a batch file), which
    # hands every -i path to codex unchanged, so those refusals are gone from this path. The genuine constraints stay: ',' (codex splits an
    # -i value on commas), the snapshot/hold/reparse checks, and the native command-line bound.
    foreach ($attachment in $ImageAttachments) {
        $imageSeq++
        $snapshot = '{0}.image-{1:d2}{2}' -f $base, $imageSeq, $attachment.ext
        if ($snapshot.Contains(',')) { throw "image-path-bad-character: the image snapshot path contains ',' (codex splits an -i value on commas): $snapshot" }
        $snapshotInfo = Copy-ImageSnapshot -Source $attachment.source -Dest $snapshot -Clock $sw -LimitMs ($TimeoutSec * 1000.0) -RefuseBang $false -RefuseCmdMeta $false
        # A3: prove the EXACT string handed to codex is a native file path (no provider prefix, resolvable by .NET).
        # r5 B1: that string is the RESOLVED path of the held object (Copy-ImageSnapshot's Path), not the name the copy went through.
        $snapshot = [string]$snapshotInfo.Path
        if (-not [System.IO.File]::Exists($snapshot)) { throw "image-path-missing: the image snapshot is not a native file path: $snapshot" }
        $attachment.path   = $snapshot
        $attachment.sha256 = $snapshotInfo.sha256
        $attachment.bytes  = $snapshotInfo.bytes
        $ImageHolds.Add($snapshotInfo.Hold)
    }
    # post-snapshot-pre-launch-tick: from here codex reads ONLY the snapshot paths in $attachment.path; the source is never consulted again.
    $imageArgs = @()
    foreach ($attachment in $ImageAttachments) { $imageArgs += @('-i', $attachment.path) }
    $argv = @('exec') + $imageArgs + @(
              '-m', $codexLaunchModel,
              '-c', ("model_reasoning_effort=`"{0}`"" -f $cfg.effort),
              '-s', $sandbox) + $windowsSandboxArgs + $mcpArgs + @(
              '-C', $WorkDir,
              '-o', $lastPath,
              '--skip-git-repo-check',
              '-')
    # r12 (adversary A2, Dot B1 on c4f381a7): the command line bounded is the RESOLVED one (program + prefix + argv) derived from the single
    # shim read above, held to the limit of the transport that runs it (CreateProcess). Set-CodexLaunchStartInfo bounds it again, re-hashes
    # the shim, and sets the start info immediately before Process.Start.
    $null = Assert-CodexLaunchFits -Launch $codexLaunch -Argv $argv -ImageCount @($ImageAttachments).Count
    $launchFile = [string]$codexLaunch.FileName
    $launchArgv = @($codexLaunch.PrefixArgs) + $argv
    # post-shim-resolution-tick
    Write-Host ("[codex-launch] {0}: {1}{2}" -f $codexLaunch.Kind, $launchFile, $(if ($codexLaunch.Shim) { " (shim $($codexLaunch.Shim) sha256 $($codexLaunch.ShimSha256))" } else { '' }))
    # '-' MEANS "READ THE PROMPT FROM STDIN", and it is not optional here.
    # Passing a multi-line prompt POSITIONALLY is silently TRUNCATED AT THE FIRST
    # NEWLINE, because the launcher is a .cmd batch wrapper and cmd.exe breaks the
    # argument there. Measured 2026-08-29: a 3,243-byte review prompt arrived as
    # its first line only, and the lane answered "what would you like me to do?"
    # in 10.9s with exit 0 - a SUCCESSFUL-LOOKING run that reviewed nothing.
    $stdinContent = $Prompt
    $authority = [ordered]@{
        permissionMode = 'n/a (codex)'
        allowedTools   = 'ALL'
        sandbox        = $sandbox
        windowsSandbox = $windowsSandbox
        mcpServers     = $mcpServers
        mcpDisabledServers  = $mcpDisabledServers
        mcpDisabledFeatures = if ($mcpServers -eq 'disabled') { @($CODEX_MCP_DISABLED_FEATURES) } else { @() }
        writableRoot   = if ($AllowEdits) { $WorkDir } else { $null }
        maxTurns       = 'n/a (codex exec has no turn cap)'
        bulkReads      = 'ALLOWED (codex takes no settings deny-list)'
        denyRules      = @()
    }
}

# ---------------------------------------------------------------- run, bounded
# Keep the stopwatch started at reservation: setup and child startup consume the
# same wall budget as provider execution.

# LAUNCH VIA ProcessStartInfo.ArgumentList, NOT Start-Process -ArgumentList.
# Start-Process joins an array into ONE command-line string without quoting the
# elements, so this repo's own path - "C:\!Layi Wkspc\MLV-App", which contains a
# space - arrives SPLIT and codex rejects the fragment as an unexpected argument.
# ArgumentList is a real collection and .NET applies correct per-argument
# escaping (including the special .cmd rules), so a path with spaces survives.
$psi = [System.Diagnostics.ProcessStartInfo]::new()
$psi.WorkingDirectory       = $WorkDir
$psi.UseShellExecute        = $false
$psi.CreateNoWindow         = $true
[void]$psi.Environment.Remove('MLV_DISPATCH_RESERVATION_ID')
# LANE-PROMPT-ENV-DIRECT-DISPATCH-1: tools\hooks\mlv-never-authorized.py NA-4 reads the lane's CLIP_OR_NONE: line from the file named by MLV_LANE_PROMPT, and with
# it unset denies every *.mlv outside the tracked fixtures. Only docs\Start-EditingLane.ps1 exported it (into ITS OWN session), so a lane started by
# dispatch-lane.ps1 or a bare Invoke-Lane call ran with it unset and could never be authorized for a clip. Setting it HERE, on the child's $psi (not
# $env:), covers every route, names the same file this launcher read, and never touches the caller's session. An inline -Prompt has no file: drop any
# inherited value so a stale path from the caller cannot authorize clips for a prompt it never described. (Not an ANTHROPIC_/OPENAI_/CLAUDE_CODE_ name: NA-3.)
if ($LanePromptPath) { $psi.Environment['MLV_LANE_PROMPT'] = $LanePromptPath } else { [void]$psi.Environment.Remove('MLV_LANE_PROMPT') }
# $cfg.effort is already the EFFECTIVE value here (table default, overridden by -ReasoningEffort
# a few lines up), so gating on it -- rather than only on the raw override -- makes a table
# effort (e.g. fable/opus/sol/luna at 'high') actually reach the child instead of being recorded
# in the receipt but never applied to the process that ran.
if ($cfg.engine -eq 'claude' -and $cfg.effort) {
    # LANE-NO-BACKGROUND-END-TURN-1 round 3 (hub ruling): this PR does not ADD any
    # ANTHROPIC_/OPENAI_/CLAUDE_CODE_ assignment; the pre-existing CLAUDE_CODE_EFFORT_LEVEL
    # assignment (from 8ad69168, 2026-09-07, previously reviewed) is tracked under
    # NA3-CHILD-ENV-SCOPE-1 -- whether NA-3's prefix rule covers a launcher setting a child
    # process's environment in code is a governance interpretation filed separately there,
    # not decided by this PR. Do not remove or change this assignment to "fix" NA-3 here.
    $psi.Environment['CLAUDE_CODE_EFFORT_LEVEL'] = $cfg.effort
}
# KEY-VERDICT-OVERWRITTEN-BY-ROTATION-CHECKPOINT-1: mark the claude child as a bounded fleet lane.
# The user-level Stop hook usage-guard.py blocks the first stop of a session at plan level prep/hold so
# an interactive session writes a rotation checkpoint; in a headless `-p` lane that extra turn becomes
# the whole `result` of --output-format json, so <lane>-NNN.last.txt held the checkpoint and the verdict
# was lost. The hook skips its Stop block when this variable is set. Not an ANTHROPIC_/OPENAI_/CLAUDE_CODE_
# name (NA-3). The contained host inherits it from $psi and starts the provider without an override.
if ($cfg.engine -eq 'claude') {
    $psi.Environment['MLV_FLEET_LANE'] = '1'
}
# LANE-CHILD-LOADER-DIALOG-CODEX-SANDBOX-1: codex lanes only; the claude lane's environment is unchanged. See Add-CodexLaneRuntimePath.
if ($cfg.engine -eq 'codex') {
    # Fail open with a warning, like the error-mode block: a PATH nicety must never be the reason a review lane does not start.
    try {
        $codexRuntimePathAdded = @(Add-CodexLaneRuntimePath -Psi $psi)
        if ($codexRuntimePathAdded.Count -gt 0) { Write-Host ("[codex-runtime-path] appended to the lane PATH: {0}" -f ($codexRuntimePathAdded -join ';')) }
    }
    catch { Write-Warning "CODEX_RUNTIME_PATH_NOT_SET: $($_.Exception.Message) -- a MinGW-built exe the model runs may raise a loader dialog on the desktop" }
}
# LANE-NO-BACKGROUND-END-TURN-1 round 2 (hub ruling): a CLAUDE_CODE_DISABLE_BACKGROUND_TASKS
# child-environment flag was here through round 1. docs/never-authorized.json NA-3 prohibits
# assigning ANY CLAUDE_CODE_* variable, and widening that rule is an authority change the hub
# will not make -- so the flag is removed entirely, not narrowed (this PR adds no new
# ANTHROPIC_/OPENAI_/CLAUDE_CODE_ assignment of its own; see the NA3-CHILD-ENV-SCOPE-1 note
# above for the one pre-existing assignment that remains). Containment of background work now
# rests on the --disallowedTools deny list above, the dirty-no-commit receipt check below
# (scoped to lane-introduced tracked-file changes only), and the brief-level prohibition on
# background work; see docs/lane-containment.md.
# Per-run lane scratch under an MLV-owned root instead of the shared %TEMP%.
$scratchDir = $null
$scratchBase = if ($PSBoundParameters.ContainsKey('ScratchRoot')) { $ScratchRoot } else { Join-Path $WorkDir '.claude-state\ls' }
if ($scratchBase) {
    $scratchLeaf = '{0}-{1}' -f (Split-Path $RunDir -Leaf), (Split-Path $base -Leaf)
    if (-not $PSBoundParameters.ContainsKey('ScratchRoot')) {
        # Short fixed-width leaf: TEMP is the prefix of every path a lane's pytest tmp_path repo creates, and git
        # fails past MAX_PATH. 8 hex of sha256(run dir + lane slot) is unique per run and lane, 8 chars at any card length.
        $sha = [System.Security.Cryptography.SHA256]::Create()
        try { $scratchLeaf = ([BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($scratchLeaf.ToLowerInvariant()))) -replace '-', '').Substring(0, 8).ToLowerInvariant() } finally { $sha.Dispose() }
    }
    $scratchDir = Join-Path $scratchBase $scratchLeaf
    New-Item -ItemType Directory -Force -Path $scratchDir | Out-Null
    foreach ($v in 'TEMP', 'TMP', 'TMPDIR') { $psi.Environment[$v] = $scratchDir }
    # T-03: the default scratch root is inside the lane's git worktree, so git repo discovery from a pytest tmp_path or
    # tempfile dir would climb into the worktree. A ceiling at the scratch root stops it there and leaves git run from
    # the worktree itself alone. An inherited ceiling is kept: the scratch root is appended with ';'.
    $ceiling = if ($psi.Environment.ContainsKey('GIT_CEILING_DIRECTORIES')) { [string]$psi.Environment['GIT_CEILING_DIRECTORIES'] } else { '' }
    $psi.Environment['GIT_CEILING_DIRECTORIES'] = if ($ceiling.Trim(';')) { '{0};{1}' -f $ceiling.TrimEnd(';'), $scratchBase } else { $scratchBase }
}
$psi.Environment['MLV_LANE_RUN_DIR'] = $RunDir
$psi.Environment['MLV_LANE_SCRATCH_MANIFEST'] = (Join-Path $RunDir 'scratch-paths.txt')
$psi.RedirectStandardInput  = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError  = $true
$psi.StandardOutputEncoding = [System.Text.UTF8Encoding]::new($false)
$psi.StandardErrorEncoding  = [System.Text.UTF8Encoding]::new($false)

if (($cfg.engine -eq 'agy' -and (Get-AgyRemainingMs $deadlineQpc) -le 0) -or $sw.Elapsed.TotalMilliseconds -ge ($TimeoutSec * 1000.0)) {
    throw [TimeoutException]::new('launch-budget-exhausted')
}

# r13 fix iteration 1 (adversary A1 on 993583ac): what this invocation reads back from a sidecar must have been written by this invocation. A file left in the slot
# by an earlier attempt read as a start failure of a clean child, an output-drain timeout, or the child's answer. Removed before any process can write one; a file
# that cannot be removed fails the launch.
$hostDrainPath = "$base.host-drain.json"
foreach ($sidecar in @($hostDrainPath, "$base.codex-host-failure.txt", "$base.agy-host-failure.txt", $lastPath)) {
    if ($sidecar -and (Test-Path -LiteralPath $sidecar)) { Remove-Item -LiteralPath $sidecar -Force -ErrorAction Stop }
}

if ($cfg.engine -eq 'claude') {
    # This trusted host is inert until it reads frame one. It is assigned to the job
    # before frame one is sent, so the provider and every descendant inherit the job. A Codex lane with images uses the same order below; one without has no job.
    $hostSource = @'
$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest
[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false)
$line=[Console]::In.ReadLine(); if([string]::IsNullOrWhiteSpace($line)){throw 'launch-frame-missing'}
$launch=$line|ConvertFrom-Json; if([string]$launch.schema -ne 'mlv-lane-launch/v1'){throw 'launch-frame-schema'}
$p=[Diagnostics.ProcessStartInfo]::new(); $p.FileName=[string]$launch.exe
foreach($a in @($launch.argv)){[void]$p.ArgumentList.Add([string]$a)}
$p.WorkingDirectory=[string]$launch.cwd; $p.UseShellExecute=$false
$p.CreateNoWindow=$true
$p.RedirectStandardInput=$true; $p.RedirectStandardOutput=$true; $p.RedirectStandardError=$true
$p.StandardOutputEncoding=[Text.UTF8Encoding]::new($false); $p.StandardErrorEncoding=[Text.UTF8Encoding]::new($false)
$child=[Diagnostics.Process]::Start($p);
Add-Type -TypeDefinition 'using System; using System.IO; using System.Threading; using System.Threading.Tasks; public sealed class MlvHostCapStream : MemoryStream { private readonly int _m; public MlvHostCapStream(int m){_m=m;} public override void Write(byte[] b,int o,int c){if(c<=0)return;int r=_m-(int)Math.Min((long)_m,Length);if(r<=0)return;base.Write(b,o,Math.Min(c,r));} public override void WriteByte(byte v){if(Length<_m)base.WriteByte(v);} public override Task WriteAsync(byte[] b,int o,int c,CancellationToken t){Write(b,o,c);return Task.CompletedTask;} public override ValueTask WriteAsync(ReadOnlyMemory<byte> b,CancellationToken t=default){if(b.Length>0){int r=_m-(int)Math.Min((long)_m,Length);if(r>0)base.Write(b.Slice(0,Math.Min(b.Length,r)).Span);}return default;} }'
$ob=[MlvHostCapStream]::new(16777217); $eb=[MlvHostCapStream]::new(16777217); $os=$child.StandardOutput.BaseStream; $es=$child.StandardError.BaseStream
$ot=$os.CopyToAsync($ob); $et=$es.CopyToAsync($eb)
$control=[ordered]@{schema='mlv-lane-child/v1';pid=$child.Id;createdUtc=$child.StartTime.ToUniversalTime().ToString('o')}|ConvertTo-Json -Compress
$tmp=[string]$launch.controlPath+'.'+[guid]::NewGuid().ToString('N')+'.tmp'
[IO.File]::WriteAllText($tmp,$control,[Text.UTF8Encoding]::new($false)); [IO.File]::Move($tmp,[string]$launch.controlPath)
$line=[Console]::In.ReadLine(); if([string]::IsNullOrWhiteSpace($line)){throw 'prompt-frame-missing'}
$frame=$line|ConvertFrom-Json; if([string]$frame.schema -ne 'mlv-lane-prompt/v1'){throw 'prompt-frame-schema'}
$prompt=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String([string]$frame.promptBase64))
$child.StandardInput.Write($prompt); $child.StandardInput.Close(); $child.WaitForExit()
$both=[Threading.Tasks.Task[]]@($ot,$et); try{[void][Threading.Tasks.Task]::WaitAll($both,[int]$launch.drainGraceMs)}catch{}
if(-not($ot.IsCompleted -and $et.IsCompleted)){
  $drain=[ordered]@{schema='mlv-lane-drain/v1';stdoutOpen=(-not $ot.IsCompleted);stderrOpen=(-not $et.IsCompleted);graceMs=[int]$launch.drainGraceMs}|ConvertTo-Json -Compress
  $tmp=[string]$launch.drainPath+'.'+[guid]::NewGuid().ToString('N')+'.tmp'
  [IO.File]::WriteAllText($tmp,$drain,[Text.UTF8Encoding]::new($false)); [IO.File]::Move($tmp,[string]$launch.drainPath)
  foreach($s in @($os,$es)){try{$s.Dispose()}catch{}}
  try{[void][Threading.Tasks.Task]::WaitAll($both,2000)}catch{}
}
$enc=[Text.UTF8Encoding]::new($false)
[Console]::Out.Write($enc.GetString($ob.ToArray())); [Console]::Error.Write($enc.GetString($eb.ToArray())); exit $child.ExitCode
'@
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($hostSource))
    $psi.FileName = (Get-Command pwsh.exe -ErrorAction Stop).Source
    foreach ($a in @('-NoLogo','-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-EncodedCommand',$encoded)) {
        [void]$psi.ArgumentList.Add($a)
    }
    $jobHandle = [MlvLaneJob]::CreateKillOnClose()
    $proc = [Diagnostics.Process]::Start($psi)
    $hostStarted = $true
    # Record the pid the instant Start returns, before anything that can throw:
    # once Start succeeds a host EXISTS, and a receipt that omits its pid is
    # indistinguishable from "no host was started" (PR #105 round 2 blocker).
    # $hostPid is a bare property read on a live Process -- it cannot throw,
    # unlike $containedHost's own ordered-map build below (PR #105 round 4
    # blocker), so it survives even when that build itself throws (PR #105
    # round 5): the post-start-unrecorded fallback reports $hostPid instead of
    # null, so a host that exists is never reported as if it did not.
    # createdUtc is read defensively in its own try -- a StartTime failure must
    # not erase the pid we already have.
    $hostPid = $proc.Id
    $containedHost = [ordered]@{ pid=$hostPid; createdUtc=$null }
    try { $containedHost.createdUtc = $proc.StartTime.ToUniversalTime().ToString('o') } catch { }
    [MlvLaneJob]::AssignOrThrow($jobHandle, $proc.Handle)
    $jobAssigned = $true
} elseif ($cfg.engine -eq 'agy') {
    $agyHost = [pscustomobject]@{ Program = $launchFile; Args = @($launchArgv); FailurePath = "$base.agy-host-failure.txt" }
    $psi.FileName = (Get-Command pwsh.exe -ErrorAction Stop).Source
    $psi.ArgumentList.Clear()
    foreach ($a in @('-NoLogo','-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-EncodedCommand',[Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($agyHostSource)))) {
        [void]$psi.ArgumentList.Add($a)
    }
    $jobHandle = [MlvLaneJob]::CreateKillOnClose()
    if ((Get-AgyRemainingMs $deadlineQpc) -le 0) { throw [TimeoutException]::new('launch-budget-exhausted') }
    $proc = [System.Diagnostics.Process]::Start($psi)
    [MlvLaneJob]::AssignOrThrow($jobHandle, $proc.Handle)
    $jobAssigned = $true
    if ((Get-AgyRemainingMs $deadlineQpc) -le 0) { throw [TimeoutException]::new('launch-budget-exhausted') }
} else {
    # r11 (sol r10 B2): the shim bytes Resolve-CodexShimLaunch read must still be the bytes on disk now; a change is refused, typed.
    Set-CodexLaunchStartInfo -Psi $psi -Launch $codexLaunch -Argv $argv -ImageCount @($ImageAttachments).Count
    if ($sw.Elapsed.TotalMilliseconds -ge ($TimeoutSec * 1000.0)) { throw [TimeoutException]::new('launch-budget-exhausted') }
    # r13 (Dot B2 on 01fa433d): a lane holding image snapshots needs every reader in a job, and Process.Start has no suspended start, so a job assigned
    # after it could miss a descendant. As on the Claude path, an inert host is assigned first and only then told what to run. The child inherits the
    # host's stdout and stderr, so the lane's pipes stream exactly as they do on the direct path. Frame: '.'-joined base64 (UTF-16 text, no JSON date
    # coercion, no console code page): failure path, stdin bytes, cwd, program, then each argument.
    if ($ImageHolds.Count -gt 0) {
        $codexImageHost = [pscustomobject]@{ Program = [string]$psi.FileName; Args = @($psi.ArgumentList); FailurePath = "$base.codex-host-failure.txt" }
        $psi.FileName = (Get-Command pwsh.exe -ErrorAction Stop).Source
        $psi.ArgumentList.Clear()
        foreach ($a in @('-NoLogo','-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-EncodedCommand',[Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($codexHostSource)))) {
            [void]$psi.ArgumentList.Add($a)
        }
        $jobHandle = [MlvLaneJob]::CreateKillOnClose()
    }
    $proc = [Diagnostics.Process]::Start($psi)
}
if ($null -ne $codexImageHost) {
    [MlvLaneJob]::AssignOrThrow($jobHandle, $proc.Handle)
    $jobAssigned = $true
}

# Start the async reads BEFORE waiting: a child that fills a redirected pipe
# buffer blocks forever if nobody is draining it, and the timeout below would
# then measure a deadlock we caused rather than a slow lane.
#
# LANE-RUNNER-IDLE-AFTER-CHILD-EXIT-1: the streams are copied into MemoryStreams (CopyToAsync), not read with ReadToEndAsync, so
# what arrived is recoverable if a descendant that inherited a pipe keeps it open after the child exits; harvest waits a bounded
# $OUTPUT_DRAIN_GRACE_MS for EOF (Complete-BoundedOutputDrain) instead of an unbounded `.Result`.
$outStream = $proc.StandardOutput.BaseStream
$errStream = $proc.StandardError.BaseStream
$outBuf = [MlvBoundedMemoryStream]::new(16777216)
$errBuf = [MlvBoundedMemoryStream]::new(16777216)
$outTask = $outStream.CopyToAsync($outBuf)
$errTask = $errStream.CopyToAsync($errBuf)

# The prompt reaches claude this way; codex gets an empty stdin that is CLOSED,
# which is what stops it waiting on "Reading additional input from stdin...".
if ($cfg.engine -eq 'claude') {
    $controlPath = "$base.child.json"
    if (Test-Path -LiteralPath $controlPath) { throw "control-path-exists: $controlPath" }
    Assert-ArgvHasNoNul -Argv $argv
    $launchFrame = [ordered]@{ schema='mlv-lane-launch/v1'; exe=$exe; argv=$argv; cwd=$WorkDir; controlPath=$controlPath; drainPath=$hostDrainPath; drainGraceMs=$OUTPUT_DRAIN_GRACE_MS } | ConvertTo-Json -Compress -Depth 5
    $awaitingChild = $true
    $proc.StandardInput.WriteLine($launchFrame); $proc.StandardInput.Flush()
    $controlDeadlineMs = [math]::Min($sw.Elapsed.TotalMilliseconds + $CONTAINED_CHILD_START_WINDOW_MS, $TimeoutSec * 1000.0)
    while (-not (Test-Path -LiteralPath $controlPath)) {
        if ($proc.HasExited) { throw "contained-host-exited-before-child: $($proc.ExitCode)" }
        if ($sw.Elapsed.TotalMilliseconds -ge $controlDeadlineMs) { throw [TimeoutException]::new('contained-child-start-timeout') }
        Start-Sleep -Milliseconds 25
    }
    $awaitingChild = $false
    # ConvertFrom-Json can turn ISO strings into DateTime values on newer pwsh;
    # casting back to string then loses precision and uses the current culture.
    # Keep the exact UTC creation identity emitted by the contained host.
    $controlJson = [System.Text.Json.JsonDocument]::Parse([IO.File]::ReadAllText($controlPath))
    try {
        $childIdentity = [pscustomobject]@{
            schema = $controlJson.RootElement.GetProperty('schema').GetString()
            pid = $controlJson.RootElement.GetProperty('pid').GetInt32()
            createdUtc = $controlJson.RootElement.GetProperty('createdUtc').GetString()
        }
    } finally { $controlJson.Dispose() }
    if ([string]$childIdentity.schema -ne 'mlv-lane-child/v1') { throw 'contained-child-schema' }
    $containment = [ordered]@{
        kind='windows-job-kill-on-close'; jobAssigned=$jobAssigned
        runnerPid=$PID; runnerCreatedUtc=(Get-Process -Id $PID).StartTime.ToUniversalTime().ToString('o')
        ownerPid=$containedHost.pid; ownerCreatedUtc=$containedHost.createdUtc
        childPid=[int]$childIdentity.pid; childCreatedUtc=[string]$childIdentity.createdUtc
        deadlineUtc=$deadlineUtc.ToString('o'); promptDelivered=$false; assignmentErrorCode=$null
    }
    $runningReceipt = [ordered]@{
        schema='mlv-app/fleet-lane-receipt/v1'; state='running'; complete=$false
        lane=$Lane; card=$Card; startedUtc=$startedUtc.ToString('o'); timeoutSec=$TimeoutSec
        promptSha256=(Get-Sha256 $Prompt); promptBytes=[Text.Encoding]::UTF8.GetByteCount($Prompt)
        containment=$containment
    }
    Write-Utf8NoBomAtomic $rcptPath ($runningReceipt | ConvertTo-Json -Depth 6)
    if ($sw.Elapsed.TotalMilliseconds -ge ($TimeoutSec * 1000.0)) { throw [TimeoutException]::new('contained-prompt-deadline-exhausted') }
    $promptFrame = [ordered]@{schema='mlv-lane-prompt/v1';promptBase64=[Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($stdinContent))}|ConvertTo-Json -Compress
    $proc.StandardInput.WriteLine($promptFrame); $proc.StandardInput.Flush()
    $promptDelivered = $true; $containment.promptDelivered = $true
    Write-Utf8NoBomAtomic $rcptPath ($runningReceipt | ConvertTo-Json -Depth 6)
    $proc.StandardInput.Close()
} elseif ($null -ne $codexImageHost) {
    # The same bytes the direct path's StandardInput.Write would send, written by the host once the child exists.
    $hostText = { param([string]$s) [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($s)) }
    $hostFrame = @((& $hostText $codexImageHost.FailurePath), [Convert]::ToBase64String($proc.StandardInput.Encoding.GetBytes($stdinContent)), (& $hostText $WorkDir), (& $hostText $codexImageHost.Program))
    $hostFrame += @($codexImageHost.Args | ForEach-Object { & $hostText $_ })
    $proc.StandardInput.WriteLine($hostFrame -join '.')
    $proc.StandardInput.Close()
} elseif ($cfg.engine -eq 'agy') {
    $agyHostNonce = [guid]::NewGuid().ToString('N')
    $agyHost | Add-Member -NotePropertyName Nonce -NotePropertyValue $agyHostNonce -Force
    $hostText = { param([string]$s) [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($s)) }
    $hostFrame = @((& $hostText $agyHost.FailurePath), [Convert]::ToBase64String($proc.StandardInput.Encoding.GetBytes($stdinContent)), (& $hostText $WorkDir), (& $hostText $agyHost.Program), (& $hostText ([string]$deadlineQpc)), (& $hostText $agyHostNonce))
    $hostFrame += @($agyHost.Args | ForEach-Object { & $hostText $_ })
    $frameLine = $hostFrame -join '.'
    $writeRemMs = [math]::Floor((Get-AgyRemainingMs $deadlineQpc))
    if ($writeRemMs -le 0) {
        throw [TimeoutException]::new("agy stdin write budget exhausted before send (${TimeoutSec}s deadline)")
    }
    $writeTask = $proc.StandardInput.WriteLineAsync($frameLine)
    # PR1145 r38 (sol r37 #2): re-sample remaining time after WriteLineAsync returns before blocking on Wait.
    $writeWaitMs = [math]::Floor((Get-AgyRemainingMs $deadlineQpc))
    if ($writeWaitMs -le 0) {
        throw [TimeoutException]::new("agy stdin write budget exhausted (${TimeoutSec}s deadline)")
    }
    if (-not $writeTask.Wait([int][math]::Min(2147483647.0, $writeWaitMs))) {
        throw [TimeoutException]::new("agy stdin write exceeded ${TimeoutSec}s deadline")
    }
    $proc.StandardInput.Close()
} else {
    $proc.StandardInput.Write($stdinContent)
    $proc.StandardInput.Close()
}

$timedOut = $false
$remainingMs = if ($cfg.engine -eq 'agy') { [math]::Max(0.0, [math]::Floor((Get-AgyRemainingMs $deadlineQpc))) } else { [math]::Max(0.0, [math]::Floor(($TimeoutSec * 1000.0) - $sw.Elapsed.TotalMilliseconds)) }
if ($remainingMs -eq 0 -or -not $proc.WaitForExit([int][math]::Min(2147483647.0, $remainingMs))) {
    $timedOut = $true
    # Closing the job is the authoritative descendant cleanup for a Claude-engine lane (a Codex lane with no image has
    # no job, so $jobHandle is zero and only the Kill($true) tree kill below applies). Do it before
    # harvesting pipes, which descendants could otherwise keep open indefinitely.
    # r13 (Dot B2): a codex lane with images keeps its job open: Stop-CodexImageReaderTree below kills the tree and must still be able to ask whether it is empty.
    if ($null -eq $codexImageHost) {
        if ($cfg.engine -eq 'agy') {
            $codexDirectChildStop = Stop-AgyJobTree -Job $jobHandle -DeadlineQpc $deadlineQpc
            if ($jobHandle -ne [IntPtr]::Zero) {
                [void][MlvLaneJob]::CloseHandle($jobHandle)
                $jobHandle = [IntPtr]::Zero
            }
        } else {
            if ($jobHandle -ne [IntPtr]::Zero) {
                [void][MlvLaneJob]::CloseHandle($jobHandle)
                $jobHandle = [IntPtr]::Zero
            }
            try { $proc.Kill($true) } catch { }
            try { [void]$proc.WaitForExit(15000) } catch { }
        }
    }
}
if ($cfg.engine -eq 'agy' -and -not $timedOut) {
    if ((Get-AgyRemainingMs $deadlineQpc) -le 0) {
        $timedOut = $true
    }
    if ($jobHandle -ne [IntPtr]::Zero) {
        $codexDirectChildStop = Stop-AgyJobTree -Job $jobHandle -DeadlineQpc $deadlineQpc -OnlyIfActive:(-not $timedOut)
        [void][MlvLaneJob]::CloseHandle($jobHandle)
        $jobHandle = [IntPtr]::Zero
    }
    if (-not $timedOut -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {
        $timedOut = $true
    }
}
# r13 (Dot B2 on 01fa433d): the tree before anything else: a clean exit of the direct process says nothing about a descendant it left running. r13 fix iteration 2
# (adversary A2 on afdc228b): before the stopwatch stops, so this wait is charged to the budget the verification below is given what is left of.
if ($ImageHolds.Count -gt 0) { $imageHoldRelease = Stop-CodexImageReaderTree -Job $jobHandle }
$sw.Stop()
$exitCode = if ($timedOut) { -1 } else { $proc.ExitCode }

# r4 B2: the codex child has exited (or been killed), so the snapshots it could read have been held read-only since the copy. Re-read each
# through its held handle and compare with the digest the receipt carries; a mismatch is a typed failure, never a silent pass.
if ($ImageHolds.Count -gt 0) {
    # r5: three distinct outcomes, never conflated. `mutated` = both digests were computed and differ. `unverifiable` = the re-read failed or ran
    # past its bound (the reason, IOException message included, is kept). `pathchanged` = the held object is no longer at the path codex was
    # given, or that path gained a reparse-point ancestor: what codex opened may not be what was hashed.
    $imageMutated = @(); $imageUnverifiable = @(); $imagePathChanged = @()
    $verifyLimitMs = [math]::Max([double]$IMAGE_VERIFY_FLOOR_MS, ($TimeoutSec * 1000.0) - $sw.Elapsed.TotalMilliseconds)
    $verifyClock = [System.Diagnostics.Stopwatch]::StartNew()
    for ($hi = 0; $hi -lt $ImageHolds.Count; $hi++) {
        $verified = $false; $verifyReason = $null
        # r13 (Dot B2): a reader may still be alive, so a digest taken now would prove nothing about what it reads next.
        if ($imageHoldRelease -ne 'released') { continue }
        try {
            $nowPath = [MlvImageSnap]::FinalPath($ImageHolds[$hi].SafeFileHandle)
            $nowReparse = Get-ImageReparseAncestor -Path $nowPath
            if (-not [string]::Equals($nowPath, [string]$ImageAttachments[$hi].path, [System.StringComparison]::OrdinalIgnoreCase)) {
                $imagePathChanged += $ImageAttachments[$hi].path
                $verifyReason = "image-snapshot-path-changed: the held snapshot is now at '$nowPath', not the path codex was given"
            } elseif ($null -ne $nowReparse) {
                $imagePathChanged += $ImageAttachments[$hi].path
                $verifyReason = "image-path-reparse-ancestor: '$nowReparse' became a reparse point in the snapshot path's ancestry"
            } else {
                $again = Get-ImageHoldDigest -Hold $ImageHolds[$hi] -Clock $verifyClock -LimitMs $verifyLimitMs
                $verified = ($again.sha256 -eq $ImageAttachments[$hi].sha256 -and $again.bytes -eq $ImageAttachments[$hi].bytes)
                if (-not $verified) { $imageMutated += $ImageAttachments[$hi].path; $verifyReason = "image-snapshot-mutated: re-read $($again.sha256)/$($again.bytes) bytes, receipt $($ImageAttachments[$hi].sha256)/$($ImageAttachments[$hi].bytes) bytes" }
            }
        } catch {
            $verified = $false
            $vb = $_.Exception.GetBaseException()
            $verifyReason = if ($vb -is [System.TimeoutException]) { "timeout: $($vb.Message)" } else { "$($vb.GetType().Name): $($vb.Message)" }
            $imageUnverifiable += $ImageAttachments[$hi].path
        }
        $ImageAttachments[$hi].consumedVerified = $verified
        if ($null -ne $verifyReason) { $ImageAttachments[$hi]['consumedVerifyReason'] = $verifyReason }
    }
    Complete-CodexImageHolds -Outcome $imageHoldRelease
    $imageProblems = @()
    if ($imageMutated.Count -gt 0) { $imageProblems += "image-snapshot-mutated: the image snapshot(s) differ from the receipt's sha256/bytes after the child exited: $($imageMutated -join '; ')" }
    if ($imageUnverifiable.Count -gt 0) { $imageProblems += "image-snapshot-unverifiable: the image snapshot(s) could not be re-read after the child exited, so consumedVerified is false (see imagePaths[].consumedVerifyReason): $($imageUnverifiable -join '; ')" }
    if ($imagePathChanged.Count -gt 0) { $imageProblems += "image-snapshot-path-changed: the image snapshot(s) are no longer at the path codex was given (or it gained a reparse-point ancestor): $($imagePathChanged -join '; ')" }
    if ($imageProblems.Count -gt 0) {
        $failure = $imageProblems -join ' | '
        if ($exitCode -eq 0) { $exitCode = 1 }
    }
}

# ---------------------------------------------------------------- harvest
# Bounded: the direct child is gone (or was killed) by here, so only a descendant that inherited a pipe can still hold EOF back.
# Never report the lane finished before its child exited (the wait above), and never drop the child's exit code ($exitCode is already read).
$drainDeadlineQpc = if ($cfg.engine -eq 'agy') { $deadlineQpc } else { 0L }
$drain = Complete-BoundedOutputDrain -OutTask $outTask -ErrTask $errTask -OutBuf $outBuf -ErrBuf $errBuf `
    -OutStream $outStream -ErrStream $errStream -GraceMs $OUTPUT_DRAIN_GRACE_MS -DeadlineQpc $drainDeadlineQpc -UseDeadline:($cfg.engine -eq 'agy')
$stdout = [string]$drain.stdout
$stderrText = [string]$drain.stderr
$stdoutTruncated = [bool]$drain.stdoutTruncated
$stderrTruncated = [bool]$drain.stderrTruncated
$captureFault = [bool]$drain.captureFault
if ($cfg.engine -eq 'agy' -and -not $timedOut -and ($drain.timedOut -or (Get-AgyRemainingMs $deadlineQpc) -le 0)) {
    $timedOut = $true
    $exitCode = -1
}
# r13: what the codex image host could not do (typed, like the same throw on the direct path). A start failure means no child ever ran. The host exits 127
# after writing this file, and only that exit makes the file evidence.
if ($null -ne $codexImageHost -and $exitCode -eq 127 -and (Test-Path -LiteralPath $codexImageHost.FailurePath)) {
    $hostFailure = try { [System.IO.File]::ReadAllText($codexImageHost.FailurePath) } catch { "codex-host-failure-unreadable: $($_.Exception.Message)" }
    $failure = if ($failure) { "$hostFailure | $failure" } else { $hostFailure }
    if ($hostFailure -like 'codex-start-failed:*') { $exitCode = -999 }
}
if ($null -ne $agyHost -and $exitCode -eq 127) {
    $hostFailure = $null
    $hostMarkerNote = $null
    $agyNonceProp = $agyHost.PSObject.Properties['Nonce']
    $agyNonce = if ($null -ne $agyNonceProp -and -not [string]::IsNullOrWhiteSpace([string]$agyNonceProp.Value)) { [string]$agyNonceProp.Value } else { $null }
    $agyHostPattern = if ($null -ne $agyNonce) { "\[mlv-agy-host:$([regex]::Escape($agyNonce))\] (agy-(?:timeout-before-start|start-failed|stdin-write-failed):[^\r\n]+)" } else { $null }
    $hasHostMarker = $false
    try {
        $hasHostMarker = (Test-Path -LiteralPath $agyHost.FailurePath)
    } catch {
        $hostMarkerNote = "agy-host-failure-unreadable: $($_.Exception.Message)"
    }
    if ($hasHostMarker) {
        $rawMarker = $null
        try {
            $rawMarker = [System.IO.File]::ReadAllText($agyHost.FailurePath).Trim()
        } catch {
            $hostMarkerNote = "agy-host-failure-unreadable: $($_.Exception.Message)"
        }
        if ($null -eq $hostMarkerNote) {
            if ([string]::IsNullOrWhiteSpace($rawMarker)) {
                $hostMarkerNote = 'agy-host-failure-invalid: empty marker after host exit 127'
            } elseif ($null -ne $agyHostPattern -and $rawMarker -match ("\A" + $agyHostPattern + "\z")) {
                $hostFailure = $Matches[1]
            } else {
                $hostMarkerNote = 'agy-host-failure-unbound: marker missing current-run nonce or host kind'
            }
        }
    }
    if ($null -eq $hostFailure -and $null -ne $agyHostPattern -and $stderrText -match ("(?m)^" + $agyHostPattern)) {
        $hostFailure = $Matches[1]
    }
    if ($null -ne $hostFailure) {
        if ($hostFailure -like 'agy-timeout-before-start:*') {
            $timedOut = $true
            $exitCode = -1
            $agyNoChildTimeout = $true
        } else {
            $failure = if ($failure) { "$hostFailure | $failure" } else { $hostFailure }
            if ($hostFailure -like 'agy-start-failed:*') { $exitCode = -999 }
        }
    }
    if ($null -ne $hostMarkerNote) {
        $failure = if ($failure) { "$failure | $hostMarkerNote" } else { $hostMarkerNote }
    }
}
# The contained host runs the same bounded drain on the CHILD's pipes and leaves this marker when it had to give up on them.
$hostDrain = $null
if ($cfg.engine -eq 'claude' -and (Test-Path -LiteralPath $hostDrainPath)) {
    $hostDrain = try { [System.IO.File]::ReadAllText($hostDrainPath) | ConvertFrom-Json } catch { [pscustomobject]@{ unreadable = $true } }
}
$outputDrainTimedOut = [bool]($drain.timedOut -or $null -ne $hostDrain)
$outputDrain = [ordered]@{
    graceMs = $OUTPUT_DRAIN_GRACE_MS
    runnerStdoutOpen = [bool]$drain.stdoutOpen; runnerStderrOpen = [bool]$drain.stderrOpen
    hostReportedTimeout = ($null -ne $hostDrain)
}
Write-Utf8NoBom $outPath $stdout
Write-Utf8NoBom $errPath $stderrText
# Classify BEFORE parsing the answer: a refused run has no answer, and the 2026-09-07 sol
# receipt proved that exitCode alone cannot tell "refused in 7 s" from "reviewed and objected".
# Structurally, never by scanning the transcript (sol PR #80 R1+R2, both BLOCKER): the
# transcript legitimately CONTAINS the refusal vocabulary even when the run answered.
# K4 r2 (sol r1 B2): a codex lane's answer is the -o last-message file, else stdout. Refusal detection judges
# that SAME answer the completion evidence uses, so a recovered-error line on stderr cannot turn a real
# file-only answer into a provider refusal. The answer is selected once, here, and never reassigned.
# K4-ANSWER-BEGIN
if ($cfg.engine -eq 'codex') {
    $lastMessage = if (Test-Path -LiteralPath $lastPath) { Get-Content -LiteralPath $lastPath -Raw } else { '' }
    $codexAnswerEvidence = Get-CodexLaneAnswer -LastMessage $lastMessage -Stdout $stdout
}
$agyParsed = $null
$agyRefusalAnswer = ''
if ($cfg.engine -eq 'agy' -and -not $timedOut -and -not $stdoutTruncated) {
    $remParseMs = [int][math]::Min(2147483647.0, [math]::Floor((Get-AgyRemainingMs $deadlineQpc)))
    if ($remParseMs -le 0) {
        $timedOut = $true; $exitCode = -1
    } else {
        $agyParsed = [MlvAgyParser]::ParseStdoutBytesBounded($drain.stdoutBytes, $deadlineQpc)
        if ($agyParsed.TimedOut -or (Get-AgyRemainingMs $deadlineQpc) -le 0) {
            $timedOut = $true; $exitCode = -1
        } else {
            $agyPreReasonNorm = Get-LaneBlankTrimmed -Text $agyParsed.Reason
            # PR1145 r39 (sol r38 #1): re-check deadline after reason normalization before refusal classification.
            if ((Get-AgyRemainingMs $deadlineQpc) -le 0) {
                $timedOut = $true; $exitCode = -1
            } else {
                $agyPreCleanResult = ($exitCode -eq 0 -and -not $agyParsed.DuplicateKey -and -not $agyParsed.MalformedJson -and $agyParsed.OrderValid -and $agyParsed.InitSeen -and $agyParsed.ResultSeen -and
                                      $null -ne $agyParsed.InitModel -and [string]::Equals($agyParsed.InitModel, $SelectedModel, [System.StringComparison]::Ordinal) -and
                                      [string]::Equals($agyParsed.Status, 'SUCCESS', [System.StringComparison]::Ordinal) -and
                                      -not $agyParsed.ReasonInvalid -and
                                      -not ([string]::Equals($agyPreReasonNorm, 'timeout', [System.StringComparison]::OrdinalIgnoreCase) -or [string]::Equals($agyPreReasonNorm, 'error', [System.StringComparison]::OrdinalIgnoreCase)))
                if ($agyPreCleanResult) { $agyRefusalAnswer = [string]$agyParsed.Response }
            }
        }
    }
}
$refusalAnswer = if ($cfg.engine -eq 'codex') { $codexAnswerEvidence } elseif ($cfg.engine -eq 'agy') { $agyRefusalAnswer } else { $stdout }
if ($cfg.engine -eq 'agy' -and -not $timedOut -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {
    $timedOut = $true; $exitCode = -1
}
$providerRefusal = if ($cfg.engine -eq 'agy' -and $timedOut) { $null } else { Get-ProviderRefusal -Text $stderrText -Answer $refusalAnswer -Engine $cfg.engine -Prompt $Prompt }
if ($cfg.engine -eq 'agy' -and -not $timedOut -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {
    $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'
}
# K4-ANSWER-END

$final = ''
if ($cfg.engine -eq 'claude') {
    # --output-format json wraps the answer; fall back to raw stdout if the
    # process died before emitting well-formed JSON.
    try {
        $j = $stdout | ConvertFrom-Json
        if ($j.PSObject.Properties.Name -contains 'result') { $final = [string]$j.result }
        # SPEND IS A FIRST-CLASS RECEIPT FACT. Until 2026-09-03 the receipt recorded
        # exitCode (the truth about completion) and byte counts, but NOTHING about cost -
        # so "what did this board spend" was answerable only by grepping raw stdout of
        # every run dir by hand. That is how USD 74.62 accumulated unnoticed in 4 h.
        if ($j.PSObject.Properties.Name -contains 'total_cost_usd') {
            $costUsd = [double]$j.total_cost_usd
        }
        if ($j.PSObject.Properties.Name -contains 'num_turns') { $numTurns = [int]$j.num_turns }
        # LANE-MODEL-CURRENCY-1: `--model opus`/`fable`/`sonnet` is a FLOATING ALIAS -- what
        # actually ran is only knowable from the child's own JSON, never assumed from the
        # alias string. `modelUsage` is AGGREGATE usage: it can carry auxiliary/tool-call
        # entries (e.g. a haiku sub-call) alongside the lane's own model, and sol's pre-review
        # proved treating every key as equally authoritative lets an auxiliary model's id (or,
        # worse, a raw un-proven key) overwrite the lane's real identity. So only the entry
        # whose canonicalModel belongs to the REQUESTED ALIAS'S FAMILY (a canonicalModel of the
        # form `claude-<alias>-...`, e.g. `claude-sonnet-5` for alias 'sonnet') is ever recorded
        # as resolvedModel; every other entry is aggregated separately into auxiliaryModels,
        # never into resolvedModel. resolvedModel stays 'unknown' (never a raw modelUsage key,
        # never the requested alias copied over) when no entry of that family is present or the
        # matching entry has no canonicalModel -- a died-before-emitting-JSON run, or a run that
        # silently fell back to a different family entirely, must never claim a model it cannot
        # prove ran as the requested one.
        # Property-existence checks below use the `.PSObject.Properties[name]` INDEXER, never
        # `.PSObject.Properties.Name -contains name` -- under this file's own `Set-StrictMode
        # -Version Latest` (line 127), PowerShell's multi-value member enumeration over an
        # EMPTY PSMemberInfoCollection throws "The property 'Name' cannot be found on this
        # object" instead of returning an empty list. A modelUsage entry commonly IS an empty
        # JSON object (`{}`, no canonicalModel yet recorded), so that idiom would silently
        # abort this entire try block via the catch below, discarding costUsd/numTurns/result
        # along with the model identity -- a strictly worse failure than the one this fix
        # exists to close. The indexer form returns $null for a missing property on any
        # collection, empty or not, so it is safe unconditionally.
        $modelUsageProp = $j.PSObject.Properties['modelUsage']
        if ($null -ne $modelUsageProp -and $null -ne $modelUsageProp.Value) {
            $modelUsageProps = @($modelUsageProp.Value.PSObject.Properties)
            if ($modelUsageProps.Count -gt 0) {
                $modelUsageNames = @($modelUsageProps.Name)
                $familyPattern = '^claude-' + [regex]::Escape($RequestedModel) + '-'
                $familyCanonicals = @()
                $auxiliaryEntries = @()
                foreach ($name in $modelUsageNames) {
                    $entry = $modelUsageProp.Value.$name
                    $canonicalProp = if ($null -ne $entry) { $entry.PSObject.Properties['canonicalModel'] } else { $null }
                    $canonical = $null
                    if ($null -ne $canonicalProp -and $canonicalProp.Value) { $canonical = [string]$canonicalProp.Value }
                    if ($canonical -and ($canonical -match $familyPattern)) {
                        $familyCanonicals += $canonical
                    } elseif ($canonical) {
                        $auxiliaryEntries += $canonical
                    } else {
                        $auxiliaryEntries += $name
                    }
                }
                $familyCanonicals = @($familyCanonicals | Select-Object -Unique)
                if ($familyCanonicals.Count -gt 0) { $ResolvedModel = ($familyCanonicals -join ',') }
                $AuxiliaryModels = @($auxiliaryEntries | Select-Object -Unique)
            }
        }
        if ($j.PSObject.Properties.Name -contains 'usage' -and $null -ne $j.usage) {
            if ($j.usage.PSObject.Properties.Name -contains 'cache_creation_input_tokens') {
                $cacheCreateTokens = [int64]$j.usage.cache_creation_input_tokens
            }
            if ($j.usage.PSObject.Properties.Name -contains 'cache_read_input_tokens') {
                $cacheReadTokens = [int64]$j.usage.cache_read_input_tokens
            }
            if ($j.usage.PSObject.Properties.Name -contains 'output_tokens') {
                $outputTokens = [int64]$j.usage.output_tokens
            }
        }
    } catch { $final = '' }
    if (-not $final) { $final = $stdout }
    try {
        Write-Utf8NoBomAtomic $lastPath $final
    } catch {
        $lastPath = Clear-FailedLastPath $lastPath
        $final = ''
        $ResolvedModel = 'unknown'
        throw
    }
} elseif ($cfg.engine -eq 'agy') {
    $agyInitModel = if ($null -ne $agyParsed) { $agyParsed.InitModel } else { $null }
    $agyStatus = if ($null -ne $agyParsed) { [string]$agyParsed.Status } else { '' }
    $agyReason = if ($null -ne $agyParsed) { [string]$agyParsed.Reason } else { '' }
    $agyResponse = if ($null -ne $agyParsed) { [string]$agyParsed.Response } else { '' }
    $agyInitSeen = if ($null -ne $agyParsed) { [bool]$agyParsed.InitSeen } else { $false }
    $agyResultSeen = if ($null -ne $agyParsed) { [bool]$agyParsed.ResultSeen } else { $false }
    $agyOrderValid = if ($null -ne $agyParsed) { [bool]$agyParsed.OrderValid } else { $true }
    $agyDuplicateKey = if ($null -ne $agyParsed) { [bool]$agyParsed.DuplicateKey } else { $false }
    $agyReasonInvalid = if ($null -ne $agyParsed) { [bool]$agyParsed.ReasonInvalid } else { $false }
    $agyMalformedJson = if ($null -ne $agyParsed) { [bool]$agyParsed.MalformedJson } else { $false }
    if ($null -ne $agyParsed) {
        if ($null -ne $agyParsed.NumTurns) { $numTurns = [int]$agyParsed.NumTurns }
        if ($null -ne $agyParsed.CacheReadTokens) { $cacheReadTokens = [int64]$agyParsed.CacheReadTokens }
        if ($null -ne $agyParsed.OutputTokens) { $outputTokens = [int64]$agyParsed.OutputTokens }
    }
    if (-not $timedOut -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {
        $timedOut = $true; $exitCode = -1; $providerRefusal = $null
    }
    if ($timedOut) { $providerRefusal = $null }
    $agyModelMatches = ($agyOrderValid -and -not $agyDuplicateKey -and $null -ne $agyInitModel -and [string]::Equals($agyInitModel, $SelectedModel, [System.StringComparison]::Ordinal))
    # PR1145 r39 (sol r38 #1): re-check deadline between substance scan, reason normalization, and final answer write.
    $agyResponseBlank = $true
    $agyReasonNorm = ''
    if (-not $timedOut) {
        $agyResponseBlank = (-not (Test-LaneAnswerHasSubstance -Answer $agyResponse))
        if ((Get-AgyRemainingMs $deadlineQpc) -le 0) {
            $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'
        } else {
            $agyReasonNorm = Get-LaneBlankTrimmed -Text $agyReason
            if ((Get-AgyRemainingMs $deadlineQpc) -le 0) {
                $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'
            }
        }
    }
    $agyCleanSuccess = (-not $timedOut -and -not $stdoutTruncated -and -not $stderrTruncated -and -not $captureFault -and -not $agyMalformedJson -and $exitCode -eq 0 -and
                        [string]::Equals($agyStatus, 'SUCCESS', [System.StringComparison]::Ordinal) -and
                        -not $agyReasonInvalid -and
                        -not ([string]::Equals($agyReasonNorm, 'timeout', [System.StringComparison]::OrdinalIgnoreCase) -or [string]::Equals($agyReasonNorm, 'error', [System.StringComparison]::OrdinalIgnoreCase)) -and
                        $agyModelMatches -and
                        -not $agyResponseBlank)
    if ($agyCleanSuccess) {
        $final = $agyResponse
        $ResolvedModel = $agyInitModel
    } else {
        $final = if (-not $agyResponseBlank) { $agyResponse } elseif (-not [string]::IsNullOrWhiteSpace($stderrText)) { $stderrText } else { $stdout }
        $ResolvedModel = 'unknown'
        if ($exitCode -eq 0) { $exitCode = 3 }
        if (-not $failure -and -not $timedOut) {
            if ($stdoutTruncated -or $stderrTruncated) { $failure = 'agy-output-truncated'; $providerRefusal = $null }
            elseif ($captureFault) { $failure = 'agy-output-capture-fault'; $providerRefusal = $null }
            elseif ($agyDuplicateKey) { $failure = 'agy-duplicate-json-key'; $providerRefusal = $null }
            elseif ($null -eq $providerRefusal) {
                if (-not $agyOrderValid) { $failure = 'agy-event-order' }
                elseif (-not $agyModelMatches) { $failure = "agy-model-mismatch: requested=$SelectedModel resolved=$agyInitModel" }
                elseif ($agyReasonInvalid) { $failure = 'agy-malformed-reason' }
                elseif ([string]::Equals($agyReasonNorm, 'timeout', [System.StringComparison]::OrdinalIgnoreCase)) { $failure = 'agy-timeout' }
                elseif ([string]::Equals($agyReasonNorm, 'error', [System.StringComparison]::OrdinalIgnoreCase)) { $failure = 'agy-error' }
                elseif ($agyMalformedJson) { $failure = 'agy-malformed-json' }
                elseif (-not [string]::Equals($agyStatus, 'SUCCESS', [System.StringComparison]::Ordinal)) { $failure = "agy-status-$agyStatus" }
                elseif ($agyResponseBlank) { $failure = 'agy-empty-response' }
            }
        }
    }
    if (-not $timedOut -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {
        $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'
    }
    # PR1145 r40 (sol r39 #1): never start the final-answer write once timeout has been stamped.
    # PR1145 r41 (sol r40 #1) + r42 (luna r95 A1): atomic write + delete/null $lastPath on throw so receipt metadata never disagrees with disk.
    if (-not $timedOut) {
        try {
            Write-Utf8NoBomAtomic $lastPath $final -DeadlineQpc $deadlineQpc
            $stdout = $final
        } catch {
            $lastPath = Clear-FailedLastPath $lastPath
            $final = ''
            $stdout = ''
            $ResolvedModel = 'unknown'
            throw
        }
    } else {
        $final = ''
    }
    # PR1145 r36 (sol r35 #2): check deadline BEFORE prompt scans / verdict validation so expired lanes never start them,
    # then re-check after validation completes so late validation never passes as success.
    if (-not $timedOut -and (Get-AgyRemainingMs $deadlineQpc) -le 0) {
        $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'
    }
    $agyDeadlineExpired = $timedOut
    if ($agyDeadlineExpired) {
        $preAgyWorkEvidence = [ordered]@{ workCompleted = $false; reason = 'timed-out'; subtype = $null; terminalReason = $null; isError = $null }
    } else {
        try {
            # PR1145 r38 (sol r37 #1): re-check deadline between prompt char count, verdict detection, and validation.
            $promptChars = Get-LaneCodePointCount -Text ([string]$Prompt)
            if ((Get-AgyRemainingMs $deadlineQpc) -le 0) {
                $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'; $agyDeadlineExpired = $true
                $preAgyWorkEvidence = [ordered]@{ workCompleted = $false; reason = 'timed-out'; subtype = $null; terminalReason = $null; isError = $null }
            } else {
                $requireVerdict = Test-PromptDemandsVerdict -Prompt $Prompt
                if ((Get-AgyRemainingMs $deadlineQpc) -le 0) {
                    $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'; $agyDeadlineExpired = $true
                    $preAgyWorkEvidence = [ordered]@{ workCompleted = $false; reason = 'timed-out'; subtype = $null; terminalReason = $null; isError = $null }
                } else {
                    $preAgyWorkEvidence = Get-LaneWorkEvidence -Engine 'agy' -Answer $stdout -ExitCode $exitCode -PromptChars $promptChars -RequireVerdict:$requireVerdict
                }
            }
        } catch {
            $preAgyWorkEvidence = [ordered]@{ workCompleted = $false; reason = "cannot-determine: $($_.Exception.Message)"; subtype = $null; terminalReason = $null; isError = $null }
        }
        if ((Get-AgyRemainingMs $deadlineQpc) -le 0) {
            $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'
            $agyDeadlineExpired = $true
            if ($null -ne $preAgyWorkEvidence -and $preAgyWorkEvidence.Contains('workCompleted')) {
                $preAgyWorkEvidence.workCompleted = $false
            }
        }
    }
} else {
    # K4: the codex answer for completion evidence (selected above, before the refusal call) is the last-message
    # file, else stdout -- not stderr (the fallback below).
    $final = $codexAnswerEvidence
    # LAST-RESORT FALLBACK TO STDERR. codex writes its -o last-message file only on
    # a CLEAN exit and streams its working narration to STDERR, not stdout - so a
    # lane killed at the timeout leaves the last-message file absent and stdout
    # EMPTY, i.e. a 15-minute run yielding literally zero bytes. Measured
    # 2026-08-29 on a timed-out luna recon. Partial narration is worth far more
    # than nothing when deciding whether to retry, widen the timeout, or change
    # approach entirely.
    if ([string]::IsNullOrWhiteSpace($final)) { $final = $stderrText }
    if ($null -eq $final) { $final = '' }
    # K4 r4 pass 2 (adversary A4): when the answer has no substance (a ZWSP-only last-message file) $final fell back to
    # stderr above, and outputSha256 / outputBytes below describe $final, so the receipt output file must hold it too.
    if ($timedOut -or ($final -ceq $stderrText -and -not (Test-LaneAnswerHasSubstance -Answer $codexAnswerEvidence))) {
        try {
            Write-Utf8NoBomAtomic $lastPath $final
        } catch {
            $lastPath = Clear-FailedLastPath $lastPath
            $final = ''
            $ResolvedModel = 'unknown'
            throw
        }
    }
    # K4 r2 (adversary A4): when the selected answer came from stdout because the last-message file had no
    # substance, the receipt's outputPath file must hold the answer the outputSha256 below describes.
    if (-not $timedOut -and (Test-LaneAnswerHasSubstance -Answer $codexAnswerEvidence) -and -not (Test-LaneAnswerHasSubstance -Answer $lastMessage)) {
        try {
            Write-Utf8NoBomAtomic $lastPath $codexAnswerEvidence
        } catch {
            $lastPath = Clear-FailedLastPath $lastPath
            $final = ''
            $ResolvedModel = 'unknown'
            throw
        }
    }
    # LANE-MODEL-CURRENCY-1 round 2 (sol blocker 2): resolvedModel is proof, not intent. codex
    # exec emits no modelUsage-style attestation the way claude's own JSON does, so the bar here
    # is the card's stated minimum: a clean exit (never timed out, exit 0) that produced real
    # output FROM THIS INVOCATION -- never merely that a host process existed. A kill, crash, or
    # non-zero exit leaves resolvedModel 'unknown' with selectedModel still recorded above, same
    # discipline as the claude branch's family-matched modelUsage check.
    if (-not $timedOut -and $exitCode -eq 0 -and -not [string]::IsNullOrWhiteSpace($final)) {
        $ResolvedModel = $SelectedModel
    }
    # CODEX-UNELEVATED-OVERRIDE-ACK-1: authority.windowsSandbox was set at launch to the REQUESTED
    # mode. A codex build that ignored the key ran on its own default sandbox, so the receipt must
    # not keep claiming the requested one. Same post-run overwrite shape as
    # 'background-gate-tampered': a typed value plus a detail field quoting the matched line.
    if ($windowsSandbox -ne 'default') {
        $windowsSandboxIgnoredLine = Get-CodexIgnoredWindowsSandboxLine -StderrText $stderrText -Prompt $stdinContent
        if ($windowsSandboxIgnoredLine) {
            $authority.windowsSandbox = "requested-$windowsSandbox-ignored-by-codex"
            $authority.windowsSandboxIgnoredDetail = $windowsSandboxIgnoredLine
        }
    }
}

}
catch {
    # r12 fix iteration 1 (adversary A1 on 2d55c467): a codex child still running when this path throws could read a snapshot after its hold is released.
    # r13 (Dot B2 on 01fa433d): the outcome comes from the job, whether or not the direct process has exited; a kill failure, a wait timeout or an
    # unreadable job keeps the holds. A host never assigned to the job was never sent a frame, so no reader exists; it is stopped here, and exits on its own at EOF if that fails.
    if ($ImageHolds.Count -gt 0) {
        if ($jobAssigned) {
            $imageHoldRelease = Stop-CodexImageReaderTree -Job $jobHandle
        } else {
            if ($null -ne $proc) { try { $proc.Kill() } catch { } }
            $imageHoldRelease = 'released'
        }
        Complete-CodexImageHolds -Outcome $imageHoldRelease
    }
    # r14 (Dot B3 on afdc228b): the direct path, which has no job and no hold. Its child can be alive here, and nothing after this point would stop it. The wait is on the lane's
    # own stopwatch, restarted if the throw came after it stopped (adversary A2 on afdc228b), and what is left of the lane's budget bounds it, down to the floor a stop needs to be observed at all.
    if ($cfg.engine -eq 'agy') {
        if (-not $sw.IsRunning) { $sw.Start() }
        if ($jobAssigned) {
            if ($jobHandle -ne [IntPtr]::Zero) {
                $codexDirectChildStop = Stop-AgyJobTree -Job $jobHandle -DeadlineQpc $deadlineQpc
            }
        } elseif ($null -ne $proc) {
            $directStopLimitMs = [math]::Min(15000.0, [math]::Max(1.0, (Get-AgyRemainingMs $deadlineQpc)))
            try { $codexDirectChildStop = Stop-CodexDirectChildTree -Proc $proc -LimitMs $directStopLimitMs } catch { $codexDirectChildStop = 'uncertain:tree-unreadable' }
        }
        if ($jobHandle -ne [IntPtr]::Zero) {
            [void][MlvLaneJob]::CloseHandle($jobHandle)
            $jobHandle = [IntPtr]::Zero
        }
    } elseif ($cfg.engine -eq 'codex' -and $null -eq $codexImageHost -and $null -ne $proc) {
        if (-not $sw.IsRunning) { $sw.Start() }
        $directStopLimitMs = [math]::Min([double]$CODEX_DIRECT_KILL_WAIT_MS, [math]::Max([double]$IMAGE_VERIFY_FLOOR_MS, ($TimeoutSec * 1000.0) - $sw.Elapsed.TotalMilliseconds))
        try { $codexDirectChildStop = Stop-CodexDirectChildTree -Proc $proc -LimitMs $directStopLimitMs } catch { $codexDirectChildStop = 'uncertain:tree-unreadable' }
    }
    $noChildCause = $_.Exception.Message
    $noChildCauseType = $_.Exception.GetType().Name
    # r3: the lane's own deadline is read ONCE, here, before any cleanup spends time, and applies to
    # every exception type the child-wait phase can raise (a host that exits at the deadline raises a
    # RuntimeException, not a TimeoutException).
    $noChildDeadlineExpired = (
        ($cfg.engine -eq 'claude' -and $awaitingChild -and $sw.Elapsed.TotalSeconds -ge $TimeoutSec) -or
        ($cfg.engine -eq 'agy' -and (Get-AgyRemainingMs $deadlineQpc) -le 0)
    )
    if ($_.Exception -is [TimeoutException]) {
        $timedOut = $true
        $exitCode = -1
        $failure = $null
        if ($cfg.engine -eq 'agy') {
            $providerRefusal = $null
            $ResolvedModel = 'unknown'
            $agyDeadlineExpired = $true
            if ($null -eq $proc -or -not $jobAssigned -or $_.Exception.Message -eq 'launch-budget-exhausted' -or $_.Exception.Message -like 'agy stdin write budget exhausted*') {
                $agyNoChildTimeout = $true
            }
        }
    } else {
        $failure = $_.Exception.Message
        if ($cfg.engine -eq 'agy' -and $exitCode -eq 0) { $exitCode = 1 }
        if ($noChildDeadlineExpired) {
            # A budget that ran out is a timeout whatever carried the host exit; keep the pre-card failure text.
            $timedOut = $true
            $exitCode = -1
            if ($cfg.engine -eq 'agy') {
                $providerRefusal = $null
                $ResolvedModel = 'unknown'
                $agyDeadlineExpired = $true
                if ($null -eq $proc -or -not $jobAssigned) {
                    $agyNoChildTimeout = $true
                }
            }
        }
    }
    # Before assignment the inert host is outside the job. Terminate only the exact
    # Process object created by this invocation; it has received no launch frame.
    # UNLIKE the post-timeout kill at line ~602 -- where the job handle has just
    # been closed and the job is kill-on-close, so the tree is already terminated
    # and that catch is belt-and-braces -- this host was NEVER inside the job, so
    # a swallowed failure here is a GENUINE orphan (PR #105 round 5, sol PR #105
    # blocker). The kill call itself still must not throw out of this catch (this
    # is already a failure path; a second exception would only mask the first),
    # but its OUTCOME is recorded into the containment record below instead of
    # vanishing silently -- the honest fix for a swallow is not to make the kill
    # infallible (it cannot be), but to make its failure visible.
    if ($cfg.engine -eq 'claude' -and -not $jobAssigned -and $null -ne $proc) {
        $ownerKillAttempted = $true
        try {
            if ($proc.HasExited) {
                $ownerKillOutcome = $OWNER_KILL_OUTCOME_ALREADY_EXITED
            } else {
                # WaitForExit(Int32) RETURNS a bool -- $true iff the process exited
                # within the timeout, $false if the wait merely expired. Round 5
                # discarded that return with [void] and recorded 'killed'
                # unconditionally, so a host that survived the bounded wait (exactly
                # the orphan this whole change exists to make visible) was reported
                # as killed -- manufactured evidence, not just an omission. Capture
                # the observed boolean and branch on IT, never on what was attempted.
                $proc.Kill($true)
                $exitedWithinWait = $proc.WaitForExit(5000)
                $ownerKillOutcome = if ($exitedWithinWait) { $OWNER_KILL_OUTCOME_KILLED } else { $OWNER_KILL_OUTCOME_KILL_WAIT_TIMEOUT }
            }
        } catch {
            $ownerKillOutcome = $OWNER_KILL_OUTCOME_KILL_THREW
            $ownerKillDetail = $_.Exception.Message
        }
        # Considered also stamping $proc.HasExited at the moment the containment
        # record is BUILT (further below, well after this try/catch) as a second,
        # cheaper corroborating observation. Declined: that build site sits inside
        # the outer exception handler with no catch of its own, so a HasExited
        # read there that throws (it CAN -- Win32Exception/InvalidOperationException
        # per the .NET contract) would escape uncaught and blow past receipt
        # construction entirely, the same "second exception masks the first"
        # failure mode the comment on this catch already warns against. Not worth
        # it for a value that WaitForExit's own return already answers.
    }
    if ($cfg.engine -eq 'claude' -and $null -eq $containment) {
        $native = if ($_.Exception.PSObject.Properties.Name -contains 'NativeErrorCode') { [int]$_.Exception.NativeErrorCode } else { $null }
        # CLASSIFYING THE THIRD STATE (PR #105 round 4): round 3 recorded the raw exception
        # MESSAGE as ownerAbsentReason, and the test accepted any truthy string as proof no
        # host existed. But $containedHost's own construction (the pid/dictionary build
        # above) can itself throw AFTER Start already returned and a host is alive -- so
        # that exception's message would pose as a legitimate no-host reason. Free text is
        # not admissible evidence about a safety property, so classify by WHERE the failure
        # happened instead of by WHAT it said:
        #   - $containedHost non-null  -> a pid was recorded; no absence to explain.
        #   - $containedHost null, $hostStarted false -> Start never returned: either the
        #     launch budget was already gone (line ~470, throws before Start is reached) or
        #     Start itself threw. Distinguish cheaply by exception type/message where we can;
        #     otherwise fall back to the generic "start threw" token. Both are legitimate
        #     no-host reasons, and $hostPid is still null in both (no host ever existed).
        #   - $containedHost null, $hostStarted true -> Start returned (a host EXISTS) but
        #     the record of it was never built. This is the genuinely ambiguous state and it
        #     is named as such, never hidden behind a message that merely looks legitimate.
        #     $hostPid (captured on its own non-throwing line before this build) is used for
        #     ownerPid below, so this state is never reported as if no host existed (PR #105
        #     round 5): the pid is the only channel by which anyone learns the orphan existed.
        # The raw message is kept for humans in ownerAbsentDetail, a field no decision reads.
        $ownerAbsentReason = $null
        $ownerAbsentDetail = $null
        if ($null -eq $containedHost) {
            $ownerAbsentDetail = $_.Exception.Message
            if (-not $hostStarted) {
                $ownerAbsentReason = if ($_.Exception -is [TimeoutException] -and $_.Exception.Message -eq $OWNER_ABSENT_NO_HOST_BUDGET) {
                    $OWNER_ABSENT_NO_HOST_BUDGET
                } else {
                    $OWNER_ABSENT_NO_HOST_START_THREW
                }
            } else {
                $ownerAbsentReason = $OWNER_ABSENT_POST_START_UNRECORDED
            }
        }
        $containment = [ordered]@{
            kind='windows-job-kill-on-close'; jobAssigned=$jobAssigned
            runnerPid=$PID; runnerCreatedUtc=(Get-Process -Id $PID).StartTime.ToUniversalTime().ToString('o')
            ownerPid=if($null-ne $containedHost){$containedHost.pid}else{$hostPid}
            ownerCreatedUtc=if($null-ne $containedHost){$containedHost.createdUtc}else{$null}
            ownerAbsentReason=$ownerAbsentReason
            ownerAbsentDetail=$ownerAbsentDetail
            ownerKillAttempted=$ownerKillAttempted
            ownerKillOutcome=$ownerKillOutcome
            ownerKillDetail=$ownerKillDetail
            childPid=$null; childCreatedUtc=$null; deadlineUtc=$deadlineUtc.ToString('o')
            promptDelivered=$promptDelivered; assignmentErrorCode=$native
        }
    }
    # LANE-LAUNCH-NO-CHILD-TYPED-1: the claude child was never created and no prompt reached it.
    # Two catch paths used to leave that untyped: the 10 s control-file wait
    # (contained-child-start-timeout, a TimeoutException, booked as timedOut=true / failure=null ->
    # 'ended-incomplete', 5 receipts in 3 days, 11-48 s into a 2400-7200 s budget) and a host that
    # exited before creating the child (failure='contained-host-exited-before-child: <code>', seen on
    # PLAYBACK-LJ92-DECODE-THROUGHPUT-1 r3, 2.2 s in, host stderr never captured -- r2). Both, and any
    # other throw while the runner waits for the child (e.g. the launch-frame write hitting a dead
    # host), are classified by PHASE ($awaitingChild), never by message text.
    # Only when the lane's own deadline had NOT passed, whatever exception type carried it (r3): a budget
    # that really ran out (launch-budget-exhausted, a 1 s -TimeoutSec, a host exiting at the deadline)
    # stays timedOut exactly as before.
    # exitCode returns to the -999 sentinel (propagated as 127, like any other launch failure)
    # rather than -1 (124, "timed out"), because nothing timed out. The original exception text is
    # kept in launchNoChild.cause so the pre-r2 detail is not lost.
    if ($cfg.engine -eq 'claude' -and $awaitingChild -and $null -ne $containment -and $null -eq $containment.childPid -and
        -not $promptDelivered -and -not $noChildDeadlineExpired) {
        $launchNoChild = [ordered]@{
            hostPid=$containment.ownerPid; hostExitedBeforeRunnerAction=$null; hostExitCode=$null
            hostStderrHead=$null; elapsedSec=[math]::Round($sw.Elapsed.TotalSeconds, 1); captureError=$null
            cause=$noChildCause; causeType=$noChildCauseType
        }
        try {
            if ($null -ne $proc) {
                $launchNoChild.hostExitedBeforeRunnerAction = [bool]$proc.HasExited
                if ($proc.HasExited) {
                    $launchNoChild.hostExitCode = [int]$proc.ExitCode
                } else {
                    # Same cleanup the finally block performs next (kill-on-close job); done here
                    # first only so the host's stderr pipe reaches EOF and can be read below.
                    if ($jobHandle -ne [IntPtr]::Zero) { [void][MlvLaneJob]::CloseHandle($jobHandle); $jobHandle = [IntPtr]::Zero }
                    try { $proc.Kill($true) } catch { }
                    [void]$proc.WaitForExit(5000)
                }
                if ($errTask.Wait(2000)) {
                    $errHead = [System.Text.UTF8Encoding]::new($false).GetString($errBuf.ToArray())
                    $launchNoChild.hostStderrHead = if ($errHead.Length -gt 400) { $errHead.Substring(0, 400) } else { $errHead }
                }
            }
        } catch {
            $launchNoChild.captureError = $_.Exception.Message
        }
        $failure = $LAUNCH_NO_CHILD
        $timedOut = $false
        $exitCode = -999
    }
    # Convert managed failures into the receipt/exit taxonomy below. Rethrowing here
    # bypasses the final `exit $propagated` and turns the documented 127 into shell 1.
}
finally {

# r13 (Dot B2): on every path, an uncertain release is a typed failure and no image is reported as consumed-and-verified.
if ([string]$imageHoldRelease -like 'uncertain:*') {
    foreach ($att in $ImageAttachments) {
        $att.consumedVerified = $false
        $att['consumedVerifyReason'] = "image-hold-${imageHoldRelease}: a reader of the snapshot may still be alive, so the hold is kept until the lane process exits"
    }
    $holdProblem = "image-hold-${imageHoldRelease}: the image readers are not known to be gone; the holds stay open until the lane process exits"
    $failure = if ($failure) { "$failure | $holdProblem" } else { $holdProblem }
    if ($exitCode -eq 0) { $exitCode = 1 }
}
# r14 (Dot B3): this lane is already failing or timing out; what it could not stop goes on the record beside the cause.
if ([string]$codexDirectChildStop -like 'uncertain:*') {
    $stopPrefix = if ($cfg.engine -eq 'agy') { 'agy' } else { 'codex' }
    $stopProblem = "${stopPrefix}-direct-child-${codexDirectChildStop}: the ${stopPrefix} child or a descendant may have outlived this lane"
    $failure = if ($failure) { "$failure | $stopProblem" } else { $stopProblem }
    if ($exitCode -eq 0) { $exitCode = 1 }
}
# Cleanup must precede all receipt construction and I/O, including exceptional
# startup paths. Failure to write evidence cannot keep a provider running.
if ($jobHandle -ne [IntPtr]::Zero) {
    [void][MlvLaneJob]::CloseHandle($jobHandle)
    $jobHandle = [IntPtr]::Zero
}
$sw.Stop()
# Disk hygiene. Neither step may throw: a failure here is recorded, never propagated,
# because the receipt below must still be written on every exit path.
$scratchDisposition = $null
if ($scratchDir) {
    try {
        $sb = [int64]0
        if (Test-Path -LiteralPath $scratchDir) { Get-ChildItem -LiteralPath $scratchDir -Recurse -File -Force -ErrorAction SilentlyContinue | ForEach-Object { $sb += $_.Length } }
        $removed = $false
        if (-not $KeepScratch -and (Test-Path -LiteralPath $scratchDir)) { Remove-Item -LiteralPath $scratchDir -Recurse -Force -ErrorAction Stop; $removed = $true }
        $scratchDisposition = [ordered]@{ path = $scratchDir; bytes = $sb; removed = $removed; error = $null }
    } catch {
        $scratchDisposition = [ordered]@{ path = $scratchDir; bytes = $null; removed = $false; error = $_.Exception.Message }
    }
}
# LANE-RECEIPT-SCRATCH-CLEANUP-1: before the receipt so it can record the outcome; never throws and never
# changes the exit code or the receipt's state. $null when the lane registered no paths.
$bulkScratch = $null
try {
    if (Test-Path -LiteralPath (Join-Path $RunDir 'scratch-paths.txt') -PathType Leaf) {
        . (Join-Path $PSScriptRoot 'Remove-LaneBulkScratch.ps1')
        $bulkScratch = Invoke-RemoveLaneBulkScratch -RunDir $RunDir -WorkDir $WorkDir -Root $BulkScratchRoot `
            -LaneScratchRoot $ScratchRoot -Keep:$KeepBulkScratch
    }
} catch {
    $bulkScratch = [ordered]@{ manifest = (Join-Path $RunDir 'scratch-paths.txt'); optOut = [bool]$KeepBulkScratch; entries = @(); error = "cannot-determine: $($_.Exception.Message)" }
}
$worktreeDisposition = $null
if ($RetireWorktree) {
    try {
        . (Join-Path $PSScriptRoot 'Retire-LaneWorktree.ps1')
        # The CANONICAL board (parent of the common .git), never the checkout this script runs
        # from: a copy of this script inside a linked worktree must not quarantine into that worktree.
        # No `| Select-Object -First 1` on the native call: it can stop the pipeline before
        # $LASTEXITCODE is set, and reading it then throws under StrictMode Latest.
        $commonOut = @(& git -C $PSScriptRoot rev-parse --path-format=absolute --git-common-dir 2>$null)
        $commonDir = if ($commonOut.Count) { [string]$commonOut[0] } else { $null }
        if (-not $commonDir -or -not (Test-Path -LiteralPath $commonDir)) { throw 'cannot resolve board root from git common dir' }
        $boardRoot = Split-Path -Parent ($commonDir -replace '/', '\')
        $worktreeDisposition = Invoke-RetireLaneWorktree -WorkDir $WorkDir -ProtectPath @($RunDir) `
            -QuarantineRoot (Join-Path $boardRoot ('.claude-state\disk-hygiene\quarantine\lane-exit\' + (Get-Date).ToUniversalTime().ToString('yyyyMMdd')))
    } catch {
        $worktreeDisposition = [ordered]@{ action = 'kept'; reason = "cannot-determine: $($_.Exception.Message)" }
    }
}
# Sweep AFTER the block above: this lane's own worktree is -Exclude'd (it was just judged, or
# deliberately kept), and its RunDir is protected so a receipt directory is never swept away.
$worktreeSweep = $null
if (-not $NoWorktreeSweep) {
    try {
        . (Join-Path $PSScriptRoot 'Retire-LaneWorktree.ps1')
        $commonOut = @(& git -C $PSScriptRoot rev-parse --path-format=absolute --git-common-dir 2>$null)
        $commonDir = if ($commonOut.Count) { [string]$commonOut[0] } else { $null }
        if (-not $commonDir -or -not (Test-Path -LiteralPath $commonDir)) { throw 'cannot resolve board root from git common dir' }
        $boardRoot = Split-Path -Parent ($commonDir -replace '/', '\')
        $worktreeSweep = Invoke-SweepMergedLaneWorktrees -RepoRoot $boardRoot -Root $WorktreeSweepRoot `
            -Exclude @($WorkDir) -ProtectPath @($RunDir) `
            -QuarantineRoot (Join-Path $boardRoot ('.claude-state\disk-hygiene\quarantine\lane-exit\' + (Get-Date).ToUniversalTime().ToString('yyyyMMdd')))
    } catch {
        $worktreeSweep = [ordered]@{ error = "cannot-determine: $($_.Exception.Message)" }
    }
}
# `processEnded` records that the child exited; `complete` records POSITIVE evidence that the WORK
# finished (exit 0 and, for claude, a success envelope). Until 2026-09-14 `complete` meant only the
# former, so an exit-1 error_max_turns run was receipted state=complete, complete=true.
$processEnded = ($exitCode -ne -999 -and -not $agyNoChildTimeout -and -not ([string]$codexDirectChildStop -like 'uncertain:*'))
# K4-EVIDENCE-BEGIN
try {
    if ($cfg.engine -eq 'agy' -and $null -ne $preAgyWorkEvidence) {
        $workEvidence = $preAgyWorkEvidence
    } elseif ($cfg.engine -eq 'agy' -and ($timedOut -or $agyDeadlineExpired)) {
        $workEvidence = [ordered]@{ workCompleted = $false; reason = 'timed-out'; subtype = $null; terminalReason = $null; isError = $null }
    } else {
        $workEvidence = Get-LaneWorkEvidence -Engine $cfg.engine -Answer $(if ($cfg.engine -eq 'codex') { $codexAnswerEvidence } else { $stdout }) -ExitCode $exitCode -PromptChars (Get-LaneCodePointCount -Text ([string]$Prompt)) -RequireVerdict:(Test-PromptDemandsVerdict -Prompt $Prompt)
    }
} catch {
    $workEvidence = [ordered]@{ workCompleted = $false; reason = "cannot-determine: $($_.Exception.Message)"; subtype = $null; terminalReason = $null; isError = $null }
}
# K4-EVIDENCE-END
# LANE-NO-BACKGROUND-END-TURN-1: a success envelope is not positive evidence of work if the
# tree never moved. HEAD still equal to the sha this lane started from, with tracked files
# left dirty BY THIS LANE, is exactly what "I'll resume when the background job completes"
# leaves behind on a headless lane that has no later turn to make good on that promise -- so
# it overrides whatever the envelope claims. Untracked-only dirt (scratch files, logs) does
# not count.
# Round 2 (sol major 1 / fable minor 3): gated to editing Claude lanes only, and compared
# against $InitialTrackedDirt so PRE-EXISTING tracked dirt never flips a receipt. A read-only
# lane can never move HEAD by construction, so without this gate the check degenerated to
# "was the surrounding checkout dirty" -- a fact outside a review lane's control. A codex
# lane never sets $InitialTrackedDirt (claude-only capture above) and is likewise excluded.
# Round 3 (sol minor / fable minor 2): a path counts as lane-introduced if it is NEWLY dirty
# (absent from $InitialTrackedDirt) OR its CONTENT IDENTITY changed -- not merely if its
# porcelain status line differs. A further edit to an already-dirty tracked file keeps the
# same status code (still ' M path') both before and after, so status-line comparison alone
# missed it; comparing the per-path content hash catches it.
# Round 5 (sol minor 1 / fable minor 1): `$dirtyCheck` records what this block actually managed
# to determine, and is carried into the receipt below so a reader never has to infer it from
# `workEvidence.reason` alone. Both git-capture failure paths -- the PRE-launch snapshot
# ($InitialTrackedDirtUnavailableReason, set above) and this POST-exit snapshot -- resolve to
# 'unavailable' and leave `workEvidence` completely untouched: an unavailable check must never
# manufacture a false 'ended-incomplete' (git was merely unreachable, not evidence of a dirty
# tree) NOR silently fall back to a false claim of 'clean' (an unavailable check has no basis to
# claim the tree is clean either).
# Round 7 (sol minor): a failed PRE-launch rev-parse ($BaseShaCaptureFailureReason) and a
# failed POST-exit rev-parse are now both surfaced as 'unavailable' with a reason naming
# exactly which call failed and why, instead of collapsing into 'not-applicable' (pre-launch
# failure) or the misleading 'HEAD moved' (post-exit failure) the way a bare, uncaptured
# `$null -ne $BaseSha` comparison did.
$dirtyCheck = 'not-applicable'
$dirtyCheckReason = $null
if ($AllowEdits -and $cfg.engine -eq 'claude') {
    if ($BaseShaCaptureFailureReason) {
        $dirtyCheck = 'unavailable'
        $dirtyCheckReason = $BaseShaCaptureFailureReason
    } elseif ($InitialTrackedDirtUnavailableReason) {
        $dirtyCheck = 'unavailable'
        $dirtyCheckReason = "pre-launch snapshot: $InitialTrackedDirtUnavailableReason"
    } elseif (-not $BaseSha) {
        $dirtyCheck = 'not-applicable'
        $dirtyCheckReason = 'no base sha: pre-launch rev-parse HEAD succeeded but returned nothing'
    } else {
        $headAfterCapture = Invoke-GitCaptureUtf8 -WorkDir $WorkDir -GitArgs @('rev-parse', 'HEAD')
        if (-not $headAfterCapture.ok) {
            $dirtyCheck = 'unavailable'
            $dirtyCheckReason = "post-exit rev-parse HEAD failed: $($headAfterCapture.error)"
        } else {
            $headAfter = $headAfterCapture.stdout.Trim()
            if ($headAfter -ne $BaseSha) {
                $dirtyCheck = 'not-applicable'
                $dirtyCheckReason = 'HEAD moved: a commit landed, so pre-commit leftover dirt is out of scope for this check'
            } else {
                $postSnapshot = Get-TrackedDirtyContentIdentity -WorkDir $WorkDir
                if (-not $postSnapshot.ok) {
                    $dirtyCheck = 'unavailable'
                    $dirtyCheckReason = "post-exit snapshot: $($postSnapshot.reason)"
                } else {
                    $trackedDirtyAfter = $postSnapshot.map
                    $introducedPaths = @($trackedDirtyAfter.Keys | Where-Object {
                        -not $InitialTrackedDirt.Contains($_) -or $InitialTrackedDirt[$_] -ne $trackedDirtyAfter[$_]
                    })
                    if ($introducedPaths.Count -gt 0) {
                        $dirtyCheck = 'dirty'
                        $dirtyCheckReason = "lane-introduced tracked dirt: $($introducedPaths -join ', ')"
                        $workEvidence.workCompleted = $false
                        # Preserve any existing reason (e.g. a subtype-* classification from a partially
                        # successful envelope) by appending rather than overwriting it -- sol/fable round 1
                        # noted an unconditional overwrite can mask the original failure reason.
                        $workEvidence.reason = if ($workEvidence.reason) { "$($workEvidence.reason) | dirty-worktree-no-commit" } else { 'dirty-worktree-no-commit' }
                    } else {
                        $dirtyCheck = 'clean'
                    }
                }
            }
        }
    }
}
# LANE-FSMONITOR-PIN-AND-RETIRE-HARDENING-1 r2 (sol r1 blocker): a worktree this lane leaves standing must not keep a daemon. Without
# extensions.worktreeConfig the launch-time disable is skipped, so every `git status` above (the retire gate's, the sweep's, and the post-exit
# dirty check) restarts the daemon. This stop therefore comes AFTER the last git call that touches $WorkDir; add no git call below it (a test pins
# that). Fail-soft, and recorded in the receipt: a no-op once the worktree is retired (path absent).
$fsmonitorStop = $null
try {
    $fsmonitorStopResult = Stop-LaneWorktreeFsmonitor -WorkDir $WorkDir
    $fsmonitorStop = [ordered]@{ action = [string]$fsmonitorStopResult.action; reason = $fsmonitorStopResult.reason }
} catch {
    $fsmonitorStop = [ordered]@{ action = 'failed'; reason = "cannot-determine: $($_.Exception.Message)" }
}
# LANE-NO-BACKGROUND-END-TURN-1 round 7 (sol major 3): the copy this lane's hook actually ran
# against sits in the per-run reserved slot specifically so it is outside the lane's own
# writable worktree -- but an editing lane keeps Bash for its whole session, and Bash is not
# confined to --add-dir, so the lane could still reach out and rewrite the copy after its
# self-test-proven launch. Detection, not prevention: re-hash the copy now and compare against
# the hash taken the instant it was written, before the child ever started. A read-only lane
# has no Write/Edit/Bash grant at all, so this can only ever fire for an editing lane, but the
# check is cheap and unconditional for every claude lane that got a copy.
# Round 8 (fable minor): stated plainly because it is easy to over-read as continuous
# monitoring -- it is NOT. This compares the copy's hash at exactly two points in time: the
# instant it was written, before the child ever started, and the instant the provider process
# exits. A rewrite that happens mid-run and is RESTORED to the original bytes before the
# provider exits leaves the two hashes identical, so this check records no tamper and the
# receipt still claims 'denied-by-settings-hook' -- even though the gate was provably absent
# for however long the rewrite was in effect. See docs/lane-containment.md for the full
# statement of what this does and does not detect.
if ($cfg.engine -eq 'claude' -and $backgroundHookLaunchSha256) {
    $backgroundHookPostRunSha256 = if (Test-Path -LiteralPath $hookCopyPath) {
        (Get-FileHash -LiteralPath $hookCopyPath -Algorithm SHA256).Hash.ToLowerInvariant()
    } else { $null }
    if ($backgroundHookPostRunSha256 -ne $backgroundHookLaunchSha256) {
        $authority.backgroundGate = 'background-gate-tampered'
        $authority.backgroundGateTamperDetail = if ($null -eq $backgroundHookPostRunSha256) {
            'background-gate-tampered: hook copy missing after run'
        } else {
            "background-gate-tampered: sha256 was $backgroundHookLaunchSha256, now $backgroundHookPostRunSha256"
        }
    }
}
# Round 14 (sol major, r13): the SAME two-point-in-time check as directly above, now also for
# the registered `command` executable itself -- the interpreter, hashed at self-test time
# (above, before the provider ever started). An editing lane's own foreground Bash/PowerShell
# grant can delete or replace a user-writable interpreter mid-run; this is the only thing that
# can catch it after the fact. Same literal, same field, appended (not overwritten) if the hook
# copy above ALSO tampered, so neither finding masks the other -- see workEvidence.reason above
# for the same append-not-overwrite reasoning. Exactly two points in time here too (launch,
# exit): a replace-then-restore inside the run leaves both hashes matching and records nothing,
# same limitation docs/lane-containment.md already states for the hook copy.
if ($cfg.engine -eq 'claude' -and $backgroundInterpreterLaunchSha256) {
    $backgroundInterpreterPostRunSha256 = if (Test-Path -LiteralPath $PYTHON_EXE) {
        (Get-FileHash -LiteralPath $PYTHON_EXE -Algorithm SHA256).Hash.ToLowerInvariant()
    } else { $null }
    if ($backgroundInterpreterPostRunSha256 -ne $backgroundInterpreterLaunchSha256) {
        $authority.backgroundGate = 'background-gate-tampered'
        $interpreterTamperDetail = if ($null -eq $backgroundInterpreterPostRunSha256) {
            'background-gate-tampered: interpreter missing after run'
        } else {
            "background-gate-tampered: interpreter sha256 was $backgroundInterpreterLaunchSha256, now $backgroundInterpreterPostRunSha256"
        }
        $authority.backgroundGateTamperDetail = if ($authority.Contains('backgroundGateTamperDetail') -and $authority.backgroundGateTamperDetail) {
            "$($authority.backgroundGateTamperDetail) | $interpreterTamperDetail"
        } else { $interpreterTamperDetail }
    }
}
if ($cfg.engine -ne 'agy' -and ($stdoutTruncated -or $stderrTruncated)) {
    if (-not $failure) { $failure = 'lane-output-truncated' }
    if ($exitCode -eq 0) { $exitCode = 3 }
}
if ($cfg.engine -eq 'agy' -and -not $timedOut -and $agyDeadlineExpired) {
    $timedOut = $true; $exitCode = -1; $providerRefusal = $null; $ResolvedModel = 'unknown'
}
if ($cfg.engine -eq 'agy' -and $timedOut -and $null -ne $workEvidence -and $workEvidence.Contains('workCompleted')) {
    $workEvidence.workCompleted = $false
}
$workCompleted = ($null -eq $failure -and $null -eq $providerRefusal -and $processEnded -and $workEvidence.workCompleted -eq $true)
if ($cfg.engine -eq 'agy' -and -not $workCompleted -and $null -eq $providerRefusal -and $exitCode -eq 0) {
    $exitCode = 3
}
$receipt = [ordered]@{
    schema       = 'mlv-app/fleet-lane-receipt/v1'
    # SAME KEY AT EVERY STAGE. A reader checks `state` once - reserved, complete or
    # failed - instead of inferring liveness from which fields happen to be present.
    # 'ended-incomplete' = the process exited but there is no positive evidence the work finished.
    state        = if ($null -ne $failure) { 'failed' }
                   elseif ($null -ne $providerRefusal) { 'refused' }
                   elseif ($workCompleted) { 'complete' }
                   elseif ($processEnded) { 'ended-incomplete' }
                   else { 'incomplete' }
    lane         = $Lane
    # `role` copies the $LANES label. For astra that label (`tie-breaker-design-arbiter`) is a
    # LEGACY machine-readable value kept for receipt compatibility; a reader must not take it as
    # current routing authority (astra is an optional diversity seat -- see the $LANES comments).
    role         = $cfg.role
    engine       = $cfg.engine
    # LANE-MODEL-CURRENCY-1: requestedModel is the table's alias/tier (the lane's
    # identity); resolvedModel is what actually ran -- a codex tier's resolved slug, or,
    # for a claude lane, the canonicalModel(s) of the modelUsage entry matching the
    # requested alias's family -- and stays 'unknown' (never the requested string copied
    # over, never a raw modelUsage key) when that cannot be determined. auxiliaryModels
    # carries every OTHER modelUsage entry (auxiliary/tool-call models, e.g. haiku) that
    # was seen but never counted as the lane's own identity. selectedModel (round 2) is the
    # PRE-LAUNCH choice -- the exact --model/-m argument value -- recorded even when the child
    # never started, so a start failure is never silently unrecorded; it is never a substitute
    # for resolvedModel's proof.
    requestedModel   = $RequestedModel
    selectedModel    = $SelectedModel
    resolvedModel    = $ResolvedModel
    auxiliaryModels  = $AuxiliaryModels
    pinnedByOverride = $PinnedByOverride
    # MODEL-POSTURE-R16-1: fetched_at of the ~/.codex/models_cache.json this codex lane's tier was
    # resolved against (null: claude lane, -ModelOverride, or no resolution) -- the age of the model
    # list behind resolvedModel, read by check-lane-model-currency.py.
    codexModelsFetchedAt = $CodexModelsFetchedAt
    # client_version of the Codex CLI that wrote that cache. The file is shared by every CLI on the
    # machine, so it can differ from codexExe.version (the CLI that ran the lane).
    codexModelsClientVersion = $CodexModelsClientVersion
    # CODEX-KEY-PRIVATE-PIN-1: the codex binary this lane ran on -- {path, version, pinState,
    # pinVersion, pinWindowsSandbox, pinFile, detail, probedModels} (see Resolve-CodexExe); null for
    # claude. pinState PIN_MODEL_UNPROBED: the pin never probed the resolved model, global CLI used.
    codexExe     = $CodexExeStamp
    effort       = $cfg.effort
    card         = $Card
    workDir      = $WorkDir
    allowEdits   = [bool]$AllowEdits
    allowedTools = if ($AllowEdits) { $AllowedTools } else { $authority.allowedTools }
    baseSha      = $BaseSha
    hookSha256   = $WorkDirHookSha256
    authority    = $authority
    startedUtc   = $startedUtc.ToString('o')
    endedUtc     = (Get-Date).ToUniversalTime().ToString('o')
    durationSec  = [math]::Round($sw.Elapsed.TotalSeconds, 1)
    timedOut     = $timedOut
    # LANE-RUNNER-IDLE-AFTER-CHILD-EXIT-1: true when a descendant still held the child's stdout/stderr open $OUTPUT_DRAIN_GRACE_MS after the
    # child exited (the runner or the contained host abandoned the pipes and kept what had been read). The exit code and `complete` are
    # unaffected; a reader that needs the full transcript must treat true as "output may be truncated". outputDrain is null when the
    # run never reached harvest.
    outputDrainTimedOut = $outputDrainTimedOut
    outputDrain  = $outputDrain
    timeoutSec   = $TimeoutSec
    exitCode     = $exitCode
    promptSha256 = Get-Sha256 $Prompt
    promptBytes  = [System.Text.Encoding]::UTF8.GetByteCount($Prompt)
    outputSha256 = Get-Sha256 $final
    outputBytes  = [System.Text.Encoding]::UTF8.GetByteCount($final)
    promptPath   = $promptPath
    outputPath   = $lastPath
    stdoutPath   = $outPath
    stderrPath   = $errPath
    failure      = $failure
    dispatchLedger = [ordered]@{ state = $dispatchLedgerState; reservationId = $dispatchLedgerReservationId }
    # null when the provider did the work. Otherwise {kind, engine, match, retryAfter, remedy};
    # `complete` is false in that case even though `failure` is null -- the lane script did not
    # fail, the provider declined, and a reader must never mistake that for a verdict.
    providerRefusal = $providerRefusal
    containment  = $containment
    scratch      = $scratchDisposition
    bulkScratch  = $bulkScratch
    worktreeDisposition = $worktreeDisposition
    worktreeSweep = $worktreeSweep
    # LANE-FSMONITOR-PIN-AND-RETIRE-HARDENING-1 r2: {action, reason} of the lane-end daemon stop (stopped | none | skipped | failed). Absence of a
    # daemon is 'none'; 'failed' means one may still be running.
    fsmonitorStop = $fsmonitorStop
    processEnded = $processEnded
    complete     = $workCompleted
    workEvidence = $workEvidence
    # Round 5 (sol minor 1): what the dirty-no-commit check above actually determined --
    # 'not-applicable' (gate did not apply, or HEAD moved), 'unavailable' (a git capture failed;
    # see dirtyCheckReason for pre- vs post-snapshot and why), 'clean', or 'dirty' (folded into
    # workEvidence.reason as dirty-worktree-no-commit). A reader must never treat 'unavailable'
    # as either verdict.
    dirtyCheck       = $dirtyCheck
    dirtyCheckReason = $dirtyCheckReason
    spend        = [ordered]@{
        costUsd            = $costUsd
        costReported       = ($null -ne $costUsd)
        # Absence is NOT zero. codex exec emits no cost telemetry, so a codex receipt
        # says so explicitly instead of implying a free run.
        costUnavailableWhy = if ($null -ne $costUsd) { $null }
                             elseif ($cfg.engine -eq 'codex') { 'codex exec reports no cost telemetry' }
                             elseif ($cfg.engine -eq 'agy') { 'agy stream-json reports no cost telemetry' }
                             else { 'claude json carried no total_cost_usd (died before emitting it?)' }
        numTurns           = $numTurns
        cacheCreateTokens  = $cacheCreateTokens
        cacheReadTokens    = $cacheReadTokens
        outputTokens       = $outputTokens
    }
}
# Present only on a typed no-child launch, so every other receipt keeps its exact shape.
if ($null -ne $launchNoChild) { $receipt['launchNoChild'] = $launchNoChild }
# VISUAL-JUDGE-TERRA-LANE-1: present only when -ImagePaths was given, so every other receipt keeps its exact shape.
# Each entry is {source, path, sha256, bytes, ext}: `source` is the caller's file, `path` the run-dir COPY handed to
# `codex exec -i`, sha256/bytes are of that copy (hashed after copying). Null path/sha256 = the launch failed first.
if ($ImageAttachments.Count -gt 0) { $receipt['imagePaths'] = @($ImageAttachments) }
# r13 (Dot B2): 'released' = the holds were closed with no possible reader left (the job reported no live member, or no reader was ever started).
# 'uncertain:<kill-failed|wait-timeout|tree-unreadable>' = they were kept until the lane process exits.
if ($ImageAttachments.Count -gt 0) { $receipt['imageHoldRelease'] = if ($imageHoldRelease) { $imageHoldRelease } else { 'released' } }
# r14 (Dot B3): present only when the launch path of a Codex lane with no image threw with a child started, so every other receipt keeps its exact shape. See Stop-CodexDirectChildTree.
if ($null -ne $codexDirectChildStop) { $receipt['codexDirectChildStop'] = $codexDirectChildStop }
try {
    Write-Utf8NoBomAtomic $rcptPath (($receipt | ConvertTo-Json -Depth 6))
} finally {
    # Receipt I/O failure must not retain the job handle and its provider tree.
    if ($jobHandle -ne [IntPtr]::Zero) {
        [void][MlvLaneJob]::CloseHandle($jobHandle)
        $jobHandle = [IntPtr]::Zero
    }
}

}   # end finally - the receipt is now written on EVERY exit path

Write-Host ("[{0}] {1}/{2}->{3} effort={4} exit={5} {6}s cost={7} -> {8}" -f `
    $Lane, $cfg.engine, $RequestedModel, $ResolvedModel, $cfg.effort, $exitCode, $receipt.durationSec,
    $(if ($null -ne $costUsd) { 'USD ' + ([math]::Round($costUsd,2)) } else { 'unreported' }),
    $rcptPath)

if ($timedOut) { Write-Host "  TIMED OUT after ${TimeoutSec}s - output is partial." }
if ($null -ne $providerRefusal) {
    Write-Host ("  PROVIDER REFUSED ({0}): {1}" -f $providerRefusal.kind, $providerRefusal.match)
    Write-Host ("  remedy: {0}" -f $providerRefusal.remedy)
}

# Emit the receipt so a caller can pipeline on it.
[pscustomobject]$receipt

# PROPAGATE THE OUTCOME. This script's own header says "it is alive because it is running and
# dead when it exits, and THE EXIT CODE IS THE TRUTH" -- and until now it did not honour that at
# its own boundary. It computed $exitCode, wrote it into the receipt, printed it, and then fell
# off the end, which in PowerShell exits 0. Invoke-Workstream.ps1 faithfully captured that
# $LASTEXITCODE and logged laneExitCode=0, so EVERY failed lane was recorded as a success in the
# only durable log the loop consults.
#
# Measured 2026-09-05, two dispatches of twelve:
#   CITE-TXN-1          181.5s  USD 2.24  api_error_status 429 "You've hit your session limit"
#   GATE-FAMILY-BOOKED    2.8s  USD 0     api_error_status 429
# Both receipts carried exitCode 1. Both dispatch-log rows carried laneExitCode 0. Two of the
# day's twelve dispatches produced nothing and were indistinguishable from work that succeeded.
#
# Sentinels are mapped rather than passed through: a negative value does not survive a process
# exit code intact, and -1 would surface as 255. 124 for a timeout matches the taxonomy the repo
# already uses in boundedRunnerExitCodes; 127 marks "reserved but never completed", which the
# receipt also records as complete=false with the failure carried.
# 125 = the provider refused (usage limit, 429, auth). Chosen beside 124/127 so a dispatcher
# reading laneExitCode can tell "nobody did the work" from "the work was done and objected".
$propagated = switch ($exitCode) {
    # First and with `break`: PowerShell evaluates EVERY matching clause, and a refusal can
    # arrive with any child exit code. "Nobody did the work" outranks how the child coded it.
    { $null -ne $providerRefusal } { 125; break }   # provider refused; see receipt.providerRefusal
    -1      { 124 }   # timed out
    -999    { 127 }   # slot reserved, no completion recorded
    default { if ($exitCode -ge 0 -and $exitCode -le 255) { $exitCode } else { 1 } }
}
exit $propagated
