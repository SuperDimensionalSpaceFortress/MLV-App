# Resolve-RepoPython.ps1 - the one place tracked PowerShell picks its Python 3 (PY-ALIAS-SITES-SYS-EXECUTABLE-1).
#
# Why: when `py` is only the app-execution alias %LOCALAPPDATA%\Microsoft\WindowsApps\py.exe, EVERY launch through it makes the Windows
# service AppXSvc keep about 1.44 MiB for good (AppXDeploymentServer/Operational event 603). Starting the runtime itself costs nothing.
#
# Dot-source this file (it defines functions and runs nothing), then:
#   $rp = Resolve-RepoPython
#   & $rp.Exe @($rp.Lead) script.py <args>
# The rule: the HIGHEST %LOCALAPPDATA%\Python\pythoncore-3.<N>-64\python.exe, which is the runtime `py -3` picks. Not counted: a runtime
# below 3.10 (the floor of these tools; a caller's own chain may still find a newer python), an empty python.exe, a LOCALAPPDATA that is
# not rooted or is on a network drive (a listing there can outlast a caller's deadline), and Python\bin\python3.exe, a shim that sometimes
# hands the interpreter an invalid stdin handle. With no such runtime (hosted CI, other hosts) the answer is `py -3`, as before.
# Properties:
#   Exe       the program to launch: the runtime's full path, or 'py'
#   Lead      the arguments that go before the caller's own: none, or '-3'
#   Fallback  $true when no runtime was found. A caller that used to prefer python.exe over py keeps doing so in this case.
#   Path      the full path of the program, or '' when the fallback's py.exe is not on PATH either
# The guard tools/repo_hygiene/test_py_alias_launch_sites.py refuses a new py launch anywhere else.

function Get-RepoPythonDriveType([string]$Path) { return [string][IO.DriveInfo]::new($Path.Substring(0, 1)).DriveType }

function Resolve-RepoPython {
    $localAppData = [string]$env:LOCALAPPDATA
    if ($localAppData -match '^[A-Za-z]:[\\/]' -and (Get-RepoPythonDriveType $localAppData) -ne 'Network') {
        $best = $null
        $bestMinor = 9
        $runtimeDirs = @()
        try { $runtimeDirs = @([IO.Directory]::GetDirectories([IO.Path]::Combine($localAppData, 'Python'))) } catch { $runtimeDirs = @() }
        foreach ($dir in $runtimeDirs) {
            $m = [regex]::Match([IO.Path]::GetFileName($dir), '^pythoncore-3\.([0-9]{1,4})-64$')
            if (-not $m.Success) { continue }
            $minor = [int]$m.Groups[1].Value
            $candidate = [IO.FileInfo]::new([IO.Path]::Combine($dir, 'python.exe'))
            if ($minor -gt $bestMinor -and $candidate.Exists -and $candidate.Length -gt 0) { $best = $candidate.FullName; $bestMinor = $minor }
        }
        if ($null -ne $best) {
            return [pscustomobject]@{ Exe = $best; Lead = @(); Fallback = $false; Path = $best }
        }
    }
    $launcher = Get-Command -Name 'py.exe' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    $launcherPath = if ($null -ne $launcher) { [string]$launcher.Source } else { '' }
    return [pscustomobject]@{ Exe = 'py'; Lead = @('-3'); Fallback = $true; Path = $launcherPath }
}

# The interpreter's own path, for a caller that needs python.exe itself. The fallback asks the launcher once; the answer is the last line
# that names a file, because a sitecustomize may print first. '' when there is no Python 3.
function Get-RepoPythonPath {
    $rp = Resolve-RepoPython
    if (-not $rp.Fallback) { return $rp.Path }
    if (-not $rp.Path) { return '' }
    $lead = @($rp.Lead)
    try { $lines = @(& $rp.Path @lead -c 'import sys; print(chr(10) + sys.executable)' 2>$null) } catch { return '' }
    return [string]($lines | ForEach-Object { ([string]$_).Trim() } | Where-Object { $_ -and [IO.File]::Exists($_) } | Select-Object -Last 1)
}
