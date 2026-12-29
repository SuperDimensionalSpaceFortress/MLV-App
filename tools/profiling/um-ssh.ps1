# um-ssh.ps1
# Runs on the VM, or on any mesh host that has the fleet key. Executes a command on
# Ultra-Magnus over SSH with a passwordless key. The remote default shell is PowerShell
# (set by enable-openssh-admin.ps1), so -Command runs as PowerShell on the host.
#
# Key resolution (the first existing file wins; -ResolveKeyOnly prints it and exits 0):
#   1. -KeyPath, when given (never replaced: a missing -KeyPath fails)
#   2. <repo>\.claude-state\ssh\ultra-magnus_id   (the VIRTUAL-TEN VM key)
#   3. $env:MLV_UM_SSH_KEY
#   4. $env:USERPROFILE\.ssh\id_ed25519_fleet      (the mesh fleet key, e.g. PC-MINI3)
# With none present the call fails and names every candidate it tried.
#
# Usage:
#   .\um-ssh.ps1 -Command 'hostname; (Get-CimInstance Win32_VideoController).Name'
#   .\um-ssh.ps1 -Command 'powershell -File G:\Temp\mlv-gpu-profile\run-ultra-magnus-profile.ps1'

[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Command,
    [string]$HostName = 'Ultra-Magnus',
    [string]$User = 'obabalola',
    [int]$ConnectTimeout = 10,
    # Wall-clock bound for the whole call, including draining its output. At the bound the
    # ssh process tree is killed, the reason goes to stderr and a receipt, and the exit code
    # is 124. Default 3600 s: no tracked caller exists and the longest documented use is the
    # host profile bundle (duration not measured here); 1 h is a generous ceiling that still ends
    # a hang long before a 6 h task limit. A caller with a longer job passes a larger value.
    # The bound also covers key resolution and the known_hosts folder setup: reached before ssh starts, it
    # exits 124 with the reason on stderr only (no ssh process exists, so there is no tree to kill and no
    # receipt). After an ssh timeout the receipt write gets at most 2 s more, then exit 124 goes ahead.
    [ValidateRange(1, 86400)][int]$TimeoutSeconds = 3600,
    # Test seams: the ssh executable, the private key and the timeout receipt location.
    [string]$SshPath = 'ssh.exe',
    [string]$KeyPath = '',
    [string]$ReceiptPath = '',
    # Print the private key path that would be used and exit 0, before any ssh call.
    [switch]$ResolveKeyOnly
)
# Exit codes: ssh's own exit code passes through (255 = ssh failure); 124 = wall-clock timeout.
# stdin is closed (EOF) before ssh reads it, so an inherited stdin from a hidden scheduled task
# or a headless lane can never park the call (bus TRAPS airmypc 2026-10-16).
$repo = Split-Path (Split-Path $PSScriptRoot)   # tools\profiling -> repo root
$clock = [System.Diagnostics.Stopwatch]::StartNew()   # the bound covers key resolution too (adversary A3)
$budgetMs = [long]$TimeoutSeconds * 1000
function Format-UmSshOneLine([string]$Text) { $Text -replace '[\p{Cc}\u2028\u2029]', '?' }
# Re-read the clock after every bounded wait and before every step that could succeed or start ssh, so
# a budget computed earlier can never go stale (adversary r1 pass 3 A2).
function Test-UmSshExpired([long]$DeadlineMs = $budgetMs) { $clock.ElapsedMilliseconds -ge $DeadlineMs }
# A timeout before ssh starts reports on stderr only. It writes no receipt: no ssh process existed, and
# receipt I/O to a stalled UNC path would itself outlive the bound (adversary r1 pass 3 A3/A4).
function Exit-UmSshEarlyTimeout([string]$Where) {
    [Console]::Error.WriteLine((Format-UmSshOneLine "um-ssh TIMEOUT: wall-clock bound of $TimeoutSeconds s reached ($Where); no ssh process was started (host=$HostName)"))
    exit 124
}

# Key resolution. Only existence is tested, as a filesystem file (a provider path such as Env:X is
# never a key), and each check is bounded by what is left of -TimeoutSeconds (a stalled UNC stat
# cannot outlive it). Candidate paths are built by string concatenation, never Path.Combine (which
# throws on an illegal character under Windows PowerShell 5.1, adversary r2 A1) or a provider cmdlet,
# so a malformed USERPROFILE cannot throw before an earlier candidate is tried. A candidate is resolved
# as the base Test-Path resolved it (against the PowerShell location, ~ = home), on Windows PowerShell
# 5.1 and PowerShell 7 alike (adversary r1 pass 3 A1), and resolution itself never touches the disk.
# The session's path API is used only for a spelling that needs it: provider-qualified (FileSystem::x) or
# on a named PSDrive (Temp:\id). Every other spelling is resolved as a string and normalized by the
# one-argument GetFullPath: a UNC path, any single-letter drive path (X:\id, X:/id, X:id), a relative
# path (rel\id, .\id, \id) and a home path (~\id). The session API would look the drive up and auto-mount
# a letter that is not yet a PSDrive (a volume lookup a stalled share holds) before the bounded wait below
# (adversary r2 pass on 56023fc1 A1; for ~ on a home drive mapped later, r4 pass on beeba7e6 A1). No drive
# census is taken either: listing the session's drives can enumerate and auto-mount the same way (r3 pass
# on d0b41456 A1). A relative or ~ path is anchored to the PowerShell location (and its provider's Home),
# and a root-relative path (\id) to the root of the location's own PSDrive (Fleet:\ rooted at C:\keys ->
# C:\keys\id), all read from the current location only (HARDEN-1 pass on b0ceeff6 A1). A drive-relative
# path (C:rel\id) is anchored to that location when the location is on that same drive letter; under any
# other location (Temp:, HKLM:, D:\x) only the session knows that drive's own location, so the session API
# answers it, but on a worker thread under the same deadline, never inline (r4 pass on 6334f3a9 A1; a
# drive it would auto-mount on a stalled share ends the call with exit 124 instead of holding it). An
# abandoned lookup keeps running on its worker until it returns. A provider-qualified relative path is
# anchored to the PowerShell location, never returned relative (advisory A2).
# The key file is never read, copied or moved; only its full path reaches ssh -i.
# Normalization (GetFullPath) runs as a bounded task too, never inline: it expands an 8.3 name such as
# ID_RSA~1 through GetLongPathNameW, which touches the disk (r3 pass on f04f839c A1).
# Known limit (OPEN, card UM-SSH-SINGLE-LETTER-PSDRIVE-1): a caller-made single-letter PSDrive that
# shadows no native drive (New-PSDrive Q -Root C:\x) is not honoured; seeing it needs a drive lookup.
$existsMethod = [System.IO.File].GetMethod('Exists', [Type[]]@([string]))
$fullPathMethod = [System.IO.Path].GetMethod('GetFullPath', [Type[]]@([string]))
# The session API's lookup that also names the provider of the path, run on a worker thread: compiled with
# System.Linq.Expressions (its two out parameters fit no Func delegate), so no script block runs off the pipeline thread.
$sessionPathMethod = [System.Management.Automation.PathIntrinsics].GetMethod('GetUnresolvedProviderPathFromPSPath',
    [Type[]]@([string], [System.Management.Automation.ProviderInfo].MakeByRefType(), [System.Management.Automation.PSDriveInfo].MakeByRefType()))
function Invoke-UmSshSessionPath([string]$Path, [long]$DeadlineMs) {
    # The path the session gives $Path when its provider is FileSystem, '' for any other provider, waited for until
    # $DeadlineMs. Throws TimeoutException when the deadline came first, and the lookup's own error when it failed.
    # The provider is the one the lookup names, never guessed from the answer's text: 'Env:.\C:\x' answers 'C:\x',
    # which no longer equals what followed 'Env:' (key review on 00ddae27). No drive census is taken for it.
    $X = [System.Linq.Expressions.Expression]
    $provider = $X::Variable([System.Management.Automation.ProviderInfo], 'provider')
    $drive = $X::Variable([System.Management.Automation.PSDriveInfo], 'drive')
    $full = $X::Variable([string], 'full')
    $lookup = $X::Assign($full, $X::Call($X::Constant($ExecutionContext.SessionState.Path), $sessionPathMethod,
        [System.Linq.Expressions.Expression[]]@($X::Constant($Path), $provider, $drive)))
    $isFileSystem = $X::Call([string].GetMethod('Equals', [Type[]]@([string], [string], [System.StringComparison])),
        [System.Linq.Expressions.Expression[]]@($X::Property($provider, 'Name'), $X::Constant('FileSystem'), $X::Constant([System.StringComparison]::Ordinal)))
    $body = $X::Block([string], [System.Linq.Expressions.ParameterExpression[]]@($provider, $drive, $full),
        [System.Linq.Expressions.Expression[]]@($lookup, $X::Condition($isFileSystem, $full, $X::Constant(''))))
    $work = [System.Threading.Tasks.Task]::Run($X::Lambda([Func[string]], $body, [System.Linq.Expressions.ParameterExpression[]]@()).Compile())
    if (-not (Wait-UmSshTask $work 'session-path' $DeadlineMs)) { throw [System.TimeoutException]::new('session path lookup') }
    return [string]$work.Result
}
function Confine-UmSshToDrive([string]$Candidate, [string]$DriveRoot) {
    # A relative or root-relative candidate built from a PSDrive location. A PSDrive rooted below its volume
    # (UmReview: = C:\x\tools) cannot be left with '..': Test-Path refused 'UmReview:\..\f' and '\..\f', so the
    # string route must not reach C:\x\f (adversary r2 pass on 1920987d A1). Dot segments are folded by hand
    # (no filesystem call); outside the drive's root it is '' (not a path). A drive rooted at its volume has
    # nothing above it to refuse, so it is returned as built.
    # Every pattern in this script is matched case-sensitively (-cmatch, explicit ASCII classes) and ends with \z,
    # never $: a case-insensitive -match folds letters by the caller's culture (tr-TR: 'I' is not 'i'), and $ also
    # matches before a final line feed (pass on f88cd18d A1, A3).
    # Every string comparison on path text is ORDINAL ([string]::Equals with Ordinal, .Length, a char IndexOf, an Ordinal
    # StartsWith), never -eq, -ceq or -contains: those compare linguistically with the invariant culture, which ignores
    # code points such as U+00AD and U+200B, so a folder named only by one equalled '' and '..' + U+200D equalled '..'
    # (fable key on fcc4a5c3 B1, B2).
    if (-not $DriveRoot -or $DriveRoot -cmatch '^[A-Za-z]:[\\/]*\z' -or $DriveRoot -cmatch '^[\\/]{2}[^\\/]+[\\/][^\\/]+[\\/]*\z') { return $Candidate }
    $rootSegs = @($DriveRoot -split '[\\/]+' | Where-Object { $_.Length -gt 0 })
    $stack = [System.Collections.Generic.List[string]]::new()
    foreach ($seg in ($Candidate -split '[\\/]+')) {
        if ($seg.Length -eq 0 -or [string]::Equals($seg, '.', [System.StringComparison]::Ordinal)) { continue }
        if ([string]::Equals($seg, '..', [System.StringComparison]::Ordinal)) {
            if ($stack.Count -gt $rootSegs.Count) { $stack.RemoveAt($stack.Count - 1); continue }
            return ''
        }
        $stack.Add($seg)
    }
    if ($stack.Count -lt $rootSegs.Count) { return '' }
    for ($i = 0; $i -lt $rootSegs.Count; $i++) {
        if (-not [string]::Equals($stack[$i], $rootSegs[$i], [System.StringComparison]::OrdinalIgnoreCase)) { return '' }
    }
    $lead = if ($Candidate -cmatch '^[\\/]{2}') { '\\' } else { '' }
    return $lead + ($stack -join '\')
}
function Resolve-UmSshKeyPath([string]$Path, [long]$DeadlineMs = $budgetMs) {
    # An absolute filesystem spelling, not yet normalized, or '' when it is not a filesystem path. Throws
    # TimeoutException when a bounded session lookup ran out of time.
    if ($Path -cmatch '^[\\/]{2}' -or $Path -cmatch '^[A-Za-z]:[\\/]') { return $Path }
    # The current location only (its own drive, already in use; no other drive is looked up); '' when it is
    # not a filesystem location.
    $loc = $ExecutionContext.SessionState.Path.CurrentLocation
    $here = if ([string]::Equals($loc.Provider.Name, 'FileSystem', [System.StringComparison]::Ordinal)) { [string]$loc.ProviderPath } else { '' }
    if ($Path -cmatch '^[A-Za-z]:') {
        # Drive-relative: the location's PowerShell path names its drive (C:\x -> C, Temp:\ -> Temp).
        if ($here -and $loc.Path -cmatch '^([A-Za-z]):' -and [string]::Equals($Matches[1], $Path.Substring(0, 1), [System.StringComparison]::OrdinalIgnoreCase)) {
            return $here.TrimEnd('\', '/') + '\' + $Path.Substring(2)
        }
        # Another drive's own location: only the session knows it; asked on a bounded worker.
        $viaSession = Invoke-UmSshSessionPath $Path $DeadlineMs
        if ($viaSession -cmatch '^([\\/]{2}|[A-Za-z]:[\\/])') { return $viaSession }
        return ''
    }
    if ([string]::Equals($Path, '~', [System.StringComparison]::Ordinal) -or $Path -cmatch '^~[\\/]') {
        # Home, as Test-Path expanded it: the Home of the location's provider (FileSystem only).
        $homeDir = if ($here) { [string]$loc.Provider.Home } else { '' }
        if (-not $homeDir -or $homeDir.StartsWith('~', [System.StringComparison]::Ordinal)) { return '' }
        return Resolve-UmSshKeyPath ($homeDir.TrimEnd('\', '/') + '\' + $Path.Substring(1).TrimStart('\', '/')) $DeadlineMs
    }
    if ($Path -cnotmatch '::' -and $Path -cnotmatch '^[^\\/:]+:') {
        # Relative (rel\id, .\id): anchored to the location. Root-relative (\id): anchored to the root of the
        # location's own PSDrive (its Root property, a provider path), as Test-Path did.
        if (-not $here) { return '' }
        if ($Path -cmatch '^[\\/]') {
            $locDrive = $loc.Drive
            $root = if ($locDrive) { [string]$locDrive.Root } else { '' }
            if ($root -cmatch '^([\\/]{2}|[A-Za-z]:[\\/])') { return Confine-UmSshToDrive ($root.TrimEnd('\', '/') + $Path) $root }
            if ($here -cmatch '^([\\/]{2}[^\\/]+[\\/][^\\/]+|[A-Za-z]:)') { return $Matches[1] + $Path }
            return ''
        }
        $locDrive2 = $loc.Drive
        $locRoot = if ($locDrive2) { [string]$locDrive2.Root } else { '' }
        return Confine-UmSshToDrive ($here.TrimEnd('\', '/') + '\' + $Path) $locRoot
    }
    # Provider-qualified ('FileSystem::x') and named-PSDrive ('Temp:\x') spellings: only the session knows what
    # they mean, and its lookup can block on a stalled share, so it runs on the bounded worker too (adversary r2
    # pass on 1920987d A2). No drive census is taken to learn the provider (R3P1A1): the lookup itself names it, and
    # any provider but FileSystem answers '' (every spelling of Env:, Variable:, HKLM:, a caller-made drive, ...).
    # A provider-qualified spelling of any other provider ('Environment::x', 'Registry::x') is not a path at all:
    # the lookup would hand back its payload as if it were a file (pass on 443781c4 A1).
    # The provider name is compared as PowerShell looks providers up (ordinal, ignoring case), never through a
    # culture-folded -match: under tr-TR 'FILESYSTEM::' failed it (pass on f88cd18d A3).
    $providerName = if ($Path -cmatch '^([^\\/:]+(?:\\[^\\/:]+)?)::') { $Matches[1] } else { '' }
    $providerDirect = [string]::Equals($providerName, 'FileSystem', [System.StringComparison]::OrdinalIgnoreCase) -or
        [string]::Equals($providerName, 'Microsoft.PowerShell.Core\FileSystem', [System.StringComparison]::OrdinalIgnoreCase)
    if ($providerName -and -not $providerDirect) { return '' }
    $full = Invoke-UmSshSessionPath $Path $DeadlineMs
    if (-not $full) { return '' }
    if ($full -cmatch '^([\\/]{2}|[A-Za-z]:[\\/])') { return $full }
    if (-not $providerDirect) { return '' }
    # 'FileSystem::C:rel\id' comes back drive-relative: anchor it like a bare C:rel\id (r4 pass on beeba7e6 A3).
    if ($full -cmatch '^[A-Za-z]:') { return Resolve-UmSshKeyPath $full $DeadlineMs }
    # Provider-direct and relative ('FileSystem::rel\id', advisory A2): anchor it to the PowerShell location.
    $here = $ExecutionContext.SessionState.Path.CurrentFileSystemLocation.ProviderPath
    if ($full -cmatch '^[\\/]') {
        if ($here -cmatch '^([\\/]{2}[^\\/]+[\\/][^\\/]+|[A-Za-z]:)') { return $Matches[1] + $full }
        return ''
    }
    return $here.TrimEnd('\', '/') + '\' + $full
}
# Test seam (UM-SSH-FLEET-KEY-FALLBACK-HARDEN-1): MLV_UM_SSH_TEST_STALL='<stage>=<ms>[,...]' makes the bounded
# wait of that stage also wait for a <ms> delay, as a stalled share would. Stages: session-path, normalize,
# exists, temp-path, temp-dir, receipt. Four more stall work itself rather than the wait: receipt-cold (the writer's
# cold start), receipt-open (before the receipt writer creates its new file, on the worker), receipt-write (after that,
# before the bytes are written) and receipt-place (after the claim, before the file is moved into place). The variable
# is read only when the call binds -SshPath, the test seam every stall row passes: inherited by an ordinary call it
# changes nothing. No real share is ever needed to test a stall. Only ASCII digits are read ([0-9], not \d, which
# also matches other scripts' digits: b0ceeff6 A4).
$stallMs = @{}
if ($env:MLV_UM_SSH_TEST_STALL -and $PSBoundParameters.ContainsKey('SshPath')) {
    foreach ($pair in ($env:MLV_UM_SSH_TEST_STALL -split ',')) {
        if ($pair -cmatch '^\s*([a-z-]+)=([0-9]{1,7})\s*\z') { $stallMs[$Matches[1]] = [int]$Matches[2] }
    }
}
function Wait-UmSshTask([System.Threading.Tasks.Task]$Task, [string]$Stage, [long]$DeadlineMs = $budgetMs) {
    # Waits for work already started on a worker thread until $DeadlineMs on the call's clock: $true when it
    # finished in time, $false when the deadline came first. Throws when the work threw.
    $check = $Task
    if ($stallMs.ContainsKey($Stage)) {
        $check = [System.Threading.Tasks.Task]::WhenAll([System.Threading.Tasks.Task[]]@($Task, [System.Threading.Tasks.Task]::Delay($stallMs[$Stage])))
    }
    # Work that failed is reported as its error only while there is time left: a fault seen at or after the deadline is
    # the timeout (exit 124), never a not-found (exit 1) (adversary pass on 2cb846d9 A4).
    try { $done = Wait-UmSshTaskFor $check $DeadlineMs $Stage }
    catch { if (Test-UmSshExpired $DeadlineMs) { return $false }; throw }
    if (-not $done -or (Test-UmSshExpired $DeadlineMs)) { return $false }
    return $true
}
# The two places that block on the clock, as functions: the timing sweep (test_R8_B3) swaps them for a fake clock and
# drives every bounded wait across its deadline with no real sleep (catalogue TB-01). The wait's grant is read from the
# clock inside the very expression that blocks, so no step in between can make it stale (adversary pass on 2cb846d9 A1).
function Wait-UmSshTaskFor([System.Threading.Tasks.Task]$Task, [long]$DeadlineMs, [string]$Stage) {
    $Task.Wait([int][Math]::Min([int]::MaxValue, [Math]::Max(0, $DeadlineMs - $clock.ElapsedMilliseconds)))
}
function Start-UmSshSeamDelay([int]$Ms) { [System.Threading.Thread]::Sleep($Ms) }
function Invoke-UmSshBounded([Type]$FuncType, [string]$Arg, [System.Reflection.MethodInfo]$Method, [string]$Stage) {
    # Method(Arg) on a worker thread, bounded by what is left of -TimeoutSeconds: its result, or $null when
    # the bound ran out. Throws when Method throws.
    $work = [System.Threading.Tasks.Task]::Run([Delegate]::CreateDelegate($FuncType, $Arg, $Method))
    if (-not (Wait-UmSshTask $work $Stage)) { return $null }
    return $work.Result
}
function Test-UmSshKeyFile([string]$Path) {
    # The full path when it is an existing file, '' when it is not, $null when the bound ran out.
    try { $raw = Resolve-UmSshKeyPath $Path } catch [System.TimeoutException] { return $null } catch { return '' }
    if (-not $raw) { return '' }
    try { $full = Invoke-UmSshBounded ([Func[string]]) $raw $fullPathMethod 'normalize' } catch { return '' }
    if ($null -eq $full) { return $null }
    $exists = Invoke-UmSshBounded ([Func[bool]]) $full $existsMethod 'exists'
    if ($null -eq $exists) { return $null }
    if ($exists) { return $full }
    return ''
}
$tried = [System.Collections.Generic.List[string]]::new()
$key = $null
# An explicitly bound -KeyPath, even '' or $null, is never replaced by a fallback (adversary r2 A1).
$explicitKey = $PSBoundParameters.ContainsKey('KeyPath')
if ($explicitKey -and -not $KeyPath) { $tried.Add('-KeyPath (empty)') }
$candidates = if ($explicitKey) { @($KeyPath) } else {
    @(
        ($repo.TrimEnd('\', '/') + '\.claude-state\ssh\ultra-magnus_id'),
        $env:MLV_UM_SSH_KEY,
        $(if ($env:USERPROFILE) { $env:USERPROFILE.TrimEnd('\', '/') + '\.ssh\id_ed25519_fleet' })
    )
}
if (-not $explicitKey -and -not $env:MLV_UM_SSH_KEY) { $tried.Add('MLV_UM_SSH_KEY (unset)') }
if (-not $explicitKey -and -not $env:USERPROFILE) { $tried.Add('USERPROFILE\.ssh\id_ed25519_fleet (USERPROFILE unset)') }
foreach ($c in $candidates) {
    if (-not $c) { continue }
    $found = Test-UmSshKeyFile $c
    if ($null -eq $found) { Exit-UmSshEarlyTimeout "resolving the private key at $c" }
    if ($found) { $key = $found; break }
    $tried.Add($c)
}
# Written to stderr as one line (a throw's error view wraps long paths mid-name); exit 1 as the throw did.
if (-not $key) { [Console]::Error.WriteLine((Format-UmSshOneLine ("um-ssh: private key not found; tried: " + ($tried -join '; ')))); exit 1 }
if (Test-UmSshExpired) { Exit-UmSshEarlyTimeout 'after resolving the private key' }
if ($ResolveKeyOnly) { Write-Output $key; exit 0 }
# Computed only after the key is resolved: GetTempPath normalizes like GetFullPath (r3 pass on f04f839c A1
# sibling), and String-joined, since Join-Path looks the drive up and can auto-mount it (r3 sibling of A1).
# Both the temp-path read and the folder creation run as bounded tasks under -TimeoutSeconds: a TEMP on a
# stalled share ends the call with exit 124 instead of holding it (r4 pass on beeba7e6 A2, advisory A2).
$tempPathMethod = [System.IO.Path].GetMethod('GetTempPath', [Type[]]@())
$createDirMethod = [System.IO.Directory].GetMethod('CreateDirectory', [Type[]]@([string]))
$tempWork = [System.Threading.Tasks.Task]::Run([Delegate]::CreateDelegate([Func[string]], $tempPathMethod))
if (-not (Wait-UmSshTask $tempWork 'temp-path')) { Exit-UmSshEarlyTimeout 'reading the temp folder' }
$khDir = $tempWork.Result.TrimEnd('\', '/') + '\mlv-app-ultra-magnus-ssh'
try {
    $dirWork = [System.Threading.Tasks.Task]::Run([Delegate]::CreateDelegate([Func[System.IO.DirectoryInfo]], $khDir, $createDirMethod))
    $dirDone = Wait-UmSshTask $dirWork 'temp-dir'
} catch {
    # As New-Item -Force did: under a caller's -ErrorAction Stop the failure stops the call (adversary pass on 2cb846d9
    # A5); otherwise report it and go on (ssh then warns that it cannot record the host key).
    if ($ErrorActionPreference -eq [System.Management.Automation.ActionPreference]::Stop) { throw }
    $dirDone = $true
    [Console]::Error.WriteLine((Format-UmSshOneLine "um-ssh: could not create $khDir ($($_.Exception.GetBaseException().Message))"))
}
if (-not $dirDone) { Exit-UmSshEarlyTimeout "creating $khDir" }
$kh   = $khDir + '\known_hosts'

$sshArgs = @(
    '-i', $key,
    '-o', 'StrictHostKeyChecking=accept-new',
    '-o', ('UserKnownHostsFile="' + $kh + '"'),   # quoted: ssh splits this option's value on whitespace
    '-o', "ConnectTimeout=$ConnectTimeout",
    '-o', 'BatchMode=yes',
    '-o', 'ServerAliveInterval=15',   # MUT:alive-interval
    '-o', 'ServerAliveCountMax=3',    # MUT:alive-count
    "$User@$HostName", $Command
)

# Windows command-line quoting (CommandLineToArgvW rules) so $Command reaches ssh as ONE argv.
function ConvertTo-UmSshArg([string]$Value) {
    if ($Value.Length -gt 0 -and $Value -notmatch '[\s"]') { return $Value }
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.Append('"')
    $bs = 0
    foreach ($ch in $Value.ToCharArray()) {
        if ($ch -eq [char]92) { $bs++; continue }
        if ($ch -eq [char]34) { [void]$sb.Append([char]92, $bs * 2 + 1); [void]$sb.Append('"'); $bs = 0; continue }
        if ($bs -gt 0) { [void]$sb.Append([char]92, $bs); $bs = 0 }
        [void]$sb.Append($ch)
    }
    if ($bs -gt 0) { [void]$sb.Append([char]92, $bs * 2) }
    [void]$sb.Append('"')
    return $sb.ToString()
}

# Kill the ssh process and every descendant. taskkill /T walks the parent links; the plain
# Kill() is only the fallback for the root process.
function Stop-UmSshTree([System.Diagnostics.Process]$Proc) {
    & taskkill.exe /T /F /PID $Proc.Id *> $null   # MUT:tree-kill
    try { if (-not $Proc.HasExited) { $Proc.Kill() } } catch { }
    try { [void]$Proc.WaitForExit(5000) } catch { }
}

# The timeout receipt is written after the budget is spent, so it gets its own short deadline instead of
# none: past $receiptGraceMs the call says so on stderr and exits 124 without the receipt. A stalled receipt
# share can delay exit 124 by at most that (adversary r2 pass on 56023fc1 advisory A2; r3 A3, r4 advisory
# A2). The path is resolved as the key is (~, relative, root-relative and drive-relative spellings as
# Set-Content took them; another drive's location through the bounded session lookup, HARDEN-1 pass on
# b0ceeff6 A2). The write is ONE delegate on a worker thread that opens, writes and closes its file itself, so
# an open that returns after the grace still closes its own handle: no stream is left undisposed holding a
# file in a long-lived host (b0ceeff6 A3). A runspace cannot do this: the host waits for it at exit, which held
# exit 124 for the whole stall. The receipt name itself is never opened for writing: the record is written to a
# new file in the same folder and put in place in one step, so the name holds the older record, the new one or
# nothing, never an empty or cut one, even when the call ends half way (CI-FLAKE-UM-SSH-RECEIPT-EMPTY-READ-1).
# See New-UmSshReceiptJob for how a late writer is kept from replacing a newer receipt.
$receiptGraceMs = 2000
$casMethod = [System.Threading.Interlocked].GetMethod('CompareExchange', [Type[]]@([int].MakeByRefType(), [int], [int]))
$umSshNative = $null
function Get-UmSshNative {
    # The four kernel32 calls the receipt writer needs, as P/Invoke declarations emitted as IL (no source is
    # compiled), built once per run: in the warm-up, never a second time inside the grace.
    if ($script:umSshNative) { return $script:umSshNative }
    $assembly = [System.Reflection.Emit.AssemblyBuilder]::DefineDynamicAssembly([System.Reflection.AssemblyName]::new('UmSshNative'),
        [System.Reflection.Emit.AssemblyBuilderAccess]::Run)
    $type = $assembly.DefineDynamicModule('UmSshNative').DefineType('UmSshNative', [System.Reflection.TypeAttributes]'Public, Class')
    $dll = [System.Runtime.InteropServices.DllImportAttribute]
    $import = [System.Reflection.Emit.CustomAttributeBuilder]::new($dll.GetConstructor([Type[]]@([string])), [object[]]@('kernel32.dll'),
        [System.Reflection.FieldInfo[]]@($dll.GetField('SetLastError'), $dll.GetField('CharSet'), $dll.GetField('ExactSpelling')),
        [object[]]@($true, [System.Runtime.InteropServices.CharSet]::Unicode, $true))
    $handle = [Microsoft.Win32.SafeHandles.SafeFileHandle]
    $signatures = @(
        @('CreateFileW', $handle, [Type[]]@([string], [int], [int], [IntPtr], [int], [int], [IntPtr])),
        @('WriteFile', [bool], [Type[]]@($handle, [byte[]], [int], [byte[]], [IntPtr])),
        @('SetFileInformationByHandle', [bool], [Type[]]@($handle, [int], [byte[]], [int])),
        @('GetFileInformationByHandle', [bool], [Type[]]@($handle, [byte[]])))
    foreach ($s in $signatures) {
        $method = $type.DefineMethod($s[0], [System.Reflection.MethodAttributes]'Public, Static, PinvokeImpl', $s[1], $s[2])
        $method.SetCustomAttribute($import)
        $method.SetImplementationFlags([System.Reflection.MethodImplAttributes]::PreserveSig)
    }
    $built = $type.CreateType()
    $native = @{}
    foreach ($s in $signatures) { $native[$s[0]] = $built.GetMethod($s[0]) }
    $script:umSshNative = $native
    return $native
}
function New-UmSshReceiptJob([string]$LocalPath, [byte[]]$Bytes, [int]$OpenDelayMs, [int]$WriteDelayMs = 0, [int]$PlaceDelayMs = 0, [long]$MutexLeftMs = 0, [System.Diagnostics.Stopwatch]$Since = $null) {
    # The receipt write as two compiled delegates sharing one state cell (0 pending, 1 claimed by the writer, 2 abandoned):
    #   Write   (worker): nothing when the state is already 2. Else create a new file beside the receipt, write the
    #                     bytes, take the receipt's mutex; then CompareExchange(state, 1, 0); only when that claim wins:
    #                     rename that file onto the receipt name in one step, unless a newer record is there. Returns the
    #                     final state; throws when the record was not put in place.
    #   Abandon (caller, at the end of the grace): CompareExchange(state, 2, 0); returns what it found.
    # $MutexLeftMs is what was left of the caller's grace when $Since was started (now, when none is given): the wait
    # for the mutex gets what is left of that when it blocks (the Grant expression), never less than 0, and 0 tries once.
    # With a grace given, a spent one also stops the writer before it creates a file and again before it claims.
    # The receipt name is only ever changed by that one step, after the whole record is written: a failed write, or a
    # process that ends half way, leaves the older receipt (or none), never an empty or cut one.
    # The new file is this writer's alone:
    #   - its name is a fresh GUID, created with CREATE_NEW: no existing file is ever opened or truncated, no other
    #     writer is refused for it, and its length does not grow with the receipt's name;
    #   - it is shared with nobody, and the rename is made on the writer's own handle (FileRenameInfo), so what is put in
    #     place is the file that was written, never whatever holds a name at that moment;
    #   - it is marked delete-on-close until just before the rename, so a process that ends half way leaves no file.
    #     Not closed: no one call both creates and marks it, or unmarks and renames it, so a process that ends between
    #     two such calls leaves one '<guid>.um-ssh-tmp', which nothing reads as a receipt. So does one that ends mid-way
    #     on a share that refuses the mark (a writer that goes on there deletes its file by name instead).
    # Which record stays: one writer of a receipt at a time compares and renames (a named mutex). A writer that finds it
    # taken waits for it, at most for the time left of its own grace, and says so when it does not get it. It does not
    # replace a record whose atUtc is later than its own and not later than now, so a writer that was held never puts an
    # older timeout over a newer one. Per host and per path spelling. A holder that keeps the mutex longer than the
    # waiter's grace wins: the waiter's record is dropped (and said), even when it was the newer one.
    # One shape of atUtc orders records: date, T, hours, minutes and seconds, none to seven digits after the point, Z.
    # A receipt name that was a symbolic or hard link is replaced, not written through. That is said on stderr when the
    # link was there as the writer looked, just before the rename; one made between the two is replaced unsaid. When the
    # look fails for any reason but "no such file or folder", the receipt is not written, and that is said.
    # Abandon answering 0 means the writer had not claimed, so it never touches the receipt name, however late it runs:
    # an abandoned call cannot replace the receipt of a later call in a long-lived host (adversary pass on 2cb846d9
    # A3). Answering 1 means the writer had started the one step, which may still complete.
    # The rename refuses a receipt that another process holds open without delete sharing: that is reported.
    # Built with System.Linq.Expressions and compiled to IL: no script block runs on the worker thread, and nothing is
    # compiled from source (Add-Type). The receipt path is the file: URI's LocalPath, so its destination is unchanged.
    # Seams: MLV_UM_SSH_TEST_STALL='receipt-open=<ms>' holds the worker before it creates the new file,
    # 'receipt-write=<ms>' between that and the write, and 'receipt-place=<ms>' inside the compare-and-rename step, as a
    # stalled share would.
    if (-not $Since) { $Since = [System.Diagnostics.Stopwatch]::StartNew() }
    $native = Get-UmSshNative
    $X = [System.Linq.Expressions.Expression]
    $sleepMethod = [System.Threading.Thread].GetMethod('Sleep', [Type[]]@([int]))
    # Beside the receipt, so the rename stays on one volume.
    $stagePath = $LocalPath.Substring(0, $LocalPath.LastIndexOf([char]92) + 1) + [Guid]::NewGuid().ToString('N') + '.um-ssh-tmp'
    # CreateFileW takes a path of MAX_PATH or more only in its extended spelling, as .NET spells it itself.
    $extended = foreach ($p in $stagePath, $LocalPath) {
        if ($p.Length -lt 248) { $p }
        elseif ($p.StartsWith('\\', [System.StringComparison]::Ordinal)) { '\\?\UNC\' + $p.Substring(2) }
        else { '\\?\' + $p }
    }
    $stageName = $X::Constant([string]$extended[0])
    $receiptName = $X::Constant([string]$extended[1])
    # FILE_RENAME_INFO: ReplaceIfExists at 0, then RootDirectory and FileNameLength (in bytes), then the name.
    $nameBytes = [System.Text.Encoding]::Unicode.GetBytes([string]$extended[1])
    $nameAt = 2 * [IntPtr]::Size + 4
    $rename = [byte[]]::new($nameAt + $nameBytes.Length + 2)
    $rename[0] = 1
    [BitConverter]::GetBytes($nameBytes.Length).CopyTo($rename, 2 * [IntPtr]::Size)
    $nameBytes.CopyTo($rename, $nameAt)

    $handleType = [Microsoft.Win32.SafeHandles.SafeFileHandle]
    $file = $X::Variable($handleType, 'file')
    $there = $X::Variable($handleType, 'there')
    $pending = $X::Variable([bool], 'pending')
    $moved = $X::Variable([bool], 'moved')
    $owned = $X::Variable([bool], 'owned')
    $linked = $X::Variable([bool], 'linked')
    $theirs = $X::Variable([string], 'theirs')
    $record = $X::Variable([byte[]], 'record')
    $when = $X::Variable([DateTime], 'when')
    if ($Bytes.Length -eq 0) { throw [System.ArgumentException]::new('an empty record is never written') }
    $invalid = $handleType.GetProperty('IsInvalid')
    $close = [System.Runtime.InteropServices.SafeHandle].GetMethod('Dispose', [Type[]]@())
    $lastError = $X::Call([System.Runtime.InteropServices.Marshal].GetMethod('GetHRForLastWin32Error', [Type[]]@()), [System.Linq.Expressions.Expression[]]@())
    $throwLast = $X::Call([System.Runtime.InteropServices.Marshal].GetMethod('ThrowExceptionForHR', [Type[]]@([int], [IntPtr])),
        [System.Linq.Expressions.Expression[]]@($lastError, $X::Constant([IntPtr]::new(-1))))
    # The exceptions are made here: in PowerShell, '::New' on Expression is its constructor, not Expression.New.
    $short = $X::Throw($X::Constant([System.IO.IOException]::new('the new record was written only in part')))
    $busy = $X::Throw($X::Constant([System.IO.IOException]::new('another writer of this receipt was still putting its record in place at the end of the grace')))
    $unexamined = $X::Throw($X::Constant([System.IO.IOException]::new('what holds the receipt name could not be examined, so it was not replaced')))
    $newerThere = $X::Throw($X::Constant([System.IO.IOException]::new('a newer timeout record is already under the receipt name, so this one was not put over it')))
    $setDisposition = { param([byte]$Delete)
        $X::Call($native.SetFileInformationByHandle, [System.Linq.Expressions.Expression[]]@($file, $X::Constant(4), $X::Constant([byte[]]@($Delete)), $X::Constant(1))) }

    $state = $X::Field($X::Constant([System.Runtime.CompilerServices.StrongBox[int]]::new(0)), 'Value')
    $claim = $X::Equal($X::Call($casMethod, [System.Linq.Expressions.Expression[]]@($state, $X::Constant(1), $X::Constant(0))), $X::Constant(0))

    # The step: compare with the record under the name, then rename this writer's file onto it.
    $step = [System.Collections.Generic.List[System.Linq.Expressions.Expression]]::new()
    if ($PlaceDelayMs -gt 0) { $step.Add($X::Call($sleepMethod, [System.Linq.Expressions.Expression[]]@($X::Constant($PlaceDelayMs)))) }
    $stampRx = [regex]::new('"atUtc"\s*:\s*"([0-9T:.\-]+Z)"')
    $mine = $stampRx.Match([System.Text.Encoding]::ASCII.GetString($Bytes)).Groups[1].Value
    if ($mine) {
        # No file: nothing to compare with. A file that cannot be read throws here, so it is never replaced unread.
        $none = $X::Constant([byte[]]@())
        $step.Add($X::Assign($record, $X::TryCatch($X::Call([System.IO.File].GetMethod('ReadAllBytes', [Type[]]@([string])), [System.Linq.Expressions.Expression[]]@($receiptName)),
            [System.Linq.Expressions.CatchBlock[]]@($X::Catch([System.IO.FileNotFoundException], $none), $X::Catch([System.IO.DirectoryNotFoundException], $none)))))
        # The top-level atUtc, read by a JSON reader (an escaped key is that key; a nested one is not). Content that
        # is not a JSON object with one is no record to compare with.
        [void][System.Reflection.Assembly]::LoadWithPartialName('System.Runtime.Serialization')
        $doc = $X::Constant([System.Xml.XmlDocument]::new())
        $json = $X::Call([System.Runtime.Serialization.Json.JsonReaderWriterFactory].GetMethod('CreateJsonReader', [Type[]]@([byte[]], [System.Xml.XmlDictionaryReaderQuotas])),
            [System.Linq.Expressions.Expression[]]@($record, $X::Constant([System.Xml.XmlDictionaryReaderQuotas]::Max)))
        $load = $X::Call($doc, [System.Xml.XmlDocument].GetMethod('Load', [Type[]]@([System.Xml.XmlReader])), [System.Linq.Expressions.Expression[]]@($json))
        # The reader names a key spelled with an escape as an 'item' element that carries the key in an attribute.
        $element = $X::Call($doc, [System.Xml.XmlNode].GetMethod('SelectSingleNode', [Type[]]@([string])),
            [System.Linq.Expressions.Expression[]]@($X::Constant("/root/atUtc[@type='string'] | /root/*[@item='atUtc'][@type='string']")))
        $top = $X::Block([string], [System.Linq.Expressions.Expression[]]@($load, $X::Property($element, [System.Xml.XmlNode].GetProperty('InnerText'))))
        $step.Add($X::Assign($theirs, $X::TryCatch($top, [System.Linq.Expressions.CatchBlock[]]@($X::Catch([System.Exception], $X::Constant(''))))))
        $isStamp = $X::Call($X::Constant([regex]::new('^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(\.[0-9]{1,7})?Z\z')), [regex].GetMethod('IsMatch', [Type[]]@([string])), [System.Linq.Expressions.Expression[]]@($theirs))
        # Compared as times, not as text ('..:00Z' and '..:00.0000000Z' are one instant). A stamp that names no
        # real time (month 13) orders nothing.
        $utc = [System.Globalization.DateTimeStyles]::AdjustToUniversal
        $invariant = [System.Globalization.CultureInfo]::InvariantCulture
        $parse = $X::Call([DateTime].GetMethod('Parse', [Type[]]@([string], [System.IFormatProvider], [System.Globalization.DateTimeStyles])),
            [System.Linq.Expressions.Expression[]]@($theirs, $X::Constant($invariant, [System.IFormatProvider]), $X::Constant($utc)))
        $step.Add($X::Assign($when, $X::TryCatch($parse, [System.Linq.Expressions.CatchBlock[]]@($X::Catch([System.Exception], $X::Constant([DateTime]::MinValue))))))
        $step.Add($X::IfThen($X::AndAlso($isStamp, $X::AndAlso(
            $X::GreaterThan($when, $X::Constant([DateTime]::Parse($mine, $invariant, $utc))),
            $X::LessThanOrEqual($when, $X::Property($null, [DateTime].GetProperty('UtcNow'))))), $newerThere))
    }
    # What holds the name now, not followed: a reparse point, or a file with more than one name.
    $info = [byte[]]::new(52)   # BY_HANDLE_FILE_INFORMATION: attributes at 0, number of links at 40
    $step.Add($X::Assign($there, $X::Call($native.CreateFileW, [System.Linq.Expressions.Expression[]]@($receiptName, $X::Constant(0x80), $X::Constant(7),
        $X::Constant([IntPtr]::Zero), $X::Constant(3), $X::Constant(0x02200000), $X::Constant([IntPtr]::Zero)))))
    $reparse = $X::NotEqual($X::And($X::Convert($X::ArrayIndex($X::Constant($info), $X::Constant(1)), [int]), $X::Constant(4)), $X::Constant(0))
    $names = $X::Call([BitConverter].GetMethod('ToInt32', [Type[]]@([byte[]], [int])), [System.Linq.Expressions.Expression[]]@($X::Constant($info), $X::Constant(40)))
    # 2 and 3: no such file, no such folder. Any other failure of the look leaves the name alone.
    $why = $X::Call([System.Runtime.InteropServices.Marshal].GetMethod('GetLastWin32Error', [Type[]]@()), [System.Linq.Expressions.Expression[]]@())
    $look = $X::Block([void], [System.Linq.Expressions.Expression[]]@(
        $X::IfThen($X::Not($X::Call($native.GetFileInformationByHandle, [System.Linq.Expressions.Expression[]]@($there, $X::Constant($info)))), $unexamined),
        $X::Assign($linked, $X::OrElse($reparse, $X::GreaterThan($names, $X::Constant(1))))))
    $step.Add($X::IfThenElse($X::Not($X::Property($there, $invalid)), $X::TryFinally($look, $X::Call($there, $close)),
        $X::IfThen($X::AndAlso($X::NotEqual($why, $X::Constant(2)), $X::NotEqual($why, $X::Constant(3))), $unexamined)))
    # A file still marked delete-on-close must not be renamed: it would take the receipt name and then vanish.
    $step.Add($X::IfThen($X::AndAlso($pending, $X::Not((& $setDisposition 0))), $throwLast))
    $step.Add($X::IfThen($X::Not($X::Call($native.SetFileInformationByHandle, [System.Linq.Expressions.Expression[]]@($file, $X::Constant(3), $X::Constant($rename), $X::Constant($rename.Length)))), $throwLast))
    $step.Add($X::Assign($moved, $X::Constant($true)))
    # Closed before the mutex is released: the next writer must be able to read the record it compares with.
    $step.Add($X::Call($file, $close))
    $note = "um-ssh: the receipt name was a link (or other reparse point); the link was replaced by the new record and what it pointed at is unchanged (path=$LocalPath)" -replace '[\p{Cc}\u2028\u2029]', '?'
    $step.Add($X::IfThen($linked, $X::Call($X::Property($null, [Console].GetProperty('Error')),
        [System.IO.TextWriter].GetMethod('WriteLine', [Type[]]@([string])), [System.Linq.Expressions.Expression[]]@($X::Constant($note)))))

    $sha = [System.Security.Cryptography.SHA256]::Create()
    # Keyed without letter case: 'r.json' and 'R.json' are one file on an ordinary volume. In a case-sensitive folder
    # they are two, and a writer of one is then refused while the other's step runs: refused, never overwritten.
    $mutexName = 'Global\um-ssh-receipt-' + [BitConverter]::ToString($sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($LocalPath.ToUpperInvariant()))).Replace('-', '')
    $mutex = $X::Constant([System.Threading.Mutex]::new($false, $mutexName))
    # The grant of the one wait: max(0, min(Int32, $MutexLeftMs - gone)); a negative one would wait without end.
    $gone = $X::Parameter([long], 'gone')
    $minLong = [Math].GetMethod('Min', [Type[]]@([long], [long]))
    $maxLong = [Math].GetMethod('Max', [Type[]]@([long], [long]))
    $left = $X::Subtract($X::Constant($MutexLeftMs), $gone)
    $grant = $X::Lambda([Func[long, int]], $X::Convert($X::Call($maxLong, [System.Linq.Expressions.Expression[]]@($X::Constant([long]0), $X::Call($minLong,
        [System.Linq.Expressions.Expression[]]@($X::Constant([long][int]::MaxValue), $left)))), [int]), [System.Linq.Expressions.ParameterExpression[]]@($gone))
    $wait = $X::Invoke($grant, [System.Linq.Expressions.Expression[]]@($X::Property($X::Constant($since), 'ElapsedMilliseconds')))
    # A holder that ended without releasing it hands the mutex over, as an exception.
    $take = $X::TryCatch($X::Call($mutex, [System.Threading.WaitHandle].GetMethod('WaitOne', [Type[]]@([int])), [System.Linq.Expressions.Expression[]]@($wait)),
        [System.Linq.Expressions.CatchBlock[]]@($X::Catch([System.Threading.AbandonedMutexException], $X::Constant($true))))
    # The claim is made with the mutex in hand: a caller that gave up during the wait is never followed by a write.
    $inPlace = $X::Block([void], [System.Linq.Expressions.Expression[]]$step.ToArray())
    $late = $X::Throw($X::Constant([System.IO.IOException]::new('the grace was spent before the record was in place')))
    $spent = if ($MutexLeftMs -gt 0) { $X::IfThen($X::Equal($wait, $X::Constant(0)), $late) } else { $X::Empty() }
    $publish = $X::Block([void], [System.Linq.Expressions.Expression[]]@(
        $X::Assign($owned, $take),
        $X::IfThen($X::Not($owned), $busy),
        $X::TryFinally($X::Block([void], [System.Linq.Expressions.Expression[]]@($spent, $X::IfThen($claim, $inPlace))),
            $X::Call($mutex, [System.Threading.Mutex].GetMethod('ReleaseMutex', [Type[]]@())))))

    $written = [byte[]]::new(4)
    $fill = [System.Collections.Generic.List[System.Linq.Expressions.Expression]]::new()
    $fill.Add($X::Assign($pending, (& $setDisposition 1)))
    if ($WriteDelayMs -gt 0) { $fill.Add($X::Call($sleepMethod, [System.Linq.Expressions.Expression[]]@($X::Constant($WriteDelayMs)))) }
    # Written before the claim: a failed write throws here, and the receipt name is left alone.
    $fill.Add($X::IfThen($X::Not($X::Call($native.WriteFile, [System.Linq.Expressions.Expression[]]@($file, $X::Constant($Bytes), $X::Constant($Bytes.Length),
        $X::Constant($written), $X::Constant([IntPtr]::Zero)))), $throwLast))
    $fill.Add($X::IfThen($X::NotEqual($X::Call([BitConverter].GetMethod('ToInt32', [Type[]]@([byte[]], [int])),
        [System.Linq.Expressions.Expression[]]@($X::Constant($written), $X::Constant(0))), $X::Constant($Bytes.Length)), $short))
    $fill.Add($publish)

    $make = [System.Collections.Generic.List[System.Linq.Expressions.Expression]]::new()
    # GENERIC_WRITE and DELETE, shared with nobody, CREATE_NEW.
    $make.Add($X::Assign($file, $X::Call($native.CreateFileW, [System.Linq.Expressions.Expression[]]@($stageName, $X::Constant(0x40010000), $X::Constant(0),
        $X::Constant([IntPtr]::Zero), $X::Constant(1), $X::Constant(0x80), $X::Constant([IntPtr]::Zero)))))
    $make.Add($X::IfThen($X::Property($file, $invalid), $throwLast))
    # A file that was not put in place is removed through its own handle, so it can only be this writer's file.
    $make.Add($X::TryFinally(
        $X::Block([void], [System.Linq.Expressions.Expression[]]$fill.ToArray()),
        $X::Block([void], [System.Linq.Expressions.Expression[]]@(
            # A share that refuses the mark: close, then delete by the GUID name, which only this writer has used.
            $X::IfThen($X::Not($moved), $X::IfThen($X::Not((& $setDisposition 1)), $X::Block([void], [System.Linq.Expressions.Expression[]]@(
                $X::Call($file, $close),
                $X::TryCatch($X::Call([System.IO.File].GetMethod('Delete', [Type[]]@([string])), [System.Linq.Expressions.Expression[]]@($stageName)),
                    [System.Linq.Expressions.CatchBlock[]]@($X::Catch([System.Exception], $X::Empty()))))))),
            $X::Call($file, $close)))))

    $steps = [System.Collections.Generic.List[System.Linq.Expressions.Expression]]::new()
    if ($OpenDelayMs -gt 0) { $steps.Add($X::Call($sleepMethod, [System.Linq.Expressions.Expression[]]@($X::Constant($OpenDelayMs)))) }
    # The first step on the worker: a caller that has already given up gets no file at all, and neither does one whose
    # grace is spent but has not run its abandon yet. That one throws, so a caller still waiting says it.
    $steps.Add($spent)
    $given = $X::Call($casMethod, [System.Linq.Expressions.Expression[]]@($state, $X::Constant(0), $X::Constant(0)))
    $steps.Add($X::IfThen($X::NotEqual($given, $X::Constant(2)), $X::Block([void], [System.Linq.Expressions.Expression[]]$make.ToArray())))
    $steps.Add($state)
    $body = $X::Block([int], [System.Linq.Expressions.ParameterExpression[]]@($file, $there, $pending, $moved, $owned, $linked, $theirs, $record, $when), $steps.ToArray())
    $abandon = $X::Call($casMethod, [System.Linq.Expressions.Expression[]]@($state, $X::Constant(2), $X::Constant(0)))
    return @{
        Write   = $X::Lambda([Func[int]], $body, [System.Linq.Expressions.ParameterExpression[]]@()).Compile()
        Abandon = $X::Lambda([Func[int]], $abandon, [System.Linq.Expressions.ParameterExpression[]]@()).Compile()
        Grant   = $grant   # the expression the wait evaluates; not compiled here (only the tests sweep it)
    }
}
function ConvertTo-UmSshFileUri([string]$Full) {
    # The file: URI of an absolute path with every segment escaped (EscapeDataString), so a literal '%41',
    # '%2e%2e', '#' or space in a folder or file name stays literal and the URI names exactly that file
    # ([Uri]$path unescaped '%41' to 'A' and '%2e%2e' to '..': pass on 5319e7aa A1).
    # '\\?\' (backslashes) switches Win32 normalization OFF: '.', '..', a trailing dot or space, '/' and a device
    # name such as NUL are literal there, but the plain spelling a file: URI needs would normalize them to some
    # other file (adversary r2 pass on 1920987d A3). Such a path is refused, never rewritten.
    # Win32 file names cannot hold U+0000-U+001F, so a path with one names no file: it is refused before any pattern
    # runs, never trimmed ('\\?\C:\x\r.json' + LF lost its LF and named r.json: pass on f88cd18d A1; U+0000 too,
    # key hardening on fcc4a5c3).
    if ($Full -cmatch '[\u0000-\u001F]') { throw [System.ArgumentException]::new('a path with a control character has no file: URI form') }
    # Segments are compared ORDINALLY (see Confine-UmSshToDrive): only a segment that is exactly '', '.' or '..' is a dot
    # segment; one made of ignorable code points, or '..' + U+200D, is an ordinary name (fable key on fcc4a5c3 B1).
    $ord = [System.StringComparison]::Ordinal
    # COM1-9 and LPT1-9, with the superscript digits 1-3 (U+00B9, U+00B2, U+00B3) Windows also reserves; the
    # script stays ASCII, so those are built from their code points (pass on 443781c4 A2).
    $sup = [string][char]0xB9 + [char]0xB2 + [char]0xB3
    # Reserved are COM1-9 and LPT1-9 only (COM0 and LPT0 are ordinary names: pass on d6654262 A3). Win32 drops the
    # spaces between the name and the dot or stream colon, so 'NUL .txt' and 'COM1 :s' are the device too (A4).
    # Matched case-insensitively with the invariant culture: under tr-TR a culture-folded match missed 'conin$'
    # (pass on f88cd18d A3).
    $deviceRx = [regex]::new('^(?:CON|PRN|AUX|NUL|COM[1-9' + $sup + ']|LPT[1-9' + $sup + ']|CONIN\$|CONOUT\$) *(?:[.:]|\z)',
        [System.Text.RegularExpressions.RegexOptions]'IgnoreCase, CultureInvariant')
    # Any path that starts with the exact '\\?\' prefix is literal, whatever follows: '/' is an ordinary character
    # there, so '\\?\C:/x/../r.json' names no ordinary file and is refused, never folded (pass on f88cd18d A2). Only
    # 'X:\' and 'UNC\' roots have a plain spelling; any other root (Volume{guid}, GLOBALROOT) has none.
    if ($Full.StartsWith('\\?\', $ord)) {
        # A char search is ordinal; IndexOf('/') with a string is a CurrentCulture search that misses a '/' a
        # combining or joining character follows ('/' + U+0301: fable key on fcc4a5c3 B2).
        if ($Full.IndexOf([char]47, 4) -ge 0) { throw [System.ArgumentException]::new('an extended path with a forward slash has no file: URI form') }
        if ($Full -cnotmatch '^\\\\\?\\(?:[Uu][Nn][Cc]\\|[A-Za-z]:\\)') { throw [System.ArgumentException]::new('a device path has no file: URI form') }
        $parts = @($Full.Substring(4) -split '\\' | Select-Object -Skip 1)   # drops 'UNC' or 'C:'
        # The server and share of '\\?\UNC\srv\share' are the root, not file names: the plain spelling keeps a device
        # name or a trailing dot there as it is ('\\AUX\share', '\\srv.example.com.\share'), so only '', '.' and '..',
        # which the file: URI would fold away, are refused in them (pass on 48eb2228 A2).
        $rootCount = if ($Full -cmatch '^\\\\\?\\[Uu][Nn][Cc]\\') { 2 } else { 0 }
        if ($parts.Count -lt $rootCount) { throw [System.ArgumentException]::new('an extended UNC path with no share has no file: URI form') }
        for ($i = 0; $i -lt $parts.Count; $i++) {
            $s = $parts[$i]
            if ($s.Length -eq 0 -or [string]::Equals($s, '.', $ord) -or [string]::Equals($s, '..', $ord) -or
                ($i -ge $rootCount -and ($s -cmatch '[. ]\z' -or $deviceRx.IsMatch($s)))) {
                throw [System.ArgumentException]::new('an extended path with literal dot, space or device-name segments has no file: URI form')
            }
        }
    }
    # A '\\.\' (or '//?/', '//./') device path is normalized by Win32, but its root is only '\\.\': a '..' that climbs
    # out of its drive or share names no file, so it is refused, never folded onto another share (pass on 48eb2228 A1).
    $device = $Full -cmatch '^[\\/]{2}[?.][\\/]'
    $p = $Full.Replace('\', '/')
    # The Win32 extended and device prefixes ('\\?\' and '\\.\') name a drive ('\\?\C:\x') or a share
    # ('\\?\UNC\srv\share\x') and are not a UNC host called '?': strip them to the plain spelling first
    # (HARDEN-1 pass on 7855d436 A1). A device path with no drive or share (Volume{guid}, GLOBALROOT) has no
    # file: form and is refused by the caller, never written to '/'.
    if ($p -cmatch '^//[?.]/') {
        $ext = $p.Substring(4)
        if ($ext -cmatch '^[Uu][Nn][Cc]/') { $p = '//' + $ext.Substring(4) }
        elseif ($ext -cmatch '^[A-Za-z]:/') { $p = $ext }
        else { throw [System.ArgumentException]::new('a device path has no file: URI form') }
    }
    # Win32's root is the drive ('C:\') or the server and share ('\\srv\share\'): '.', '..' and empty segments are
    # folded here, below that root and never above it, before the URI exists. The URI folds '..' itself with the
    # server as its only root, so '\\localhost\C$\..\Windows\r.json' would lose the share 'C$' and name
    # '\\localhost\Windows\r.json' (pass on 48eb2228 A1).
    if ($p.StartsWith('//', $ord)) {
        $segs = @($p.Substring(2).Split('/'))
        if ($segs.Count -lt 2 -or $segs[0].Length -eq 0 -or [string]::Equals($segs[0], '.', $ord) -or [string]::Equals($segs[0], '..', $ord) -or
            $segs[1].Length -eq 0 -or [string]::Equals($segs[1], '.', $ord) -or [string]::Equals($segs[1], '..', $ord)) {
            throw [System.ArgumentException]::new('not a UNC file path')
        }
        # The server goes into the URI's host unescaped, so only a plain host name (ASCII letters, digits, '.', '-', '_')
        # is taken; any other ('\\' + U+0301 + 'srv', which an ordinal '//' test now sees as UNC) is refused, not guessed.
        if ($segs[0] -cnotmatch '^[A-Za-z0-9._-]+\z') { throw [System.ArgumentException]::new('a UNC server name that is not a plain host name has no file: URI form') }
        # Win32 keeps a share's trailing dot or space ('\\srv\share.'), but the .NET Framework URI (Windows PowerShell
        # 5.1) strips it and names the share 'share': such a share has no file: form that holds on both engines.
        if ($segs[1] -cmatch '[. ]\z') { throw [System.ArgumentException]::new('a share name ending in a dot or space has no file: URI form') }
        $prefix = 'file://' + $segs[0]; $rootSegs = @($segs[1]); $below = @($segs | Select-Object -Skip 2)
    } elseif ($p -cmatch '^[A-Za-z]:/') {
        $prefix = 'file:///' + $p.Substring(0, 2); $rootSegs = @(); $below = @($p.Substring(3).Split('/'))
    } else { throw [System.ArgumentException]::new('not an absolute file path') }
    $kept = [System.Collections.Generic.List[string]]::new()
    foreach ($s in $below) {
        if ($s.Length -eq 0 -or [string]::Equals($s, '.', $ord)) { continue }
        if ([string]::Equals($s, '..', $ord)) {
            if ($kept.Count -gt 0) { $kept.RemoveAt($kept.Count - 1) }
            elseif ($device) { throw [System.ArgumentException]::new('a device path whose .. leaves its drive or share has no file: URI form') }
            continue
        }
        # Win32 never maps a device name inside a '\\.\' path ('\\.\C:\x\NUL' is a FILE called NUL), but the plain
        # spelling the URI needs is the NUL device, so the receipt would be lost silently: refused (key hardening on
        # fcc4a5c3, card UM-SSH-RECEIPT-DEVICE-PREFIX-DEVICE-NAME-1).
        if ($device -and $deviceRx.IsMatch($s)) { throw [System.ArgumentException]::new('a device path with a device-name segment has no file: URI form') }
        $kept.Add($s)
    }
    return $prefix + '/' + ((@($rootSegs) + @($kept) | ForEach-Object { [Uri]::EscapeDataString($_) }) -join '/')
}
# The receipt writer's one-time cold-start cost (assembly loads and first use of the expression compiler and the URI
# builder) must not be charged to the post-budget grace: on a loaded host it can take
# longer than the grace and the receipt was then never written (r4: hosted CI heavy 9/23). It is paid inside the
# bound, just before ssh starts (never in the grace), so the grace times only the file I/O a stalled share would delay. The writer's delegates are
# compiled and never run. Seam: MLV_UM_SSH_TEST_STALL='receipt-cold=<ms>' stands in for a slow cold start.
$receiptWarm = $false
function Initialize-UmSshReceiptWriter([long]$DeadlineMs = $budgetMs) {
    # Runs before ssh is started (so the bound still covers it and no ssh runs unsupervised) and, as a no-op
    # fallback, at the start of the receipt write. The seam's delay never outlasts $DeadlineMs (pass on d6654262 A1).
    if ($script:receiptWarm) { return }
    $script:receiptWarm = $true
    if ($stallMs.ContainsKey('receipt-cold')) {
        $leftMs = [int][Math]::Min([int]::MaxValue, [Math]::Max(0, $DeadlineMs - $clock.ElapsedMilliseconds))
        Start-UmSshSeamDelay ([Math]::Min($stallMs['receipt-cold'], $leftMs))
    }
    # No warming starts once the deadline is reached: the caller's next step is the timeout (adversary pass on
    # 2cb846d9 A2). Warming that starts in time is a few in-process calls and is not interruptible; the caller re-reads
    # the clock right after it.
    if (Test-UmSshExpired $DeadlineMs) { return }
    try {
        [void](ConvertTo-UmSshFileUri 'C:\um-ssh-warm\receipt.json')
        [void](Format-UmSshOneLine 'warm')
        # Builds and compiles the writer's two delegates (the expression compiler's first use) and never runs them: no I/O.
        # A stamped record, so the comparison's types are loaded and compiled here and not inside the grace.
        [void](New-UmSshReceiptJob ([System.Uri]::new('file:///C:/um-ssh-warm/receipt.json').LocalPath) ([System.Text.Encoding]::ASCII.GetBytes('{"atUtc": "2000-01-01T00:00:00.0000000Z"}')) 0)
    } catch { }   # warming is best effort: the real write below still reports its own failure
}
function Write-UmSshReceipt([string]$Path, [string]$Text) {
    $deadline = $clock.ElapsedMilliseconds + $receiptGraceMs
    Initialize-UmSshReceiptWriter $deadline   # normally a no-op: the main flow warmed it before ssh started
    # Said as what is known: the write was not CONFIRMED in time (adversary pass on 2cb846d9 A3). Before the write starts
    # nothing is pending; once it has, the abandon says whether it can still land (see New-UmSshReceiptJob).
    $stalled = "um-ssh: timeout receipt not written within $($receiptGraceMs / 1000) s (path=$Path); exiting 124 without waiting for it"
    try { $full = Resolve-UmSshKeyPath $Path $deadline }
    catch [System.TimeoutException] { [Console]::Error.WriteLine((Format-UmSshOneLine $stalled)); return }
    catch { $full = '' }
    if (-not $full) { [Console]::Error.WriteLine((Format-UmSshOneLine "um-ssh: timeout receipt not written: not a filesystem path (path=$Path)")); return }
    # A path with no file: form is said so on stderr, never dropped silently (the exit stays 124).
    try { $uri = ConvertTo-UmSshFileUri $full }
    catch { [Console]::Error.WriteLine((Format-UmSshOneLine "um-ssh: timeout receipt not written: no file: form for this path (path=$Path)")); return }
    try {
        $openDelayMs = if ($stallMs.ContainsKey('receipt-open')) { $stallMs['receipt-open'] } else { 0 }
        $writeDelayMs = if ($stallMs.ContainsKey('receipt-write')) { $stallMs['receipt-write'] } else { 0 }
        # ASCII, as Set-Content -Encoding ascii (and WebClient with an ASCII encoding) wrote it.
        $placeDelayMs = if ($stallMs.ContainsKey('receipt-place')) { $stallMs['receipt-place'] } else { 0 }
        $since = [System.Diagnostics.Stopwatch]::StartNew()   # before the grace is read, so the writer never counts less
        $job = New-UmSshReceiptJob ([System.Uri]::new($uri, [System.UriKind]::Absolute).LocalPath) ([System.Text.Encoding]::ASCII.GetBytes($Text)) $openDelayMs $writeDelayMs $placeDelayMs ($deadline - $clock.ElapsedMilliseconds) $since
        # No writer starts once the grace is spent (setting it up can take the rest of it).
        if (Test-UmSshExpired $deadline) { [Console]::Error.WriteLine((Format-UmSshOneLine $stalled)); return }
        $write = [System.Threading.Tasks.Task]::Run($job.Write)
        if (-not (Wait-UmSshTask $write 'receipt' $deadline)) {
            $found = $job.Abandon.Invoke()
            $tail = if ($found -eq 0) { ' (abandoned before it replaced the file: this call will never write it)' }
                    else { ' (it was already putting the whole record in place, so a late write may still land; it is not put over a newer record)' }
            [Console]::Error.WriteLine((Format-UmSshOneLine ($stalled + $tail))); return
        }
    } catch {
        # A failed receipt write never changes the exit code, as before, but it is said on stderr: a missing
        # receipt must be explainable (a throw, not only a stall).
        [Console]::Error.WriteLine((Format-UmSshOneLine "um-ssh: timeout receipt not written: $($_.Exception.GetBaseException().Message) (path=$Path)"))
    }
}

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $SshPath
$psi.Arguments = (($sshArgs | ForEach-Object { ConvertTo-UmSshArg ([string]$_) }) -join ' ')
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$psi.RedirectStandardInput = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$psi.StandardOutputEncoding = [System.Text.Encoding]::UTF8
$psi.StandardErrorEncoding = [System.Text.Encoding]::UTF8

Initialize-UmSshReceiptWriter   # the receipt writer's cold start is paid here, inside the bound and before ssh, not in the post-budget grace
if (Test-UmSshExpired) { Exit-UmSshEarlyTimeout 'before starting ssh' }
$proc = [System.Diagnostics.Process]::Start($psi)
$proc.StandardInput.Close()   # MUT:stdin-close
$outTask = $proc.StandardOutput.ReadLineAsync()
$errTask = $proc.StandardError.ReadLineAsync()
$outDone = $false
$errDone = $false
$timedOut = $false
while (-not ($outDone -and $errDone -and $proc.HasExited)) {
    if ($clock.Elapsed.TotalSeconds -ge $TimeoutSeconds) { $timedOut = $true; break }   # MUT:wall-clock
    $pending = @()
    if (-not $outDone) { $pending += $outTask }
    if (-not $errDone) { $pending += $errTask }
    if ($pending.Count -gt 0) {
        [void][System.Threading.Tasks.Task]::WaitAny([System.Threading.Tasks.Task[]]$pending, 200)
    } else {
        [void]$proc.WaitForExit(200)
    }
    if (-not $outDone -and $outTask.IsCompleted) {
        $line = $outTask.Result
        if ($null -eq $line) { $outDone = $true } else { Write-Output $line; $outTask = $proc.StandardOutput.ReadLineAsync() }
    }
    if (-not $errDone -and $errTask.IsCompleted) {
        $line = $errTask.Result
        if ($null -eq $line) { $errDone = $true } else { [Console]::Error.WriteLine($line); $errTask = $proc.StandardError.ReadLineAsync() }
    }
}

if ($timedOut) {
    $phase = if ($proc.HasExited) { 'draining output after ssh exited' } else { 'ssh still running' }
    $reason = "um-ssh TIMEOUT: wall-clock bound of $TimeoutSeconds s reached ($phase); ssh process tree killed (host=$HostName pid=$($proc.Id))"
    Stop-UmSshTree $proc
    [Console]::Error.WriteLine($reason)
    if (-not $ReceiptPath) { $ReceiptPath = $khDir + '\um-ssh-last-timeout.json' }
    $receipt = [ordered]@{
        outcome        = 'timeout'
        reason         = $reason
        host           = $HostName
        timeoutSeconds = $TimeoutSeconds
        pid            = $proc.Id
        atUtc          = [DateTime]::UtcNow.ToString('o')
    }
    Write-UmSshReceipt $ReceiptPath (($receipt | ConvertTo-Json) + "`r`n")
    exit 124
}
$proc.WaitForExit()
exit $proc.ExitCode
