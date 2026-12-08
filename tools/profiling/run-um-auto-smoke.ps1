<#
.SYNOPSIS
    Automated Ultra-Magnus Playback Performance & Multi-Flavor Look Assist Smoke Suite.

.DESCRIPTION
    Runs gated playback performance legs (Suite A: GPU Windowed/Fullscreen, Pure CPU AMaZE,
    optional 60p full-res CUDA) and Multi-Flavor Look Assist aesthetic captures (Suite B:
    classic, cinematic, film, vision50d, alexa) against an MLVApp build with isolated
    QSettings per leg, live progress logging, 64-bit log seeking, clip-1 preflight, and
    2-consecutive-failure fail-fast abort.

    Zero hardcoded owner footage paths or usernames (NA-4 compliant). Pass clips via
    -ManifestJson or CLI parameters (-ClipsDir, -PerfClip, -Perf60pClip, -FlavorClips).
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ExePath,

    [Parameter(Mandatory = $true)]
    [string]$OutDir,

    [string]$ClipsDir = '',
    [string]$ManifestJson = '',
    [string]$PerfClip = '',
    [string]$Perf60pClip = '',
    [string[]]$FlavorClips = @(),
    [string[]]$Flavors = @('classic', 'cinematic', 'film', 'vision50d', 'alexa'),

    [ValidateSet('All', 'Perf', 'Flavors')]
    [string]$Suite = 'All',

    [switch]$Quick,
    [switch]$Full,

    [int]$Seconds = 20,
    [int]$SettleMs = 4000,
    [int]$LegTimeoutMs = 85000,
    [string]$LogFile = '',
    [string]$AnalyzerScript = '',
    [switch]$SkipAnalyze
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if ($Seconds -lt 20) {
    throw "Refusing -Seconds $Seconds (< 20s playback floor)."
}
if (-not (Test-Path -LiteralPath $ExePath)) {
    throw "Missing MLVApp executable: $ExePath"
}

$exeFull = (Resolve-Path -LiteralPath $ExePath).Path
$pkgDir = Split-Path -Parent $exeFull
$env:PATH = "$pkgDir;$($env:PATH)"

[void](New-Item -ItemType Directory -Path $OutDir -Force)
$pngDir = Join-Path $OutDir 'pngs'
[void](New-Item -ItemType Directory -Path $pngDir -Force)
$progressPath = Join-Path $OutDir 'live-progress.log'
$resultsJsonPath = Join-Path $OutDir 'results.json'
$resultsCsvPath = Join-Path $OutDir 'results.csv'

if ([string]::IsNullOrWhiteSpace($LogFile)) {
    $LogFile = Join-Path $env:APPDATA ("magiclantern\MLVApp\logs\mlvapp-{0}.log" -f (Get-Date -Format 'yyyyMMdd'))
}
if ([string]::IsNullOrWhiteSpace($AnalyzerScript)) {
    $AnalyzerScript = Join-Path $PSScriptRoot 'analyze-multiflavor-matrix.py'
}

function Write-ProgressLog([string]$Message) {
    $line = ("[{0}] {1}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $Message)
    Add-Content -Path $progressPath -Value $line -Encoding UTF8
    Write-Output $line
}

function Resolve-ClipPath([string]$Spec) {
    if ([string]::IsNullOrWhiteSpace($Spec)) { return '' }
    if (Test-Path -LiteralPath $Spec) { return (Resolve-Path -LiteralPath $Spec).Path }
    if (-not [string]::IsNullOrWhiteSpace($ClipsDir)) {
        $joined = Join-Path $ClipsDir $Spec
        if (Test-Path -LiteralPath $joined) { return (Resolve-Path -LiteralPath $joined).Path }
    }
    return $Spec
}

function Get-Kv([string]$Text, [string]$Key) {
    if ([string]::IsNullOrEmpty($Text)) { return '' }
    if ($Text -match "(?:^|\s)$Key=`"([^`"]*)`"") { return $Matches[1] }
    if ($Text -match "(?:^|\s)$Key=(\S+)") { return $Matches[1] }
    return ''
}

function To-DoubleOrZero([string]$Val) {
    $d = 0.0
    if ([double]::TryParse($Val, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$d)) {
        return $d
    }
    return 0.0
}

function To-IntOrZero([string]$Val) {
    $i = 0
    if ([int]::TryParse($Val, [ref]$i)) { return $i }
    return 0
}

# Load optional manifest JSON
$flavorEntries = @()
if (-not [string]::IsNullOrWhiteSpace($ManifestJson)) {
    if (-not (Test-Path -LiteralPath $ManifestJson)) {
        throw "Missing manifest JSON: $ManifestJson"
    }
    $m = Get-Content -LiteralPath $ManifestJson -Raw -Encoding UTF8 | ConvertFrom-Json
    if ([string]::IsNullOrWhiteSpace($ClipsDir) -and $m.PSObject.Properties['clips_dir'] -and $m.clips_dir) {
        $ClipsDir = [string]$m.clips_dir
    }
    if ([string]::IsNullOrWhiteSpace($PerfClip) -and $m.PSObject.Properties['perf_clip'] -and $m.perf_clip) {
        $PerfClip = [string]$m.perf_clip
    }
    if ([string]::IsNullOrWhiteSpace($Perf60pClip) -and $m.PSObject.Properties['perf_60p_clip'] -and $m.perf_60p_clip) {
        $Perf60pClip = [string]$m.perf_60p_clip
    }
    if ($FlavorClips.Count -eq 0 -and $m.PSObject.Properties['flavor_clips'] -and $m.flavor_clips) {
        foreach ($fc in $m.flavor_clips) {
            if ($fc -is [string]) {
                $flavorEntries += [PSCustomObject]@{ file = $fc; scene_type = 'daytime' }
            } else {
                $st = if ($fc.PSObject.Properties['scene_type'] -and $fc.scene_type) { [string]$fc.scene_type } else { 'daytime' }
                $flavorEntries += [PSCustomObject]@{ file = [string]$fc.file; scene_type = $st }
            }
        }
    }
}

if ($FlavorClips.Count -gt 0) {
    foreach ($fc in $FlavorClips) {
        $flavorEntries += [PSCustomObject]@{ file = $fc; scene_type = 'daytime' }
    }
}

$resolvedPerfClip = Resolve-ClipPath $PerfClip
$resolvedPerf60pClip = Resolve-ClipPath $Perf60pClip

if ($Quick -and $flavorEntries.Count -gt 2) {
    $flavorEntries = $flavorEntries | Select-Object -First 2
}

$script:consecFail = 0
$script:preflightDone = $false
$perfResults = @()
$flavorResults = @()

function Invoke-MlvSmokeLeg {
    param(
        [string]$LegId,
        [string]$ClipPath,
        [string]$PngPath,
        [string]$Mode,          # GPU_WIN | GPU_FS | CPU_WIN
        [int]$Scale,
        [string]$Debayer,
        [bool]$UseLookAssist,
        [string]$Flavor,
        [int]$LegSeconds,
        [int]$LegSettleMs
    )

    if (-not (Test-Path -LiteralPath $ClipPath)) {
        throw "Clip not found for leg ${LegId}: $ClipPath"
    }

    $settingsDir = Join-Path $OutDir ("settings-" + ($LegId -replace '[^A-Za-z0-9_-]', '_'))
    [void](New-Item -ItemType Directory -Path $settingsDir -Force)
    $iniPath = Join-Path $settingsDir 'MLVApp.ini'
    if ($UseLookAssist -and -not [string]::IsNullOrWhiteSpace($Flavor)) {
        "[General]`r`nlookAssistFlavor=$Flavor`r`n" | Set-Content -Path $iniPath -Encoding ASCII
    } else {
        "[General]`r`n" | Set-Content -Path $iniPath -Encoding ASCII
    }

    if (Test-Path -LiteralPath $PngPath) { Remove-Item -LiteralPath $PngPath -Force }
    $logBefore = if (Test-Path -LiteralPath $LogFile) { [int64](Get-Item -LiteralPath $LogFile).Length } else { [int64]0 }

    $argParts = New-Object Collections.Generic.List[string]
    $argParts.Add('--gui-smoke-playback')
    if ($Mode -ne 'GPU_FS') {
        $argParts.Add('--windowed')
    }
    $argParts.Add('--scope')
    $argParts.Add('none')
    $argParts.Add('--input')
    $argParts.Add("`"$ClipPath`"")
    $argParts.Add('--seconds')
    $argParts.Add([string]$LegSeconds)
    $argParts.Add('--settle-ms')
    $argParts.Add([string]$LegSettleMs)
    $argParts.Add('--settle-cpu-percent')
    $argParts.Add('-1')
    $argParts.Add('--enable-phase3-quality-modes')
    $argParts.Add('--playback-debayer')
    $argParts.Add($Debayer)
    if (-not $UseLookAssist) {
        $argParts.Add('--no-look-assist')
    }
    $argParts.Add('--window-screenshot-output')
    $argParts.Add("`"$PngPath`"")

    $psi = New-Object Diagnostics.ProcessStartInfo($exeFull)
    $psi.Arguments = ($argParts -join ' ')
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.WorkingDirectory = $pkgDir

    $psi.EnvironmentVariables['MLVAPP_AUTOMATION_SETTINGS_DIR'] = $settingsDir
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_QUALITY_MODE'] = 'phase3_hq'
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_PHASE3_UNATTENDED'] = '1'
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_SCALE_FACTOR'] = [string]$Scale
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_SMOKE_TELEMETRY'] = '1'
    $psi.EnvironmentVariables['MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG'] = '1'
    $psi.EnvironmentVariables['MLVAPP_PLAY_PACE_MODE'] = 'informational'

    if ($Mode -eq 'CPU_WIN') {
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT'] = '0'
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GL_VIEWPORT'] = '0'
        $psi.EnvironmentVariables['MLVAPP_GPU_PLAYBACK_RECON'] = '0'
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT'] = '0'
    } else {
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT'] = '1'
        $psi.EnvironmentVariables['MLVAPP_GPU_PLAYBACK_RECON'] = '1'
        $psi.EnvironmentVariables['MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT'] = '1'
    }

    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = [Diagnostics.Process]::Start($psi)
    $oTask = $p.StandardOutput.ReadToEndAsync()
    $eTask = $p.StandardError.ReadToEndAsync()
    $timedOut = -not $p.WaitForExit($LegTimeoutMs)
    if ($timedOut) {
        try { $p.Kill() } catch {}
    }
    $p.WaitForExit()
    $sw.Stop()
    [void]$oTask.Wait(2000)
    [void]$eTask.Wait(2000)

    $summaryLine = ''
    $gpuSumLine = ''
    $reconSumLine = ''
    $laLastLine = ''
    $fsLost = 0

    if (Test-Path -LiteralPath $LogFile) {
        $fs = [IO.File]::Open($LogFile, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
        try {
            if ($logBefore -gt 0 -and $logBefore -lt $fs.Length) {
                [void]$fs.Seek([int64]$logBefore, [IO.SeekOrigin]::Begin)
            }
            $sr = New-Object IO.StreamReader($fs)
            while (-not $sr.EndOfStream) {
                $ln = $sr.ReadLine()
                if ($ln -match 'playback_smoke\.summary ') { $summaryLine = $ln }
                elseif ($ln -match 'playback_smoke\.gpu_summary ') { $gpuSumLine = $ln }
                elseif ($ln -match 'playback_smoke\.debayered16_recon_reuse_summary ') { $reconSumLine = $ln }
                elseif ($ln -match 'look_assist\.applied|look_assist\.fallback|look_assist\.safety') { $laLastLine = $ln }
                if ($ln -match 'fullscreen_lost=([1-9]\d*)') { $fsLost = [int]$Matches[1] }
            }
        } finally {
            $fs.Close()
        }
    }

    $pngBytes = if (Test-Path -LiteralPath $PngPath) { [int64](Get-Item -LiteralPath $PngPath).Length } else { [int64]0 }
    $fps = To-DoubleOrZero (Get-Kv $summaryLine 'presented_fps')
    $pf = To-IntOrZero (Get-Kv $summaryLine 'presented_frames')
    $avgWorkMs = To-DoubleOrZero (Get-Kv $summaryLine 'avg_render_work_ms')
    $gpuNr = To-IntOrZero (Get-Kv $gpuSumLine 'gpu_texture_no_readback_frames')
    $gpuRb = To-IntOrZero (Get-Kv $gpuSumLine 'gpu_texture_readback_frames')
    $amazeRoute = Get-Kv $gpuSumLine 'gpu_amaze_route'
    if ([string]::IsNullOrEmpty($amazeRoute)) {
        $amazeRoute = Get-Kv $gpuSumLine 'amaze_route'
    }
    $reconConsumed = To-IntOrZero (Get-Kv $reconSumLine 'debayered16_recon_consumed_frames')
    $reconOwn = To-IntOrZero (Get-Kv $reconSumLine 'debayered16_recon_own_recon_frames')
    $honourRefusal = Get-Kv $reconSumLine 'honour_scale_refusal_last'

    $launchOk = (-not $timedOut) -and ($p.ExitCode -eq 0) -and ($pngBytes -ge 20000) -and ($pf -gt 0)
    if (-not $launchOk) {
        $script:consecFail++
    } else {
        $script:consecFail = 0
    }

    return [PSCustomObject]@{
        name = $LegId
        clip = $ClipPath
        clip_base = [IO.Path]::GetFileNameWithoutExtension($ClipPath)
        mode = $Mode
        scale = $Scale
        debayer = $Debayer
        flavor = $Flavor
        exit_code = $p.ExitCode
        timed_out = $timedOut
        wall_ms = [Math]::Round($sw.Elapsed.TotalMilliseconds, 0)
        png_path = $PngPath
        png_bytes = $pngBytes
        presented_fps = [Math]::Round($fps, 3)
        presented_frames = $pf
        avg_render_work_ms = [Math]::Round($avgWorkMs, 3)
        gpu_nr = $gpuNr
        gpu_rb = $gpuRb
        amaze_route = $amazeRoute
        fullscreen_lost = $fsLost
        recon_consumed = $reconConsumed
        recon_own = $reconOwn
        honour_scale_refusal_last = $honourRefusal
        look_assist_line = $laLastLine
        launch_ok = $launchOk
        passed = $launchOk
        fail_reason = $(if ($launchOk) { '' } else { "exit=$($p.ExitCode) timed_out=$timedOut png=${pngBytes}B pf=$pf" })
    }
}

function Evaluate-PerfGate([PSCustomObject]$Row, [hashtable]$Gate) {
    $reasons = New-Object Collections.Generic.List[string]
    if (-not $Row.launch_ok) { $reasons.Add($Row.fail_reason) }
    if ($Gate.ContainsKey('min_fps') -and $Row.presented_fps -lt $Gate.min_fps) {
        $reasons.Add("fps $($Row.presented_fps) < $($Gate.min_fps)")
    }
    if ($Gate.ContainsKey('max_work_ms') -and $Row.avg_render_work_ms -gt $Gate.max_work_ms) {
        $reasons.Add("avg_render_work_ms $($Row.avg_render_work_ms) > $($Gate.max_work_ms)")
    }
    if ($Gate.ContainsKey('require_gpu_nr') -and $Gate.require_gpu_nr) {
        if ($Row.gpu_rb -gt 0) { $reasons.Add("GPU_RB=$($Row.gpu_rb) > 0") }
        if ($Row.presented_frames -gt 0 -and ($Row.gpu_nr / [double]$Row.presented_frames) -lt 0.98) {
            $reasons.Add("GPU_NR=$($Row.gpu_nr)/$($Row.presented_frames) < 98%")
        }
    }
    if ($Gate.ContainsKey('require_fs_ok') -and $Gate.require_fs_ok -and $Row.fullscreen_lost -gt 0) {
        $reasons.Add("fullscreen_lost=$($Row.fullscreen_lost)")
    }
    if ($Gate.ContainsKey('require_cpu_recon') -and $Gate.require_cpu_recon) {
        if ($Row.presented_frames -gt 0 -and ($Row.recon_consumed / [double]$Row.presented_frames) -lt 0.95) {
            $reasons.Add("recon_consumed=$($Row.recon_consumed)/$($Row.presented_frames) < 95%")
        }
        if ($Row.recon_own -gt 2) {
            $reasons.Add("recon_own=$($Row.recon_own) > 2")
        }
    }
    if ($Gate.ContainsKey('require_amaze_route') -and -not [string]::IsNullOrEmpty($Row.amaze_route)) {
        if ($Row.amaze_route -ne $Gate.require_amaze_route) {
            $reasons.Add("amaze_route=$($Row.amaze_route) != $($Gate.require_amaze_route)")
        }
    }
    $Row.passed = ($reasons.Count -eq 0)
    $Row.fail_reason = ($reasons -join '; ')
}

function Save-Results {
    $payload = [PSCustomObject]@{
        schema_version = 1
        generated_utc = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
        exe_path = $exeFull
        suite = $Suite
        quick = [bool]$Quick
        full = [bool]$Full
        perf_legs = $perfResults
        flavor_legs = $flavorResults
    }
    $payload | ConvertTo-Json -Depth 6 | Set-Content -Path $resultsJsonPath -Encoding UTF8
    $allRows = @() + $perfResults + $flavorResults
    if ($allRows.Count -gt 0) {
        $allRows | Export-Csv -Path $resultsCsvPath -NoTypeInformation -Encoding UTF8
    }
}

Write-ProgressLog "START run-um-auto-smoke Suite=$Suite Quick=$Quick Full=$Full Exe=$exeFull OutDir=$OutDir"

# --- SUITE A: PLAYBACK PERFORMANCE GATE ---
if ($Suite -in @('All', 'Perf')) {
    if ([string]::IsNullOrWhiteSpace($resolvedPerfClip)) {
        throw "Suite '$Suite' requires -PerfClip (or perf_clip in -ManifestJson)."
    }

    $perfPlan = @(
        @{ Id = 'GPU_WIN_S1'; Clip = $resolvedPerfClip; Mode = 'GPU_WIN'; Scale = 1; Debayer = 'amaze'; Gate = @{ min_fps = 22.5; max_work_ms = 5.0; require_gpu_nr = $true } },
        @{ Id = 'GPU_WIN_S4'; Clip = $resolvedPerfClip; Mode = 'GPU_WIN'; Scale = 4; Debayer = 'amaze'; Gate = @{ min_fps = 22.5; max_work_ms = 5.0; require_gpu_nr = $true } },
        @{ Id = 'GPU_FS_S1';  Clip = $resolvedPerfClip; Mode = 'GPU_FS';  Scale = 1; Debayer = 'amaze'; Gate = @{ min_fps = 22.5; max_work_ms = 5.0; require_gpu_nr = $true; require_fs_ok = $true } },
        @{ Id = 'CPU_S4_AMAZE'; Clip = $resolvedPerfClip; Mode = 'CPU_WIN'; Scale = 4; Debayer = 'amaze'; Gate = @{ min_fps = 20.0; require_cpu_recon = $true } }
    )
    if (-not $Quick) {
        $perfPlan += @(
            @{ Id = 'GPU_WIN_S2';   Clip = $resolvedPerfClip; Mode = 'GPU_WIN'; Scale = 2; Debayer = 'amaze'; Gate = @{ min_fps = 22.5; max_work_ms = 5.0; require_gpu_nr = $true } },
            @{ Id = 'CPU_S2_AMAZE'; Clip = $resolvedPerfClip; Mode = 'CPU_WIN'; Scale = 2; Debayer = 'amaze'; Gate = @{ require_cpu_recon = $true } }
        )
    }
    if (-not [string]::IsNullOrWhiteSpace($resolvedPerf60pClip) -and (Test-Path -LiteralPath $resolvedPerf60pClip)) {
        $perfPlan += @{ Id = 'GPU_60P_S1'; Clip = $resolvedPerf60pClip; Mode = 'GPU_WIN'; Scale = 1; Debayer = 'amaze'; Gate = @{ min_fps = 58.0; require_gpu_nr = $true; require_amaze_route = 'slot' } }
    }

    $idx = 0
    foreach ($leg in $perfPlan) {
        $idx++
        $pngPath = Join-Path $pngDir ("perf-{0}.png" -f $leg.Id)
        $row = Invoke-MlvSmokeLeg -LegId $leg.Id -ClipPath $leg.Clip -PngPath $pngPath `
            -Mode $leg.Mode -Scale $leg.Scale -Debayer $leg.Debayer `
            -UseLookAssist $false -Flavor '' -LegSeconds $Seconds -LegSettleMs 1500
        Evaluate-PerfGate -Row $row -Gate $leg.Gate
        $perfResults += $row
        Save-Results

        Write-ProgressLog ("PERF {0}/{1} {2} PASS={3} EXIT={4} FPS={5} PF={6} WORK={7}ms GPU_NR={8} GPU_RB={9} RECON={10} PNG={11}B {12}" -f `
            $idx, $perfPlan.Count, $leg.Id, $row.passed, $row.exit_code, $row.presented_fps, $row.presented_frames, `
            $row.avg_render_work_ms, $row.gpu_nr, $row.gpu_rb, $row.recon_consumed, $row.png_bytes, $row.fail_reason)

        if (-not $script:preflightDone) {
            $script:preflightDone = $true
            if (-not $row.launch_ok) {
                throw "PREFLIGHT_ABORT: Clip-1 preflight leg $($leg.Id) failed ($($row.fail_reason))"
            }
        }
        if ($script:consecFail -ge 2) {
            throw "FAIL_FAST: 2 consecutive failed legs in Perf suite"
        }
    }
}

# --- SUITE B: MULTI-FLAVOR LOOK ASSIST MATRIX ---
if ($Suite -in @('All', 'Flavors')) {
    if ($flavorEntries.Count -eq 0) {
        throw "Suite '$Suite' requires -FlavorClips (or flavor_clips in -ManifestJson)."
    }

    $totalLegs = $flavorEntries.Count * $Flavors.Count
    $legNum = 0
    foreach ($entry in $flavorEntries) {
        $clipPath = Resolve-ClipPath $entry.file
        $clipBase = [IO.Path]::GetFileNameWithoutExtension($clipPath)
        foreach ($flav in $Flavors) {
            $legNum++
            $legId = "{0}-{1}" -f $clipBase, $flav
            $pngPath = Join-Path $pngDir ("{0}-{1}.png" -f $clipBase, $flav)
            $row = Invoke-MlvSmokeLeg -LegId $legId -ClipPath $clipPath -PngPath $pngPath `
                -Mode 'GPU_WIN' -Scale 1 -Debayer 'amaze' `
                -UseLookAssist $true -Flavor $flav -LegSeconds $Seconds -LegSettleMs $SettleMs
            $row | Add-Member -NotePropertyName 'scene_type' -NotePropertyValue $entry.scene_type -Force
            $flavorResults += $row
            Save-Results

            Write-ProgressLog ("FLAVOR {0}/{1} {2} ({3}) EXIT={4} WALL={5}ms PNG={6}B FPS={7} PF={8} GPU_NR={9} GPU_RB={10}" -f `
                $legNum, $totalLegs, $legId, $entry.scene_type, $row.exit_code, $row.wall_ms, $row.png_bytes, `
                $row.presented_fps, $row.presented_frames, $row.gpu_nr, $row.gpu_rb)

            if (-not $script:preflightDone) {
                $script:preflightDone = $true
                if (-not $row.launch_ok) {
                    throw "PREFLIGHT_ABORT: Clip-1 preflight leg $legId failed ($($row.fail_reason))"
                }
            }
            if ($script:consecFail -ge 2) {
                throw "FAIL_FAST: 2 consecutive failed legs in Flavors suite"
            }
        }
    }
}

Save-Results

$overallExit = 0
if (-not $SkipAnalyze -and (Test-Path -LiteralPath $AnalyzerScript)) {
    $py = Get-Command python -ErrorAction SilentlyContinue
    if (-not $py) { $py = Get-Command python3 -ErrorAction SilentlyContinue }
    if ($py) {
        Write-ProgressLog "ANALYZE running $($py.Source) $AnalyzerScript"
        & $py.Source $AnalyzerScript --png-dir $pngDir --out-dir $OutDir --results-json $resultsJsonPath
        $overallExit = $LASTEXITCODE
        Write-ProgressLog "ANALYZE_DONE exit=$overallExit report=$(Join-Path $OutDir 'report.json') gallery=$(Join-Path $OutDir 'gallery.html')"
    } else {
        Write-ProgressLog "ANALYZE_SKIPPED python not found in PATH"
    }
}

# Also reflect any perf gate failures in exit code even when -SkipAnalyze is used
foreach ($r in $perfResults) {
    if (-not $r.passed) { $overallExit = 1 }
}

Write-ProgressLog "COMPLETE run-um-auto-smoke EXIT=$overallExit"
exit $overallExit
