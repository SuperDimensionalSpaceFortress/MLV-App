$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
. (Join-Path $PSScriptRoot 'gui-smoke-gpu-texture-route-validation.ps1')
. (Join-Path $PSScriptRoot 'gui-smoke-length-gate.ps1')

function Assert-True([bool]$Condition, [string]$Message) {
    if (-not $Condition) { throw $Message }
}

function New-GpuSummary([hashtable]$Overrides = @{}) {
    $summary = [pscustomobject]@{
        session                     = 1L
        cpu_frames                  = 0L
        gpu_preview_frames          = 0L
        gpu_recon_readback_frames   = 0L
        gpu_texture_readback_frames = 0L
        gpu_texture_no_readback_frames = 0L
    }
    foreach ($key in $Overrides.Keys) { $summary.$key = $Overrides[$key] }
    $summary
}

function New-LaunchEnv([hashtable]$Overrides = @{}) {
    $env = [ordered]@{}
    foreach ($key in $Overrides.Keys) { $env[$key] = $Overrides[$key] }
    $env
}

# Exercise the release runner's actual environment decision without launching the app.
$runner = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'run-release-gui-smoke.ps1') -Raw
$begin = $runner.IndexOf('$validationKey = "MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT"')
$end = $runner.IndexOf('$glOutputProof = ', $begin)
Assert-True ($begin -ge 0 -and $end -gt $begin) 'Missing validation flag selection in release runner.'
$selection = [scriptblock]::Create($runner.Substring($begin, $end - $begin) + "`n" + '$glOutputValidationRequested')
$effectiveGpuRouteEnvironment = [ordered]@{}
Assert-True (-not (& $selection)) 'Missing flag must leave output validation disabled.'
foreach ($value in @('', '0', 'no', 'trueish', 'true', 'on', '01', '1x', '+1', '2', '1 1', ' 1 ', '1', "`t1`r`n")) {
    $effectiveGpuRouteEnvironment['MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT'] = $value
    Assert-True ((& $selection) -eq ($value -in @(' 1 ', '1', "`t1`r`n"))) "Bad output validation decision for '$value'."
}

# --- Test-GuiSmokeEnvironmentPairTruthy -------------------------------------

Assert-True (-not (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv) -Key 'MLVAPP_GPU_PLAYBACK_RECON')) `
    'An unset key must not be truthy.'
Assert-True (-not (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = '0' }) -Key 'MLVAPP_GPU_PLAYBACK_RECON')) `
    '"0" must not be truthy.'
Assert-True (-not (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = 'FALSE' }) -Key 'MLVAPP_GPU_PLAYBACK_RECON')) `
    '"FALSE" (any case) must not be truthy.'
Assert-True (-not (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = '  ' }) -Key 'MLVAPP_GPU_PLAYBACK_RECON')) `
    'Whitespace-only must not be truthy.'
Assert-True (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = '1' }) -Key 'MLVAPP_GPU_PLAYBACK_RECON') `
    '"1" must be truthy.'
Assert-True (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = 'cuda' }) -Key 'MLVAPP_GPU_PLAYBACK_RECON') `
    'A non-empty, non-"0"/"false" value must be truthy.'

# sol minor / fable minor 2: mirror C++'s trim-before-compare exactly
# (MainWindow.cpp:2362-2378) -- a padded "0" or "false" must trim down to the
# falsy literal, and a padded genuine value must still read truthy.
Assert-True (-not (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = ' 0 ' }) -Key 'MLVAPP_GPU_PLAYBACK_RECON')) `
    '" 0 " must not be truthy (C++ trims before comparing to "0").'
Assert-True (-not (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = ' false ' }) -Key 'MLVAPP_GPU_PLAYBACK_RECON')) `
    '" false " must not be truthy (C++ trims before the case-insensitive "false" compare).'
Assert-True (-not (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = "`t FALSE `n" }) -Key 'MLVAPP_GPU_PLAYBACK_RECON')) `
    'Tab/newline-padded "FALSE" must not be truthy.'
Assert-True (Test-GuiSmokeEnvironmentPairTruthy -Env (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = ' 1 ' }) -Key 'MLVAPP_GPU_PLAYBACK_RECON') `
    '" 1 " must be truthy (trims down to the genuine value "1").'

# --- Get-GuiSmokeEffectiveEnvironmentPair -----------------------------------
# fable minor 1: the route-requested decision must use the effective child
# environment (launch-env overrides plus inherited ambient values that
# run-release-gui-smoke.ps1 does not clear, ~:845-890), not only the
# launch-env overrides.

Assert-True (-not (Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv (New-LaunchEnv) `
    -ClearedEnvironment @() -AmbientEnvironment @{} -Key 'MLVAPP_GPU_PLAYBACK_RECON').Contains('MLVAPP_GPU_PLAYBACK_RECON')) `
    'No launch-env override, no ambient value: key stays unset.'

$ambientOnlyEffective = Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv (New-LaunchEnv) `
    -ClearedEnvironment @() -AmbientEnvironment @{ MLVAPP_GPU_PLAYBACK_RECON = '1' } -Key 'MLVAPP_GPU_PLAYBACK_RECON'
Assert-True ($ambientOnlyEffective['MLVAPP_GPU_PLAYBACK_RECON'] -eq '1') `
    'An ambient value not overridden or cleared must pass through as the effective value.'

$overrideWinsEffective = Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON = '0' }) `
    -ClearedEnvironment @() -AmbientEnvironment @{ MLVAPP_GPU_PLAYBACK_RECON = '1' } -Key 'MLVAPP_GPU_PLAYBACK_RECON'
Assert-True ($overrideWinsEffective['MLVAPP_GPU_PLAYBACK_RECON'] -eq '0') `
    'An explicit launch-env override must win over the ambient value.'

Assert-True (-not (Get-GuiSmokeEffectiveEnvironmentPair -LaunchEnv (New-LaunchEnv) `
    -ClearedEnvironment @('MLVAPP_GPU_PLAYBACK_RECON') `
    -AmbientEnvironment @{ MLVAPP_GPU_PLAYBACK_RECON = '1' } -Key 'MLVAPP_GPU_PLAYBACK_RECON').Contains('MLVAPP_GPU_PLAYBACK_RECON')) `
    'A key that run-release-gui-smoke.ps1 clears for this run must stay unset even with an ambient value present.'

# --- Test-GuiSmokeGpuReconTexturePresentRouteRequested ----------------------

Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv))) `
    'Neither flag set: route not requested.'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON = '1'
}))) 'Recon alone (no texture-present flag): route not requested.'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT = '1'
}))) 'Texture-present alone (no recon flag): route not requested.'
Assert-True (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON = '1'
    MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT = '1'
})) 'Both flags set: route requested.'

Assert-True (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl'
})) 'Explicit OpenGL enables compute even with both older flags unset.'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl'
    MLVAPP_GPU_PLAYBACK_RECON = 'OFF'
}))) 'An explicit off overrides the OpenGL default.'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl'
    MLVAPP_EXPERIMENTAL_GPU_PROCESSING = '0'
}))) 'An explicit processing opt-out prevents the OpenGL texture route.'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl'
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED = '1'
}))) 'A managed environment hint does not enable compute.'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl'
    MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT = '0'
}))) 'Refuse the route when the GL window is explicitly disabled.'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl'
    MLVAPP_EXPERIMENTAL_GPU_PROCESSING = 'trueish'
}))) 'Use the same strict true values as the application.'
$emptyComputeSummary = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv (New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl' }) `
    -GpuSummary ([pscustomobject]@{session = 7})
Assert-True ($emptyComputeSummary -match 'no gpu_texture_no_readback frames') `
    'A summary without a positive no-readback frame count cannot establish compute playback.'
$glEnv = New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl' }
$forcedGlEnv = New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl'
    MLVAPP_EXPERIMENTAL_GPU_PROCESSING = '0'
}
Set-GuiSmokeEffectivePreviewProcessing -Environment $forcedGlEnv -PreviewProcessing 'gpu'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv $forcedGlEnv)) `
    'GPU preview CLI selection preserves an explicit OpenGL reconstruction processing opt-out.'
$forcedGlEnv.MLVAPP_EXPERIMENTAL_GPU_PROCESSING = '1'
Set-GuiSmokeEffectivePreviewProcessing -Environment $forcedGlEnv -PreviewProcessing 'cpu'
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv $forcedGlEnv)) `
    'CPU preview CLI selection disables the OpenGL route.'

foreach ($bad in '0.4', '-1', '9223372036854775808', $true) {
    $invalidFallback = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv `
        -GpuSummary (New-GpuSummary @{ gpu_texture_no_readback_frames=1L; cpu_frames=$bad })
    Assert-True ($invalidFallback -match 'invalid cpu_frames') 'Malformed counts must not count as zero fallback.'
}
$fractionalNoReadback = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv `
    -GpuSummary (New-GpuSummary @{ gpu_texture_no_readback_frames='0.8' })
Assert-True ($fractionalNoReadback -match 'invalid gpu_texture_no_readback_frames') `
    'A fractional no-readback count cannot establish presentation.'

$cudaOnly = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv `
    -GpuSummary (New-GpuSummary @{ gpu_texture_no_readback_frames = 240 })
Assert-True ($cudaOnly -match 'lack the OpenGL reconstruction handoff') `
    'A CUDA frame count cannot count as OpenGL evidence.'
$missingCounters = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv `
    -GpuSummary ([pscustomobject]@{session=7; gpu_texture_no_readback_frames=1; opengl_recon_no_readback_frames=1})
Assert-True ($missingCounters -match 'missing cpu_frames') 'Partial OpenGL evidence must fail closed.'
$computeSummary = New-GpuSummary @{ gpu_texture_no_readback_frames=5L }
$computeSummary | Add-Member -NotePropertyName opengl_recon_no_readback_frames -NotePropertyValue (5L)
Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary) -match 'confirmed new frame swaps') `
    'Successful submissions without confirmed swaps do not prove playback.'
$computeSummary | Add-Member -NotePropertyName opengl_recon_new_frame_swaps -NotePropertyValue (1L)
Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary) -match 'confirmed new frame swaps') `
    'One displayed frame cannot prove playback.'
$computeSummary.opengl_recon_new_frame_swaps = 6L
Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary) -match 'confirmed new frame swaps') `
    'More confirmed frames than submissions cannot establish valid playback.'
$computeSummary.opengl_recon_new_frame_swaps = 3L
$ambientGl = New-LaunchEnv @{ MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'opengl' }
foreach ($cli in @(@('--gpu-preview-processing=cpu','--windowed'), @('--gpu-preview-processing','CPU'))) {
    $ambientGl.MLVAPP_EXPERIMENTAL_GPU_PROCESSING = '1'
    Set-GuiSmokeEffectivePreviewProcessing -Environment $ambientGl -PreviewProcessing 'gpu' -CliArguments $cli
    Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv $ambientGl)) 'Honor the final CPU option.'
}
foreach ($cli in @(@('--display-prefer','--gpu-preview-processing=cpu'),
                   @('--display-prefer','--gpu-preview-processing','cpu'),
                   @('--screenshot-output','--gpu-preview-processing=cpu'))) {
    $ambientGl.MLVAPP_EXPERIMENTAL_GPU_PROCESSING = '1'
    Set-GuiSmokeEffectivePreviewProcessing -Environment $ambientGl -PreviewProcessing 'gpu' -CliArguments $cli
    Assert-True (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv $ambientGl) 'A value is not a CPU option.'
}
$lines = @('[2026-12-13T19:58:04.268Z] [INFO] [0x4dcc] playback_smoke.gpu_summary session=7 marker=right',
           'trace text="prefix playback_smoke.gpu_summary session=7 marker=wrong"',
           'other text="prefix playback_smoke.gl_probe session=7 marker=wrong"',
           'playback_smoke.gpu_summary session=70 marker=wrong',
           'playback_smoke.gl_probe session=8 marker=wrong')
$selected = @(Select-GuiSmokeSessionRecords -Lines $lines -Record 'gpu_summary' -Session '7')
Assert-True ($selected.Count -eq 1 -and $selected[0] -match 'right') 'Require the exact playback session.'
Assert-True (@(Select-GuiSmokeSessionRecords -Lines $lines -Record 'gl_probe' -Session '7').Count -eq 0) 'Ignore unrelated probes.'
foreach ($ambiguous in @(
    'playback_smoke.gl_probe session=7 session=8 active=1',
    'playback_smoke.gl_probe session=7 source=gpu_window_cuda_texture_probe source=gpu_window_gl_compute_r16_for_amaze_texture_probe',
    'playback_smoke.gpu_summary session=7 cpu_frames=31 CPU_FRAMES=0',
    'playback_smoke.summary session=7 presented_frames=0 presented_frames=12'
)) {
    $rejected = $false
    try { $null = Convert-PlaybackLogLineToObject $ambiguous }
    catch { $rejected = $_.Exception.Message -like 'Duplicate playback proof field*' }
    Assert-True $rejected 'Ambiguous evidence must fail before route validation.'
}
$quoted = Convert-PlaybackLogLineToObject 'playback_smoke.gl_probe session=7 status="ok session=8" source=good (path session=9:35)'
Assert-True ($quoted.session -eq 7) 'Quoted text and Qt locations are not proof fields.'
$goodProbe = Convert-PlaybackLogLineToObject 'playback_smoke.gl_probe session=7 active=1 source=gpu_window_gl_compute_r16_for_amaze_texture_probe'
$cudaProbe = Convert-PlaybackLogLineToObject 'playback_smoke.gl_probe session=7 active=1 source=gpu_window_cuda_texture_probe'
$missingProbe = Convert-PlaybackLogLineToObject 'playback_smoke.gl_probe session=7 active=1'
Assert-True ($null -eq (Get-GuiSmokeGlProbeSourceFailure $glEnv @($goodProbe))) 'Accept real GL compute probes.'
foreach ($badProbe in $cudaProbe, $missingProbe, ([pscustomobject]@{source=@($goodProbe.source)})) {
    Assert-True ((Get-GuiSmokeGlProbeSourceFailure $glEnv @($goodProbe,$badProbe)) -match 'OpenGL compute route') 'One foreign or malformed source invalidates GL parity.'
}
$cudaEnv = New-LaunchEnv @{MLVAPP_GPU_PLAYBACK_RECON_BACKEND='cuda'}
Assert-True ($null -eq (Get-GuiSmokeGlProbeSourceFailure $cudaEnv @($cudaProbe))) 'The GL source rule must not block CUDA.'
$primary = [pscustomobject]@{session=7; present_nothing_drops=0}
$computeSummary | Add-Member -Force -NotePropertyName session -NotePropertyValue 8
Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary -PlaybackSummary $primary) -match 'session') 'Reject mixed sessions.'
$computeSummary.session = 7
foreach ($drops in 1, -1, 'missing', $null) {
    $primary.present_nothing_drops = $drops
    Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary -PlaybackSummary $primary) -match 'present_nothing_drops') 'Refused frames cannot count as coalesced.'
}
$primary.present_nothing_drops = 0
foreach ($failed in 1, 'missing', $null, -1) {
    $computeSummary | Add-Member -Force -NotePropertyName opengl_present_failed -NotePropertyValue $failed
    Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary -PlaybackSummary $primary) -match 'opengl_present_failed') 'A failed draw or missing failure signal is not healthy coalescing.'
}
$computeSummary.opengl_present_failed = @(0)
Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary -PlaybackSummary $primary) -match 'opengl_present_failed') 'A singleton array is not a scalar counter.'
$computeSummary.opengl_present_failed = 0
$proof = Convert-PlaybackLogLineToObject 'playback_smoke.gpu_summary session=7 cpu_frames=0 gpu_preview_frames=0 gpu_recon_readback_frames=0 gpu_texture_readback_frames=0 gpu_texture_no_readback_frames=3 opengl_recon_no_readback_frames=3 opengl_recon_new_frame_swaps=2 opengl_present_failed=1 (C:/build (dev)/ opengl_present_failed=0 archive/MainWindow.cpp:38818)'
Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $proof -PlaybackSummary $primary) -match 'opengl_present_failed') 'A Qt source location cannot overwrite a failure.'
$proof = Convert-PlaybackLogLineToObject 'playback_smoke.summary session=7 label="FPS (live)" present_nothing_drops=1 (C:/build/ present_nothing_drops=0 src/file.cpp:1)'
Assert-True ($proof.present_nothing_drops -eq 1) 'Preserve quoted parentheses before a real count.'
# Exercise the standalone comparator's real parser in a child scope. It
# ships independently and reads the same raw line as the playback gate.
$line = 'playback_smoke.summary session=7 label="FPS (live)" presented_frames=480 source_advanced=479 (C:/build (dev)/ presented_frames=500 source_advanced=480 archive/MainWindow.cpp:38527)'
$historical = 'playback_smoke.gpu_summary session=7 cpu_frames=0 gpu_preview_frames=0 gpu_recon_readback_frames=0 gpu_texture_readback_frames=1 gpu_texture_no_readback_frames=3 (C:/build 29227/ gpu_texture_readback_frames=0 archive/MainWindow.cpp:%2)'
$visual = 'playback_smoke.visual_state session=7 gpu_preview_processing_reject_reason=transform (upside down) enabled look_assist_flavor=none (C:/build/MainWindow.cpp:1745)'
Assert-True ((Convert-PlaybackLogLineToObject $historical).gpu_texture_readback_frames -eq 1) 'Historical source paths cannot erase readback.'
Assert-True ((Convert-PlaybackLogLineToObject $visual).look_assist_flavor -ceq 'none') 'A parenthesized rejection reason is not a location.'
$summary = Convert-PlaybackLogLineToObject $line
Assert-True ($summary.presented_frames -eq 480 -and $summary.source_advanced -eq 479) 'A location cannot manufacture extra footage.'
& {
    $scriptPath = Join-Path $PSScriptRoot 'compare-release-gui-smoke-ab.ps1'
    $tokens = $null
    $errors = $null
    $tree = [System.Management.Automation.Language.Parser]::ParseFile($scriptPath, [ref]$tokens, [ref]$errors)
    $parser = $tree.Find({param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Convert-PlaybackLogLineToObject'}, $false)
    Assert-True ($errors.Count -eq 0 -and $null -ne $parser) 'Cannot verify the A/B parser.'
    $comparison = & $parser.Body.GetScriptBlock() -Line $line
    Assert-True ((& $parser.Body.GetScriptBlock() -Line $historical).gpu_texture_readback_frames -eq 1) 'A/B must keep historical readback.'
    Assert-True ((& $parser.Body.GetScriptBlock() -Line $visual).look_assist_flavor -ceq 'none') 'A/B must retain the Look Assist flavor.'
    Assert-True ($comparison.presented_frames -eq 480 -and $comparison.source_advanced -eq 479) 'The comparator must see the same footage.'
}
$ambientGl.MLVAPP_EXPERIMENTAL_GPU_PROCESSING = '1'
Set-GuiSmokeEffectivePreviewProcessing -Environment $ambientGl -PreviewProcessing 'cpu' -CliArguments @("--gpu-preview-processing=`ngpu")
Assert-True (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv $ambientGl) 'Match the trimmed multiline option as Qt does.'
Assert-True ($null -eq (Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary -PlaybackSummary $primary)) 'Allow coalescing with zero refused frames.'
Assert-True ((Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $glEnv -GpuSummary $computeSummary) -match 'session') `
    'A missing primary summary cannot establish delivery.'
$managedWithCudaFlags = New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND='opengl'
    MLVAPP_GPU_PLAYBACK_RECON_BACKEND_GUI_MANAGED='1'
    MLVAPP_GPU_PLAYBACK_RECON='1'
    MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT='1'
}
Assert-True (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv $managedWithCudaFlags) `
    'A managed backend still allows the two legacy CUDA switches to request the gate.'

# Ambient-only route request: neither flag was passed via -ExtraEnvironment,
# but both are set in the ambient parent shell and neither is on the clear
# list -- run-release-gui-smoke.ps1 still arms the route in-app, so the
# validator must still see it as requested.
Assert-True (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv) `
    -ClearedEnvironment @() -AmbientEnvironment @{
        MLVAPP_GPU_PLAYBACK_RECON = '1'
        MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT = '1'
    }) 'Both flags ambient-only (uncleared, unoverridden): route requested.'

# A cleared ambient flag must not arm the route.
Assert-True (-not (Test-GuiSmokeGpuReconTexturePresentRouteRequested -LaunchEnv (New-LaunchEnv) `
    -ClearedEnvironment @('MLVAPP_GPU_PLAYBACK_RECON') -AmbientEnvironment @{
        MLVAPP_GPU_PLAYBACK_RECON = '1'
        MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT = '1'
    })) 'Recon flag cleared for this run: route not requested even with both ambient.'

# --- Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -------------------
# This is the GPU_S4 bachelor-job shape: MLVAPP_GPU_PLAYBACK_RECON=1,
# MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT=1, -ScaleFactor 4.

$routeRequestedEnv = New-LaunchEnv @{
    MLVAPP_GPU_PLAYBACK_RECON = '1'
    MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT = '1'
}

# Route not requested at all: never fails, regardless of what the (irrelevant)
# summary says.
Assert-True ($null -eq (Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv (New-LaunchEnv) -GpuSummary (New-GpuSummary @{ gpu_recon_readback_frames = 5L }))) `
    'Route not requested: must not fail even with recon-readback frames present.'
Assert-True ($null -eq (Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv (New-LaunchEnv) -GpuSummary $null)) `
    'Route not requested: must not fail even with no gpu_summary telemetry.'

# Route requested, every frame reached the no-readback texture path: passes.
Assert-True ($null -eq (Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv $routeRequestedEnv -GpuSummary (New-GpuSummary @{ gpu_texture_no_readback_frames = 10L }))) `
    'Route requested with zero fallback frames must pass.'

# Route requested, this is the exact regression the clamp exists to prevent:
# scale 4 silently rerouted every frame through gpu_recon_readback.
$regressed = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv $routeRequestedEnv -GpuSummary (New-GpuSummary @{ gpu_recon_readback_frames = 16L })
Assert-True ($null -ne $regressed) `
    'Route requested with 16 recon-readback frames must fail.'
Assert-True ($regressed -match '^gpu_texture_route_readback_regression:') `
    "Failure must carry the named token; observed: $regressed"
Assert-True ($regressed -match '16 frame\(s\)') `
    "Failure must report the offending frame count; observed: $regressed"

# Route requested, even a single fallback frame must fail -- "every frame".
$oneFrameRegressed = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv $routeRequestedEnv -GpuSummary (New-GpuSummary @{ gpu_recon_readback_frames = 1L })
Assert-True ($null -ne $oneFrameRegressed) `
    'Route requested with a single recon-readback frame must fail.'

# sol major: gpu_texture_readback_frames (the validation-mode CPU-readback
# counter, distinct from gpu_recon_readback_frames) must fail the run too --
# the contract is every frame reaches gpu_texture_no_readback, not just that
# gpu_recon_readback_frames is zero.
$textureReadbackRegressed = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv $routeRequestedEnv -GpuSummary (New-GpuSummary @{ gpu_texture_readback_frames = 1L })
Assert-True ($null -ne $textureReadbackRegressed) `
    'Route requested with gpu_recon_readback_frames=0 but gpu_texture_readback_frames=1 must fail.'
Assert-True ($textureReadbackRegressed -match 'gpu_texture_readback_frames=1') `
    "Failure must name the offending counter; observed: $textureReadbackRegressed"

# sol major (extended): gpu_preview_frames and cpu_frames are also
# non-texture-no-readback fallbacks and must fail the run.
$previewRegressed = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv $routeRequestedEnv -GpuSummary (New-GpuSummary @{ gpu_preview_frames = 3L })
Assert-True ($null -ne $previewRegressed) `
    'Route requested with gpu_preview_frames=3 (all other readback counters zero) must fail.'
$cpuRegressed = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv $routeRequestedEnv -GpuSummary (New-GpuSummary @{ cpu_frames = 2L })
Assert-True ($null -ne $cpuRegressed) `
    'Route requested with cpu_frames=2 (all other readback counters zero) must fail.'

# Route requested but no gpu_summary telemetry was logged at all: loud, named failure.
$missingSummary = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv $routeRequestedEnv -GpuSummary $null
Assert-True ($null -ne $missingSummary) `
    'Route requested with no gpu_summary telemetry must fail.'
Assert-True ($missingSummary -match '^gpu_texture_route_readback_regression:') `
    "Missing-telemetry failure must carry the named token; observed: $missingSummary"

# fable minor 1 end-to-end: ambient-only route request (no -ExtraEnvironment
# override) with a texture-readback fallback frame must still fail.
$ambientRouteFailure = Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure `
    -LaunchEnv (New-LaunchEnv) -ClearedEnvironment @() `
    -GpuSummary (New-GpuSummary @{ gpu_texture_readback_frames = 1L }) `
    -AmbientEnvironment @{
        MLVAPP_GPU_PLAYBACK_RECON = '1'
        MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT = '1'
    }
Assert-True ($null -ne $ambientRouteFailure) `
    'Ambient-only route request with a readback fallback frame must fail, not silently pass.'

Write-Host 'PASS: GUI smoke GPU texture-route scale-clamp validation tests'
