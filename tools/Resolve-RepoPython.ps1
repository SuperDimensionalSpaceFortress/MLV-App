# Resolve-RepoPython.ps1 - the one place tracked PowerShell picks its Python 3 (PY-ALIAS-SITES-SYS-EXECUTABLE-1).
#
# Why: when `py` is only the app-execution alias %LOCALAPPDATA%\Microsoft\WindowsApps\py.exe, EVERY launch through it makes the Windows
# service AppXSvc keep about 1.44 MiB for good (AppXDeploymentServer/Operational event 603). Starting the runtime itself costs nothing.
#
# Dot-source this file (it defines functions and runs nothing), then:
#   $rp = Resolve-RepoPython
#   & $rp.Exe @($rp.Lead) script.py <args>
# The rule: the HIGHEST %LOCALAPPDATA%\Python\pythoncore-3.<N>-64\python.exe, which is the runtime `py -3` picks. Not counted: a runtime
# below 3.10 (the floor of these tools; a caller's own chain may still find a newer python), a python.exe that is not a whole x64 program
# whose own version resource says python.exe 3.<N> (an empty, cut-off or foreign file, or a DLL) or that has no python3<N>.dll beside it, or
# an empty one (its content is not looked at), anything on a drive that is not a fixed local one or behind a link at any level of the path
# (a read there can outlast a caller's deadline), a runtime that cannot be read or that disappears meanwhile, and Python\bin\python3.exe, a
# shim that sometimes hands the interpreter an invalid stdin handle. Packages are not looked at.
# Limit: a program that can write to this user's profile can swap a folder for a link between the check and the use, or python.exe itself.
# With no such runtime (hosted CI, other hosts) the answer is `py -3`, as before.
# Properties:
#   Exe       the program to launch: the runtime's full path, or 'py'
#   Lead      the arguments that go before the caller's own: none, or '-3'
#   Fallback  $true when no runtime was found. A caller that used to prefer python.exe over py keeps doing so in this case.
#   Path      the full path of the program, or '' when the fallback's py.exe is not on PATH either
# The guard tools/repo_hygiene/test_py_alias_launch_sites.py refuses a new py launch anywhere else.

function Get-RepoPythonDriveType([string]$Path) { return [string][IO.DriveInfo]::new($Path.Substring(0, 1)).DriveType }

# $true when no component of a local path, from below the drive root down to the path itself, is a link. Each component is looked at before
# anything under it is read, so a redirected folder is never entered. A component that cannot be read throws.
function Test-RepoPythonPlain([string]$Path) {
    $at = $Path.Substring(0, 2) + '\'
    foreach ($part in ($Path.Substring(3) -split '[\\/]+')) {
        if ($part -eq '') { continue }
        if ($part -eq '.' -or $part -eq '..') { return $false }
        $at = [IO.Path]::Combine($at, $part)
        if ([IO.File]::GetAttributes($at) -band [IO.FileAttributes]::ReparsePoint) { return $false }
    }
    return $true
}

# <N> of a whole x64 python.exe of version 3.<N>, read from the file without starting it; -1 for anything else.
function Get-RepoPythonMinor([string]$Exe) {
    if (-not [IO.File]::Exists($Exe)) { return -1 }
    $head = [byte[]]::new(4096)
    $file = [IO.File]::Open($Exe, 'Open', 'Read', 'ReadWrite, Delete')
    try { $read = $file.Read($head, 0, $head.Length); $size = $file.Length } finally { $file.Dispose() }
    if ($read -lt $head.Length -or [BitConverter]::ToUInt16($head, 0) -ne 0x5A4D) { return -1 }
    $pe = [BitConverter]::ToInt32($head, 0x3C)
    if ($pe -lt 64 -or $pe -gt 2048 -or [BitConverter]::ToUInt32($head, $pe) -ne 0x4550) { return -1 }
    # x64, and an executable image that is not a DLL
    if ([BitConverter]::ToUInt16($head, $pe + 4) -ne 0x8664 -or ([BitConverter]::ToUInt16($head, $pe + 22) -band 0x2002) -ne 2) { return -1 }
    # every section is inside the file, so the file is not cut off
    $at = $pe + 24 + [BitConverter]::ToUInt16($head, $pe + 20)
    for ($left = [BitConverter]::ToUInt16($head, $pe + 6); $left -gt 0; $left--) {
        if ($at + 40 -gt $head.Length) { return -1 }
        if ([long][BitConverter]::ToUInt32($head, $at + 16) + [BitConverter]::ToUInt32($head, $at + 20) -gt $size) { return -1 }
        $at += 40
    }
    $v = [Diagnostics.FileVersionInfo]::GetVersionInfo($Exe)
    if ($v.FileMajorPart -eq 3 -and $v.OriginalFilename -eq 'python.exe') { return $v.FileMinorPart }
    return -1
}

function Resolve-RepoPython {
    $localAppData = [string]$env:LOCALAPPDATA
    # a second colon is no profile path: combining C:\ with 'Z:' would lead to drive Z:
    if ($localAppData -match '^[A-Za-z]:[\\/][^:]*\z' -and (Get-RepoPythonDriveType $localAppData) -eq 'Fixed') {
        $best = $null
        $bestMinor = 9
        $runtimeDirs = @()
        $root = [IO.Path]::Combine($localAppData, 'Python')
        try { if (Test-RepoPythonPlain $root) { $runtimeDirs = @([IO.Directory]::GetDirectories($root)) } } catch { $runtimeDirs = @() }
        foreach ($dir in $runtimeDirs) {
            $m = [regex]::Match([IO.Path]::GetFileName($dir), '^pythoncore-3\.([0-9]{1,4})-64$')
            if (-not $m.Success) { continue }
            $minor = [int]$m.Groups[1].Value
            if ($minor -le $bestMinor) { continue }
            $candidate = [IO.Path]::Combine($dir, 'python.exe')
            $dll = [IO.Path]::Combine($dir, "python3$minor.dll")
            # a candidate that cannot be read, or that is gone by now, is no runtime; the next one still counts
            try {
                if ((Test-RepoPythonPlain $candidate) -and (Get-RepoPythonMinor $candidate) -eq $minor -and
                    (Test-RepoPythonPlain $dll) -and [IO.FileInfo]::new($dll).Length -gt 0) {
                    $best = [IO.Path]::GetFullPath($candidate)
                    $bestMinor = $minor
                }
            } catch { continue }
        }
        if ($null -ne $best) {
            return [pscustomobject]@{ Exe = $best; Lead = @(); Fallback = $false; Path = $best }
        }
    }
    $launcher = $null
    foreach ($name in 'py.exe', 'py.cmd', 'py.bat') {   # the launcher, or a wrapper that stands for it
        if ($null -eq $launcher) { $launcher = Get-Command -Name $name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1 }
    }
    $launcherPath = if ($null -ne $launcher) { [string]$launcher.Source } else { '' }
    return [pscustomobject]@{ Exe = 'py'; Lead = @('-3'); Fallback = $true; Path = $launcherPath }
}

# The interpreter's own path, for a caller that needs python.exe itself. The fallback asks the launcher once and takes only the line that
# carries this call's own random mark, because startup and exit hooks may print anything. The line goes out as bytes and the path as the hex of its
# UTF-8 bytes, because the encoding of a redirected output may be any (PYTHONIOENCODING) and may lack its characters. '' when there is no Python 3 or the launcher failed.
function Get-RepoPythonPath {
    $rp = Resolve-RepoPython
    if (-not $rp.Fallback) { return $rp.Path }
    if (-not $rp.Path) { return '' }
    $lead = @($rp.Lead)
    $mark = 'REPO_PYTHON_' + [guid]::NewGuid().ToString('N') + '='
    try { $lines = @(& $rp.Path @lead -c 'import sys; sys.stdout.buffer.write((chr(10) + sys.argv[1] + sys.executable.encode().hex() + chr(10)).encode())' $mark 2>$null) } catch { return '' }
    if ($LASTEXITCODE -ne 0) { return '' }
    foreach ($line in $lines) {
        $m = [regex]::Match([string]$line, "^$mark((?:[0-9a-f]{2})+)\s*$")
        if (-not $m.Success) { continue }
        $exe = [Text.Encoding]::UTF8.GetString([byte[]]@([regex]::Matches($m.Groups[1].Value, '..') | ForEach-Object { [Convert]::ToByte($_.Value, 16) }))
        if ([IO.File]::Exists($exe)) { return $exe }
    }
    return ''
}
