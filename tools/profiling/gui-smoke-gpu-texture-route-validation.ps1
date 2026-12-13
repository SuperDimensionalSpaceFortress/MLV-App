# CUDA-S4-TEXTURE-ROUTE-CLAMP-1: the GPU recon texture-present route (CUDA
# reconstruction straight to a GL texture, no per-frame CPU readback) is only
# wired for playbackScaleFactor == 1. MainWindow::effectivePlaybackScaleFactorForRequest()
# clamps the effective playback scale to 1 at that single policy source
# whenever the route would otherwise be armed, so a launch that requests the
# route (in GL-window mode -- this rig has no separate CPU-only-viewport
# switch, so requesting the route at all is the GL-window-mode signal) must
# never see any non-texture-no-readback fallback frame in
# playback_smoke.gpu_summary.

function Get-GuiSmokeGpuTextureRouteObjectPropertyValue {
    param(
        [object]$Object,
        [string]$Name
    )
    if ($null -eq $Object) { return $null }
    $property = $Object.PSObject.Properties[$Name]
    # Both PowerShell pipeline enumeration and [string] casts can turn a
    # singleton collection into an apparently valid numeric field.
    if ($property -and $property.Value -is [System.Collections.IEnumerable] -and $property.Value -isnot [string]) {
        return 'invalid_collection'
    }
    if ($property) { return $property.Value }
    $null
}

# Mirrors the C++ *_requested_by_environment() truthiness check in
# MainWindow.cpp: the value is trimmed FIRST (MainWindow.cpp:2362-2378), and
# only then is empty, "0", or "false" (case-insensitive) treated as "not
# requested". A whitespace-padded "0" or "false" must be treated exactly as
# its untrimmed form is in C++.
function Test-GuiSmokeEnvironmentPairTruthy {
    param($Env, [string]$Key)
    if ($null -eq $Env -or -not $Env.Contains($Key)) { return $false }
    $value = ([string]$Env[$Key]).Trim()
    return -not [string]::IsNullOrEmpty($value) -and
        $value -ne "0" -and
        $value.ToLowerInvariant() -ne "false"
}

# Resolves the single value the child process actually sees for one
# environment key: an explicit launch-env override (run-release-gui-smoke.ps1
# -ExtraEnvironment, folded into $launchEnv) wins outright; otherwise, if
# run-release-gui-smoke.ps1 clears the key for this run, it is unset;
# otherwise the ambient value inherited from the parent shell passes through
# unchanged, because System.Diagnostics.ProcessStartInfo.EnvironmentVariables
# is seeded from the parent process environment and run-release-gui-smoke.ps1
# does not clear MLVAPP_GPU_PLAYBACK_RECON or
# MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT for any run
# (run-release-gui-smoke.ps1:845-890 -- neither name appears in
# $experimentalEnvironment or any other clear list).
function Get-GuiSmokeEffectiveEnvironmentPair {
    param($LaunchEnv, $ClearedEnvironment, $AmbientEnvironment, [string]$Key)
    $effective = [ordered]@{}
    if ($LaunchEnv -and $LaunchEnv.Contains($Key)) {
        $effective[$Key] = $LaunchEnv[$Key]
    }
    elseif ($ClearedEnvironment -and ($ClearedEnvironment -contains $Key)) {
        # Explicitly cleared for this run: stays unset regardless of ambient.
    }
    elseif ($AmbientEnvironment -and $AmbientEnvironment.Contains($Key)) {
        $effective[$Key] = $AmbientEnvironment[$Key]
    }
    $effective
}

function Test-GuiSmokeExplicitOpenGlReconBackend {
    param($LaunchEnv, $ClearedEnvironment = @(), $AmbientEnvironment = $null)
    $backendKey = "MLVAPP_GPU_PLAYBACK_RECON_BACKEND"
    $backend = Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv $LaunchEnv `
        -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment -Key $backendKey
    if (-not $backend.Contains($backendKey) -or ([string]$backend[$backendKey]).Trim() -ne 'opengl') {
        return $false
    }
    $managedKey = "MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED"
    $managed = Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv $LaunchEnv `
        -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment -Key $managedKey
    return -not $managed.Contains($managedKey) -or ([string]$managed[$managedKey]).Trim() -in @('', '0', 'false', 'off', 'no')
}

function Get-GuiSmokeGlProbeSourceFailure {
    param($LaunchEnv, $ActiveProbes)
    if (-not (Test-GuiSmokeExplicitOpenGlReconBackend -LaunchEnv $LaunchEnv)) { return }
    foreach ($probe in $ActiveProbes) {
        $source = if ($null -ne $probe) { $probe.PSObject.Properties['source'] }
        if ($null -eq $source -or $source.Value -isnot [string] -or
            $source.Value -cne 'gpu_window_gl_compute_r16_for_amaze_texture_probe') {
            return 'The active parity samples did not all come from the OpenGL compute route.'
        }
    }
}

function Test-GuiSmokeGpuReconTexturePresentRouteRequested {
    param($LaunchEnv, $ClearedEnvironment = @(), $AmbientEnvironment = $null)
    $reconKey = "MLVAPP_GPU_PLAYBACK_RECON"
    $texturePresentKey = "MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT"
    $effectiveRecon = Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv $LaunchEnv `
        -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment -Key $reconKey
    $effectiveTexturePresent = Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv $LaunchEnv `
        -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment -Key $texturePresentKey
    if (Test-GuiSmokeExplicitOpenGlReconBackend -LaunchEnv $LaunchEnv -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment) {
        foreach ($key in @($reconKey, $texturePresentKey)) {
            $flag = Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv $LaunchEnv `
                -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment -Key $key
            if ($flag.Contains($key) -and ([string]$flag[$key]).Trim() -in @('', '0', 'false', 'off')) {
                return $false
            }
        }
        foreach ($key in @("MLVAPP_EXPERIMENTAL_GPU_PROCESSING", "MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT")) {
            $flag = Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv $LaunchEnv `
                -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment -Key $key
            if ($flag.Contains($key) -and ([string]$flag[$key]).Trim() -notin @('1', 'true', 'yes', 'on')) {
                return $false
            }
        }
        return $true
    }
    return (Test-GuiSmokeEnvironmentPairTruthy -Env $effectiveRecon -Key $reconKey) -and
        (Test-GuiSmokeEnvironmentPairTruthy -Env $effectiveTexturePresent -Key $texturePresentKey)
}

# Returns a validation-failure string when the launch requested the GPU
# recon texture-present route but the run's playback_smoke.gpu_summary shows
# at least one frame that did not reach the no-readback gpu_texture_no_readback
# path -- every one of cpu_frames, gpu_preview_frames,
# gpu_recon_readback_frames, and gpu_texture_readback_frames counts against
# the route's contract (or the summary telemetry is missing outright);
# returns $null when the route was not requested, or was requested and every
# frame reached gpu_texture_no_readback.
function Set-GuiSmokeEffectivePreviewProcessing {
    param($Environment, [string]$PreviewProcessing, [string[]]$CliArguments = @())

    # QCommandLineParser uses the last occurrence, including pass-through options.
    # Value-taking GUI options consume the next token even if it looks
    # like another option. Keep in sync with runGuiSmokePlayback in main.cpp.
    $valueOptions = @('-r', '--r', '--receipt', '--drop-frame-mode', '--settle-ms',
        '--settle-cpu-percent', '--settle-cpu-stable-ms', '--settle-cpu-max-ms',
        '--screenshot-output', '--window-screenshot-output', '--contact-sheet-dir',
        '--contact-sheet-frames', '--contact-sheet-seek-dir', '--contact-sheet-seek-frames',
        '--visual-capture-dir', '--scope', '--playback-debayer', '--playback-processing',
        '--gpu-bilinear-debayer', '--gpu-amaze-debayer', '--display-prefer', '--stage-log')
    for ($i = 0; $i -lt $CliArguments.Count; $i++) {
        $arg = $CliArguments[$i]
        if ($arg -ceq '--') { break }
        if ($arg -cmatch '(?s)^--gpu-preview-processing=(.*)\z') {
            $PreviewProcessing = $Matches[1].Trim()
        } elseif ($arg -ceq '--gpu-preview-processing' -and $i + 1 -lt $CliArguments.Count) {
            $PreviewProcessing = $CliArguments[++$i].Trim()
        } elseif ($arg -cin $valueOptions) {
            ++$i
        }
    }

    # The application's explicit processing opt-out still blocks OpenGL
    # reconstruction when the CLI selects GPU preview or standalone AMaZE.
    if ($PreviewProcessing -eq 'cpu') {
        $Environment['MLVAPP_EXPERIMENTAL_GPU_PROCESSING'] = '0'
    }
}

function Select-GuiSmokeSessionRecords {
    param($Lines, [string]$Record, [string]$Session)
    if ($Session -cnotmatch '^[0-9]+$') { return }
    $pattern = '^\s*(?:\[[0-9T:Z.+-]+\]\s+\[INFO\]\s+\[0x[0-9a-fA-F]+\]\s+)?playback_smoke\.' + [regex]::Escape($Record) + '\s+session=' + $Session + '(?:\s|$)'
    $Lines | Where-Object { $_ -cmatch $pattern }
}

function Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure {
    param($LaunchEnv, $ClearedEnvironment = @(), $GpuSummary, $AmbientEnvironment = $null, $PlaybackSummary)

    if (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested `
            -LaunchEnv $LaunchEnv -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment)) {
        return $null
    }
    if ($null -eq $GpuSummary) {
        return "gpu_texture_route_readback_regression: the launch requested the GPU recon " +
               "texture-present route (MLVAPP_GPU_PLAYBACK_RECON + " +
               "MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT) but no " +
               "playback_smoke.gpu_summary telemetry was logged."
    }

    $fallbackCounters = @('cpu_frames', 'gpu_preview_frames', 'gpu_recon_readback_frames', 'gpu_texture_readback_frames')
    $glRequested = Test-GuiSmokeExplicitOpenGlReconBackend -LaunchEnv $LaunchEnv `
        -ClearedEnvironment $ClearedEnvironment -AmbientEnvironment $AmbientEnvironment
    $totalFallback = [decimal]0
    $breakdown = @()
    foreach ($name in $fallbackCounters) {
        $value = Get-GuiSmokeGpuTextureRouteObjectPropertyValue $GpuSummary $name
        $read = Get-GuiSmokeExactCounter -Value $value -Min 0
        if (-not $read.ok) {
            return "gpu_texture_route_readback_regression: invalid $name ($($read.reason))."
        }
        $count = $read.value
        if ($count -gt 0) {
            $totalFallback += $count
            $breakdown += "$name=$count"
        }
    }
    if ($totalFallback -gt 0) {
        return "gpu_texture_route_readback_regression: $totalFallback frame(s) did not reach " +
               "gpu_texture_no_readback ($($breakdown -join ', ')) while the GPU recon " +
               "texture-present no-readback route was requested in GL-window mode; every " +
               "frame must reach gpu_texture_no_readback."
    }
    $noReadback = Get-GuiSmokeExactCounter -Min 0 -Value (
        Get-GuiSmokeGpuTextureRouteObjectPropertyValue $GpuSummary 'gpu_texture_no_readback_frames')
    if (-not $noReadback.ok) {
        return "gpu_texture_route_readback_regression: invalid gpu_texture_no_readback_frames ($($noReadback.reason))."
    }
    if (-not $noReadback.present -or $noReadback.value -eq 0) {
        return "gpu_texture_route_readback_regression: requested route has no gpu_texture_no_readback frames."
    }
    if ($glRequested) {
        foreach ($name in $fallbackCounters) {
            if ($null -eq (Get-GuiSmokeGpuTextureRouteObjectPropertyValue $GpuSummary $name)) {
                return "gpu_texture_route_readback_regression: OpenGL proof is missing $name."
            }
        }
        $opengl = Get-GuiSmokeExactCounter -Min 0 -Value (
            Get-GuiSmokeGpuTextureRouteObjectPropertyValue $GpuSummary 'opengl_recon_no_readback_frames')
        if (-not $opengl.ok -or -not $opengl.present -or $opengl.value -ne $noReadback.value) {
            return "gpu_texture_route_readback_regression: submitted frames lack the OpenGL reconstruction handoff."
        }
        $swaps = Get-GuiSmokeExactCounter -Min 0 -Value (
            Get-GuiSmokeGpuTextureRouteObjectPropertyValue $GpuSummary 'opengl_recon_new_frame_swaps')
        if (-not $swaps.ok -or -not $swaps.present -or $swaps.value -lt 2 -or $swaps.value -gt $opengl.value) {
            return "gpu_texture_route_readback_regression: OpenGL proof needs at least two confirmed new frame swaps within its submission count."
        }
        $session = [string](Get-GuiSmokeGpuTextureRouteObjectPropertyValue $PlaybackSummary 'session')
        if ($session -cnotmatch '^[0-9]+$' -or $session -cne [string](Get-GuiSmokeGpuTextureRouteObjectPropertyValue $GpuSummary 'session')) {
            return 'gpu_texture_route_readback_regression: OpenGL proof must match the playback session.'
        }
        $drops = Get-GuiSmokeExactCounter -Min 0 -Value (
            Get-GuiSmokeGpuTextureRouteObjectPropertyValue $PlaybackSummary 'present_nothing_drops')
        if (-not $drops.ok -or -not $drops.present -or $drops.value -ne 0) {
            return 'gpu_texture_route_readback_regression: OpenGL proof requires zero present_nothing_drops.'
        }
        $failed = Get-GuiSmokeExactCounter -Min 0 -Value (
            Get-GuiSmokeGpuTextureRouteObjectPropertyValue $GpuSummary 'opengl_present_failed')
        if (-not $failed.ok -or -not $failed.present -or $failed.value -ne 0) {
            return 'gpu_texture_route_readback_regression: OpenGL proof requires opengl_present_failed=0.'
        }
    }
    return $null
}
