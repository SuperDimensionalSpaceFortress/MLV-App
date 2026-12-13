# OpenGL Dual ISO reconstruction parity

Run on a Windows desktop with a hardware OpenGL 4.3 compatibility context,
Qt 6.10.2 and matching MinGW. The probe reads back the actual GL_R16 result
and compares every pixel, including borders, against the scalar CPU oracle.
It checks both unfiltered output and the reduced ISO period notch using
the engine's own CPU filter. This executable is separate from playback.

From the repository root, use a fresh output directory for every run.

```powershell
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
$dir = Join-Path $root ('.claude-state/profiling/recon-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $dir | Out-Null
$env:QT_OPENGL = 'desktop'
$env:PATH = "C:\Qt\6.10.2\mingw_64\bin;C:\Qt\Tools\mingw1310_64\bin;$dir\release;$env:PATH"
$env:QT_FORCE_STDERR_LOGGING = '1'
$env:MLVAPP_DISABLE_AVX2 = '1'
$env:OMP_NUM_THREADS = '1'
$env:ORACLE_DUMP_REDUCED_NOTCH = '1'
Set-Location $dir
gcc "$root/tools/gpu/oracle/oracle_main.c" "-I$root/src/mlv" "-I$root/src/mlv/llrawproc" "-I$root/src/debayer" "-I$root/src/debug" -O2 -fopenmp -DSTDOUT_SILENT -DORACLE_REAL_DEMOSAIC -msse2 -mfpmath=sse -std=gnu11 -static -o oracle.exe -lpthread -lm
if ($LASTEXITCODE) { throw 'oracle build' }
foreach ($phase in '1100','0110','0011','1001') {
    $env:ORACLE_IS_BRIGHT = $phase
    New-Item -ItemType Directory -Path $phase | Out-Null
    .\oracle.exe 640 480 $phase
    if ($LASTEXITCODE) { throw $phase }
}
$env:ORACLE_IS_BRIGHT = '1100'
foreach ($case in 'clipped','iso1600') {
    New-Item -ItemType Directory -Path $case | Out-Null
    .\oracle.exe --case $case $case
    if ($LASTEXITCODE) { throw $case }
}
qmake "$root/tools/gpu/gl-recon-parity/gl-recon-parity.pro"
if ($LASTEXITCODE) { throw 'qmake' }
mingw32-make -f Makefile.Release -j4
if ($LASTEXITCODE) { throw 'probe build' }
.\release\gl-recon-parity.exe 1100 0110 0011 1001 clipped iso1600
if ($LASTEXITCODE) { throw 'parity' }
```

Require the intentionally invalid kernel to be refused with its diagnostic preserved,
12 rows, the intended hardware renderer and zero samples beyond
one 16-bit output level. The tolerance allows final quantization roundoff.
As a negative control, change the first sample of a **copy** of the 1100
out_notch.u16 reference to zero. The probe should exit 1 and report one
border violation. Keep the original reference intact.

The reconstruction comparison covers undithered mean23 with full resolution
and alias map enabled and chroma smoothing off. The probe also compares
AMaZE batches of 1, 4 and 6 tiles on the same GPU for both Bayer SSBO and
R16 image input. Require six exact rows including the partial final batch.
It checks rejection of a mipmapped single-level input and buffer lifetime
across context unbind and reinitialization. CPU versus GPU AMaZE parity,
dithered output and playback performance need separate measurements.
