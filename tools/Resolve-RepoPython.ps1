# Resolve-RepoPython.ps1 - the one place tracked PowerShell picks its Python 3 (PY-ALIAS-SITES-SYS-EXECUTABLE-1).
#
# Why: when `py` is only the app-execution alias %LOCALAPPDATA%\Microsoft\WindowsApps\py.exe, EVERY launch through it makes the Windows
# service AppXSvc keep about 1.44 MiB for good (AppXDeploymentServer/Operational event 603). Starting the runtime itself costs nothing.
#
# Dot-source this file (it defines functions and runs nothing), then:
#   $rp = Resolve-RepoPython
#   & $rp.Exe @($rp.Lead) script.py <args>
# The rule: the HIGHEST %LOCALAPPDATA%\Python\pythoncore-3.<N>-64\python.exe, which is the runtime `py -3` picks. Not counted: a runtime
# below 3.10 (the floor of these tools; a caller's own chain may still find a newer python), a python.exe whose own version resource is not
# that 3.<N> (an empty, cut-off or foreign file), anything behind a link or on a network drive (a read there can outlast a caller's
# deadline), and Python\bin\python3.exe, a shim that sometimes hands the interpreter an invalid stdin handle. Packages are not looked at.
# With no such runtime (hosted CI, other hosts) the answer is `py -3`, as before.
# Properties:
#   Exe       the program to launch: the runtime's full path, or 'py'
#   Lead      the arguments that go before the caller's own: none, or '-3'
#   Fallback  $true when no runtime was found. A caller that used to prefer python.exe over py keeps doing so in this case.
#   Path      the full path of the program, or '' when the fallback's py.exe is not on PATH either
# The guard tools/repo_hygiene/test_py_alias_launch_sites.py refuses a new py launch anywhere else.

function Get-RepoPythonDriveType([string]$Path) { return [string][IO.DriveInfo]::new($Path.Substring(0, 1)).DriveType }

function Test-RepoPythonLink([string]$Dir) { return [bool]([IO.File]::GetAttributes($Dir) -band [IO.FileAttributes]::ReparsePoint) }

# <N> of a 3.<N> interpreter, read from the file without starting it; -1 for anything else.
function Get-RepoPythonMinor([string]$Exe) {
    if (-not [IO.File]::Exists($Exe)) { return -1 }
    $v = [Diagnostics.FileVersionInfo]::GetVersionInfo($Exe)
    if ($v.FileMajorPart -eq 3) { return $v.FileMinorPart }
    return -1
}

function Resolve-RepoPython {
    $localAppData = [string]$env:LOCALAPPDATA
    if ($localAppData -match '^[A-Za-z]:[\\/]' -and (Get-RepoPythonDriveType $localAppData) -ne 'Network') {
        $best = $null
        $bestMinor = 9
        $runtimeDirs = @()
        $root = [IO.Path]::Combine($localAppData, 'Python')
        try { if (-not (Test-RepoPythonLink $root)) { $runtimeDirs = @([IO.Directory]::GetDirectories($root)) } } catch { $runtimeDirs = @() }
        foreach ($dir in $runtimeDirs) {
            $m = [regex]::Match([IO.Path]::GetFileName($dir), '^pythoncore-3\.([0-9]{1,4})-64$')
            if (-not $m.Success) { continue }
            $minor = [int]$m.Groups[1].Value
            if ($minor -le $bestMinor -or (Test-RepoPythonLink $dir)) { continue }
            $candidate = [IO.Path]::GetFullPath([IO.Path]::Combine($dir, 'python.exe'))
            if ((Get-RepoPythonMinor $candidate) -eq $minor) { $best = $candidate; $bestMinor = $minor }
        }
        if ($null -ne $best) {
            return [pscustomobject]@{ Exe = $best; Lead = @(); Fallback = $false; Path = $best }
        }
    }
    $launcher = Get-Command -Name 'py.exe' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    $launcherPath = if ($null -ne $launcher) { [string]$launcher.Source } else { '' }
    return [pscustomobject]@{ Exe = 'py'; Lead = @('-3'); Fallback = $true; Path = $launcherPath }
}

# The interpreter's own path, for a caller that needs python.exe itself. The fallback asks the launcher once and takes only the
# marked line, because startup and exit hooks may print too. '' when there is no Python 3.
function Get-RepoPythonPath {
    $rp = Resolve-RepoPython
    if (-not $rp.Fallback) { return $rp.Path }
    if (-not $rp.Path) { return '' }
    $lead = @($rp.Lead)
    try { $lines = @(& $rp.Path @lead -c 'import sys; print(chr(10) + sys.argv[1] + sys.executable)' 'REPO_PYTHON=' 2>$null) } catch { return '' }
    foreach ($line in $lines) {
        $m = [regex]::Match([string]$line, '^REPO_PYTHON=(.+?)\s*$')
        if ($m.Success -and [IO.File]::Exists($m.Groups[1].Value)) { return $m.Groups[1].Value }
    }
    return ''
}
