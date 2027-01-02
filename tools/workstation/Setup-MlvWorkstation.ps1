#Requires -Version 7.0
<#
.SYNOPSIS
    Bootstrap a dedicated MLV-App workstation that mirrors the VIRTUAL-TEN fleet hub host.

.DESCRIPTION
    One script, many phases. Idempotent and re-runnable: every phase checks before it acts,
    and every action is logged to C:\ProgramData\MlvWorkstation\logs\.

    NEW machine (elevated pwsh 7; on a bare box install it first with winget - README step 1):
        Host, Packages, Ssh, Layout, Clone, Qt, Import, Tasks, Verify, Checklist   ('All' runs these)
    SOURCE machine (VIRTUAL-TEN, not elevated, read-only towards its tasks and hooks):
        Export        builds a sanitized transfer bundle under C:\mlvtmp\migrate-out
    EITHER machine (one-host-active rule for the hub):
        LeaseShow, LeaseAcquire, LeaseRelease
    Scheduled tasks only:
        Gate          runs a board script only when this host holds the hub lease (or -GateMode Local)

    It never types, stores or prints a credential. Owner-only steps are printed by -Phase Checklist.
    Pass -WhatIf for a dry run: each action is announced and skipped.

.EXAMPLE
    pwsh -NoProfile -ExecutionPolicy Bypass -File "C:\!Layi Wkspc\MLV-App\tools\workstation\Setup-MlvWorkstation.ps1" -WhatIf

.EXAMPLE
    pwsh -NoProfile -ExecutionPolicy Bypass -File "C:\!Layi Wkspc\MLV-App\tools\workstation\Setup-MlvWorkstation.ps1" -Phase Export
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    # One or more of: All Host Layout Packages Ssh Clone Qt Import Tasks Verify Checklist Export Gate
    # LeaseShow LeaseAcquire LeaseRelease. "A,B" works under pwsh -File too (split below).
    [string[]]$Phase = @('All'),
    [string]$Workspace = 'C:\!Layi Wkspc',
    [string]$MlvTmp = 'C:\mlvtmp',
    # Optional: put the worktree root on another volume and make C:\mlvtmp a junction to it.
    # The repo hard-codes C:\mlvtmp (Invoke-Lane, build-guard), so the C: path must keep resolving.
    [string]$MlvTmpTarget = '',
    [string]$BundlePath = 'C:\mlvtmp\migrate-in\mlv-migrate-bundle.zip',
    [string]$ExportDir = 'C:\mlvtmp\migrate-out',
    # Public key line of the SOURCE machine (ssh-ed25519 AAAA... comment). Empty = placeholder only.
    [string]$AuthorizedKey = '',
    [string[]]$SshAllowFrom = @('LocalSubnet', '100.64.0.0/10'),
    [string]$GitName = 'Layi',
    [string]$GitEmail = 'kidfob@gmail.com',
    [string]$QtVersion = '6.10.2',
    # A version as codex reports one: '' is equal to the '' read from a codex.cmd that is not there, and read as installed.
    [ValidatePattern('\A[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?\z', Options = 'None')][string]$CodexPinVersion = '0.168.0',
    # Capped at 16 TB (the Windows per-file limit): the MB value (GB * 1024) must fit the uint32 the pagefile setting takes, or the step would
    # fail AFTER it had turned automatic pagefile management off (adversary A10).
    # 0 = leave as is; otherwise 8..16384. The initial size is 8192 MB, so a maximum below 8 GB is an invalid initial/maximum pair that would be rejected AFTER
    # automatic management was switched off (adversary pass 2, A7); the upper bound keeps the MB value inside uint32.
    [ValidateScript({ if ($_ -eq 0 -or ($_ -ge 8 -and $_ -le 16384)) { $true } else { throw "PagefileMaxGB must be 0 (leave as is) or between 8 and 16384, got $_" } })][int]$PagefileMaxGB = 0,
    [switch]$NoPowerChanges,
    [switch]$NoDefenderExclusions,
    [switch]$ReplaceTasks,
    [string]$GateScript = '',
    # Gate arguments as "Name=Value;Switch" (a dash-free form, so pwsh -File cannot misbind them).
    [string]$GateArgLine = '',
    [ValidateSet('Lease', 'Local')]
    [string]$GateMode = 'Lease',
    [string]$LeaseReason = '',
    # The machine being migrated FROM. New-machine phases refuse to run there (they would rewrite its live
    # tasks, sshd and settings) unless -Force.
    [string]$SourceHost = 'VIRTUAL-TEN',
    [switch]$Force,
    # Where this script keeps its logs, backups and the gate copy. Overridable so tests stay in a scratch folder.
    [string]$StateRoot = 'C:\ProgramData\MlvWorkstation',
    # Where the gate/lease-release exclusion lock lives. A machine-wide place that does NOT follow -StateRoot, so two runs with different state roots
    # still exclude each other (adversary pass 2, A2). Tests point it at a scratch folder.
    [string]$LockRoot = 'C:\ProgramData\MlvWorkstation-locks',
    # p5 A6: a -LockRoot other than the machine-wide default is a scratch/test seam; Gate (Lease) and LeaseRelease refuse it unless this switch says so.
    # A registered task never carries -LockRoot or this switch, so every task and every release on a host uses the same lock.
    [switch]$AllowScratchLockRoot,
    # The two venue heartbeat files -Phase Verify must be able to read (fail closed otherwise, README step 6b).
    # Overridable so tests can point them at scratch files; production never passes these.
    [string]$UltraMagnusHeartbeatPath = '\\Ultra-Magnus\g\Temp\mlv-gpu-profile\agent\heartbeat.txt',
    [string]$BachelorHeartbeatPath = '\\bachelor\mlv-agent\heartbeat.txt'
)

Set-StrictMode -Version 1.0
$ErrorActionPreference = 'Stop'
# r10 pass 7 A5: every direct native call below (sshd -t, git, schtasks) checks $LASTEXITCODE itself; a caller's $true here would throw first.
$PSNativeCommandUseErrorActionPreference = $false
# Which parameters this run was given (Get-GateTaskArgument hands the path overrides on to the scheduled tasks).
$script:SetupBound = @{}
foreach ($k in $PSBoundParameters.Keys) { $script:SetupBound[$k] = $true }

$validPhases = @('All', 'Host', 'Packages', 'Ssh', 'Layout', 'Clone', 'Qt', 'Import', 'Tasks', 'Verify', 'Checklist',
    'Export', 'Gate', 'LeaseShow', 'LeaseAcquire', 'LeaseRelease')
$Phase = @($Phase | ForEach-Object { ($_ -split ',').Trim() } | Where-Object { $_ })
foreach ($ph in $Phase) { if ($validPhases -notcontains $ph) { [Console]::Error.WriteLine("Unknown phase '$ph'. Valid: $($validPhases -join ', ')"); exit 64 } }
# Gate is what the scheduled tasks run, alone. Combined with another phase it would switch off the source-host, elevation and failure-exit guards
# for that other phase (adversary A16), so the combination is refused outright.
if ($Phase -contains 'Gate' -and $Phase.Count -gt 1) { [Console]::Error.WriteLine("Phase 'Gate' must be run alone (got: $($Phase -join ', '))."); exit 64 }

# Store/MSIX pwsh (under WindowsApps) cannot set the LocalMachine execution policy and fails the Windows
# capability cmdlets with "Class not registered" (PC-MINI3 2026-11-13). Re-run under the MSI pwsh when present.
$msiPwsh = Join-Path $env:ProgramFiles 'PowerShell\7\pwsh.exe'
if ($PSHOME -like '*\WindowsApps\*' -and (Test-Path -LiteralPath $msiPwsh) -and $MyInvocation.InvocationName -ne '.') {
    $q = { param($v) "'" + ("$v" -replace "'", "''") + "'" }
    $argText = foreach ($k in $PSBoundParameters.Keys) {
        $v = $PSBoundParameters[$k]
        if ($v -is [System.Management.Automation.SwitchParameter]) { "-${k}:`$$([bool]$v)" }
        elseif ($k -eq 'Phase') { "-Phase " + ((@($Phase) | ForEach-Object { & $q $_ }) -join ',') }
        elseif ($v -is [array]) { "-$k " + ((@($v) | ForEach-Object { & $q $_ }) -join ',') }
        else { "-$k " + (& $q $v) }
    }
    $call = "& $(& $q $PSCommandPath) $($argText -join ' '); exit `$LASTEXITCODE"
    Write-Host "Store pwsh detected ($PSHOME); re-running under $msiPwsh"
    & $msiPwsh -NoProfile -ExecutionPolicy Bypass -EncodedCommand ([Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($call)))
    exit $LASTEXITCODE
}

# ---------------------------------------------------------------------------------------------
# Constants (survey of VIRTUAL-TEN, 2026-11-11; versions are a reference, not a pin, except Qt
# and MinGW, which the repo pins in .github/workflows/Windows.yml and tools/build-release.ps1)
# ---------------------------------------------------------------------------------------------
$Repo = Join-Path $Workspace 'MLV-App'
$DoctrineRepo = Join-Path $Workspace 'softwarefactory-fleet-doctrine'
$ForkUrl = 'https://github.com/SuperDimensionalSpaceFortress/MLV-App.git'
$UpstreamUrl = 'https://github.com/ilia3101/MLV-App.git'
$DoctrineUrl = 'https://github.com/layibabalola/softwarefactory-fleet-doctrine.git'
$QtRoot = 'C:\Qt'
$MingwDir = Join-Path $QtRoot 'Tools\mingw1310_64'
$LeaseRemote = 'fork'
$LeaseRef = 'refs/heads/hub-lease/mlv-app'
$LeaseFile = 'HUB-LEASE.json'
$SourceUserProfile = 'C:\Users\obabalola'
$ReferenceVersions = [ordered]@{
    git = '2.40.0'; gh = '2.97.0'; pwsh = '7.6.9'; python = '3.14.3'; node = '24.14.0'; npm = '8.17.0'
    claude = '2.1.322'; codex = '0.167.1 (lanes pinned to 0.168.0)'; qt = '6.10.2 mingw_64'; mingw = 'mingw1310_64'
    openssh = 'OpenSSH_for_Windows_9.5p1'; ram = '64 GiB'; cpus = '16 logical'; pagefile = '8192/32768 MB'
}

# Board-driving tasks run only on the lease holder; host-local tasks run anywhere.
# Limits and cadences copied from the VIRTUAL-TEN task definitions.
$TaskSpecs = @(
    @{ Name = 'MLV-HubAutopilot'; Script = "$Repo\.claude-state\hub-autopilot\hub-autopilot.ps1"; ArgLine = 'Quiet'; Every = 5; Limit = 14; Mode = 'Lease' }
    @{ Name = 'MLV-FleetHeartbeatPublish'; Script = "$Repo\.claude-state\heartbeat\publish-fleet-heartbeat.ps1"; ArgLine = ''; Every = 60; Limit = 20; Mode = 'Lease' }
    @{ Name = 'MLV-QualityLift'; Script = "$Repo\.claude-state\fleet-runs\hub-tools\Measure-FactoryQualityLift.ps1"; ArgLine = ''; Every = 60; Limit = 30; Mode = 'Lease' }
    @{ Name = 'Fleet-HealthDaily'; Script = "$env:USERPROFILE\bin\Invoke-FleetHealthDaily.ps1"; ArgLine = ''; Daily = '06:13'; Limit = 30; Mode = 'Lease' }
    @{ Name = 'MLV-BoardStateHeartbeat'; Script = "$Repo\.claude-state\heartbeat\board-heartbeat.ps1"; ArgLine = 'IntervalMinutes=10;Quiet'; Every = 10; Limit = 9; Mode = 'Local' }
    @{ Name = 'MLV-DiskAutoReclaim'; Script = "$Repo\.claude-state\disk-hygiene\disk-reclaim-task.ps1"; ArgLine = 'Quiet'; Every = 15; Limit = 14; Mode = 'Local' }
    @{ Name = 'MLV-ArchiveRetention'; Script = "$Repo\.claude-state\disk-hygiene\Invoke-ArchiveRetention.ps1"; ArgLine = 'Apply;Quiet'; Weekly = '02:30'; Limit = 480; Mode = 'Local' }
    @{ Name = 'Claude-UsageProbe'; Script = "$env:USERPROFILE\.claude\hooks\usage-probe.ps1"; ArgLine = ''; Every = 10; Limit = 9; Mode = 'Local' }
)

# ---------------------------------------------------------------------------------------------
# Logging and step plumbing
# ---------------------------------------------------------------------------------------------
$script:Cmdlet = $PSCmdlet
$script:Failures = [System.Collections.Generic.List[string]]::new()
$script:Manual = [System.Collections.Generic.List[string]]::new()
# The process id makes the stamp unique between two runs in the same second (they would share a stage folder, a ZIP name, lease temp files and backups;
# adversary pass 2, A5).
$stamp = (Get-Date).ToUniversalTime().ToString('yyyyMMddTHHmmssZ') + "-$PID"
$logDir = Join-Path $StateRoot 'logs'
try { [void][IO.Directory]::CreateDirectory($logDir) } catch { $logDir = Join-Path $env:TEMP 'MlvWorkstation-logs'; [void][IO.Directory]::CreateDirectory($logDir) }
$isGate = ($Phase -contains 'Gate')
$script:LogFile = if ($isGate) { Join-Path $logDir 'gate.log' } else { Join-Path $logDir "setup-$stamp.log" }

# r17 F2: the URL redaction rule (Get-RedactedRemoteUrl calls it). In any text, a 'scheme://<userinfo>@' part is replaced by 'scheme://***@' with the userinfo running
# to the LAST '@' before the path (an unencoded '@' in a password leaks nothing), then everything after a '?' or '#' of a URL is dropped and printed '?***'.
# r17 pass 18 A1: no character but whitespace ends either span (a quote in a password, 'p''ass', or in a query value, 'abc''def', used to stop the match and print the rest);
# in free text a URL ends at whitespace, so the userinfo span is every non-space character up to the last '@' of that word (over-redaction is the safe side).
# r17 pass 19 A3: a space does not end a URL either (a query value 'first SECOND_SECRET' quoted in git's error text): the userinfo span is everything up to the last '@'
# before the first '/' on that line, and after a URL's first '?' or '#' the REST OF THE LINE is dropped ('?***'). Only a line break ends a span.
# r26 (fable key3 r25 B1; HUB RULING fail closed): the ONE authority rule. A '://' url's authority (the text before its first '/') is parsed only when it is exactly
# [userinfo@]host[:port]: no '?', '#', '\' or second '@' anywhere in it, a host without ':' and a port of digits. Git and curl end the authority at the first '/', '?' or '#'
# (RFC 3986 section 3.2), so 'https://evil.example#@github.com/o/r' contacts evil.example: splitting it at the last '@' named github.com. Test-GitRemoteUrlSame keys any other
# authority by its raw string (byte-equal only) and the redactors print it as 'scheme://***', so a log line never names a host the url does not contact.
function Test-UrlAuthorityPlain([string]$Authority) { return ("$Authority" -match '^(?:[^@?#\\/]*@)?[^@?#\\/:]*(?::[0-9]*)?$') }

function ConvertTo-RedactedUrlText {
    param([string]$Text)
    # r26: in free text the authority span runs to the first '/' or line end, and stops before the next 'scheme://' (two urls on one line are judged apart). A span whose
    # userinfo part (before its last '@') holds '@', '?', '#' or '\' is not the authority Git contacts: it is printed 'scheme://***', never '***@<a host after it>'.
    $s = [regex]::Replace("$Text", '(?im)([a-z][a-z0-9+.\-]*://)((?:(?![a-z][a-z0-9+.\-]*://)[^/\r\n])*)', {
            param($m)
            $span = $m.Groups[2].Value; $at = $span.LastIndexOf('@')
            if ($at -ge 0 -and $span.Substring(0, $at) -match '[@?#\\]') { return $m.Groups[1].Value + '***' }
            return $m.Value
        })
    $s = [regex]::Replace($s, '(?im)([a-z][a-z0-9+.\-]*://)[^/\r\n]*@', '$1***@')
    return ([regex]::Replace($s, '(?im)([a-z][a-z0-9+.\-]*://[^\r\n?#]*)[?#][^\r\n]*', '$1?***'))
}

# MINI3-CUTOVER-CREDENTIAL-DETECTOR-DENY-BY-DEFAULT-1 S3: the secret PARTS of every url this run hands to git or prints. Git can echo a url WITHOUT its scheme (a file://
# clone that fails prints "fatal: '/C:/r.git?token=x' does not appear to be a git repository"), and ConvertTo-RedactedUrlText keys on 'scheme://', so it saw no url at
# all and the token reached the log and the console. Register-UrlSecretParts records, for each 'scheme://' url in a text: the text after its first '?' or '#' (to the end
# of the line), and the userinfo before the authority's last '@' when it holds a ':' (user:password: the whole userinfo and the password) or the scheme is http(s) (a token
# used as the user). Write-Log replaces every recorded part with '***' in every line, whatever framing it stands in.
# r1 adversary A4: git percent-DECODES a url before it echoes it ('?token=fake%2Dtoken' is printed '?token=fake-token'), so every part is recorded as written AND decoded.
# r1 adversary A9: a part WITH its delimiter ('?t=x', '#f', 'u:pw@') is recorded at any length (the delimiter keeps it from matching an ordinary word); a bare part (the
# query without its '?', a password alone) only from 6 characters on, so a short one never blanks ordinary words in the log.
# r1 adversary A5: Write-Log applies the scheme rule (ConvertTo-RedactedUrlText) FIRST and the recorded parts after it, so a recorded part that is also a scheme or a host
# ('?https:') can never break the url apart before the scheme rule has redacted it.
$script:UrlSecretParts = [System.Collections.Generic.List[string]]::new()
# r2 pass 4 A2 (defect class: a short secret piece dropped by a length filter): a piece that FOLLOWS a split ('abc' in '?t=%0Aabc') starts the line git prints after the
# break, or follows the mid-line byte. It is recorded as a HEAD at any length; Write-Log redacts a head (and the rest of its word) only where it starts a line or follows
# a redacted part, so a short head never blanks ordinary words elsewhere.
$script:UrlSecretHeads = [System.Collections.Generic.List[string]]::new()
$script:UrlSecretAnchors = [System.Collections.Generic.List[string]]::new()
$script:UrlRedactTimeout = [TimeSpan]::FromSeconds(2)   # r4 (adversary pass 9 A2): the match bound of every pattern rule in Write-Log
# r1 adversary pass 2 A2: a decoded part can hold a line break ('%0A': git's output is split there) or a byte that is not UTF-8 ('%FF'), so the part is also decoded
# byte by byte (Latin-1) and every piece between two characters that are not printable ASCII is recorded on its own (from 6 characters on).
function Add-UrlSecretPart([string]$Part, [int]$MinLength = 6) {
    $latin = [regex]::Replace("$Part", '%([0-9A-Fa-f]{2})', { param($m) [string][char][Convert]::ToInt32($m.Groups[1].Value, 16) })
    $forms = @("$Part", $(try { [Uri]::UnescapeDataString("$Part") } catch { "$Part" }), $latin)
    # r2 (pass 3 A5): a piece that still carries the part's own delimiter ('?t=x' before a decoded line break, 'u:pw@' after one) keeps the delimiter's minimum length
    $forms += @($forms | ForEach-Object { $_ -split '[^\x20-\x7E]+' } | Where-Object { $_.Length -ge 6 -or ($MinLength -lt 6 -and $_.Length -ge [Math]::Max(1, $MinLength) -and $_ -match '^[?#].|.@$') })
    foreach ($f in @($forms)) {
        $pieces = @($f -split '[^\x20-\x7E]+')
        for ($k = 1; $k -lt $pieces.Count; $k++) { $h = $pieces[$k].Trim(); if ($h -and -not $script:UrlSecretHeads.Contains($h)) { $script:UrlSecretHeads.Add($h) } }
    }
    foreach ($p in $forms) {
        if ($p.Length -ge [Math]::Max(1, $MinLength) -and -not $script:UrlSecretParts.Contains($p)) { $script:UrlSecretParts.Add($p) }
    }
}
function Register-UrlSecretParts {
    param([string]$Text)
    foreach ($m in [regex]::Matches("$Text", '(?i)([a-z][a-z0-9+.\-]*)://([^\r\n]*)')) {
        $rest = $m.Groups[2].Value
        $q = $rest.IndexOfAny([char[]]@('?', '#'))
        if ($q -ge 0) {
            Add-UrlSecretPart $rest.Substring($q + 1).TrimEnd(); Add-UrlSecretPart $rest.Substring($q).TrimEnd() 2
            # r2 pass 5 A2/A3 (defect class: matching the secret by its own spelling, which git may print differently): the text BEFORE the '?' or '#' (the path git echoes
            # without the scheme) is an ANCHOR, as written and decoded; Write-Log drops everything after an anchor's '?' or '#' to the end of the line, exactly as the
            # scheme rule does for a 'scheme://' url, whatever bytes, embedded urls or rewritten text follow.
            $anc = $rest.Substring(0, $q)
            # git prints a file:// path with its leading '/' ('/C:/r.git?x') or without it ('C:/r.git#x', the fragment form), and prints a '%XX' in the path as written,
            # decoded, as a replacement character or as the bare hex digits ('ABSENT%80' is printed 'ABSENT80', r2 pass 6 A2). The anchor is therefore a PATTERN: the
            # leading '/' optional, and each '%XX' any run of up to four characters.
            # r3 pass 7 A1 (defect class: the anchor guessed which characters a decoded '%XX' can print): git prints a decoded '%20' as a blank, '%27' and '%22' as quotes,
            # so a '%XX' stands for ANY run of up to four characters but a line break. A '%XX' that decodes to a control byte ('%0A', '%0D') can BREAK the line git prints:
            # the path after it starts a later line, so that tail is an anchor of its own at the start of a line (blanks allowed before it, as Invoke-Native indents).
            $core = $anc.TrimStart('/')
            if ($core.Length -ge 2) {
                $wild = '[^\r\n]{0,4}?'
                $bits = @([regex]::Split($core, '(%[0-9A-Fa-f]{2})'))
                $pats = @('/?' + ((@(for ($k = 0; $k -lt $bits.Count; $k += 2) { [regex]::Escape($bits[$k]) })) -join $wild))
                for ($k = 1; $k -lt $bits.Count; $k += 2) {
                    $byte = [Convert]::ToInt32($bits[$k].Substring(1), 16)
                    if ($byte -lt 0x20 -or $byte -eq 0x7F) { $pats += '(?m)^\s*' + ((@(for ($t = $k + 1; $t -lt $bits.Count; $t += 2) { [regex]::Escape($bits[$t]) })) -join $wild) }
                }
                foreach ($pat in $pats) { if (-not $script:UrlSecretAnchors.Contains($pat)) { $script:UrlSecretAnchors.Add($pat) } }
            }
            # r2 pass 4 A3 (defect class: redaction-order dependence): the scheme rule runs first and rewrites an EMBEDDED url ('&redirect=https://h/x?q=1' becomes
            # '...https://h/x?***'), so the whole registered part no longer matches. Everything up to and including each embedded 'scheme://' survives that rule unchanged,
            # so each such prefix is recorded too.
            foreach ($em in [regex]::Matches($rest.Substring($q), '(?i)[a-z][a-z0-9+.\-]*://')) {
                $pre = $rest.Substring($q, $em.Index + $em.Length)
                Add-UrlSecretPart $pre 2; Add-UrlSecretPart $pre.Substring(1)
            }
        }
        $sl = $rest.IndexOfAny([char[]]@('/', '?', '#'))
        $auth = $(if ($sl -ge 0) { $rest.Substring(0, $sl) } else { $rest })
        $at = $auth.LastIndexOf('@')
        if ($at -le 0) { continue }
        $ui = $auth.Substring(0, $at)
        $colon = $ui.IndexOf(':')
        if ($colon -ge 0) { Add-UrlSecretPart ($ui + '@') 2; Add-UrlSecretPart $ui; Add-UrlSecretPart $ui.Substring($colon + 1) }
        elseif ($m.Groups[1].Value -match '^(?i)https?$') { Add-UrlSecretPart ($ui + '@') 2; Add-UrlSecretPart $ui }
    }
}

# r4 (sol r3 A2, defect class: matching a secret by a spelling git may print differently). Git prints a decoded control byte as a line break and a high byte as itself, a
# replacement character or its bare hex digits ('?t=%0A%80qzv' gave a continuation line '80qzv' that no registered spelling matched), so no finite list of spellings is
# known to be complete. FAIL CLOSED instead: true when a text holds a 'scheme://' url that carries a secret part (a query, a fragment or userinfo before an '@') and whose
# text after the scheme, as written or with every '%XX' decoded byte by byte, holds any character outside printable ASCII. Invoke-Native (and the lease read) then
# withholds the child's whole output from the log and the console, printing only how many lines were withheld.
function Test-UrlSecretUnprintable([string]$Text) {
    foreach ($m in [regex]::Matches("$Text", '(?i)[a-z][a-z0-9+.\-]*://([^\r\n]*)')) {
        $rest = $m.Groups[1].Value
        $sl = $rest.IndexOfAny([char[]]@('/', '?', '#'))
        $auth = $(if ($sl -ge 0) { $rest.Substring(0, $sl) } else { $rest })
        if ($rest.IndexOfAny([char[]]@('?', '#')) -lt 0 -and $auth.IndexOf('@') -lt 0) { continue }
        $latin = [regex]::Replace($rest, '%([0-9A-Fa-f]{2})', { param($x) [string][char][Convert]::ToInt32($x.Groups[1].Value, 16) })
        if ($rest -match '[^\x20-\x7E]' -or $latin -match '[^\x20-\x7E]') { return $true }
    }
    # a literal line break inside the argument itself (the url continues on the next line of the text)
    return ("$Text" -match '(?i)[a-z][a-z0-9+.\-]*://[^\r\n]*[\r\n]')
}

function Write-Log {
    param([string]$Message, [ValidateSet('INFO', 'WARN', 'ERROR', 'MANUAL', 'OK')][string]$Level = 'INFO')
    # r17 F2: the one sink for the console and the setup log; no line it writes carries a URL's userinfo or query string, whichever caller printed the URL
    # (a remote-mismatch refusal, a native command line, git's own error text quoting a remote)
    $Message = ConvertTo-RedactedUrlText $Message
    # r4 (adversary pass 9 A2, defect class: attacker-shaped regex work in the sink): an anchor is a PATTERN built from a url ('a%61' x 128 gives 128 ambiguous wildcards,
    # exponential backtracking on the path git echoes). Every pattern rule below runs under a match timeout; a timeout withholds the WHOLE line (fail closed), never a
    # partly redacted one.
    try {
        # r2 pass 5 A2/A3: after the scheme rule (r1 A5 order), an anchor's '?' or '#' drops the rest of the line
        foreach ($a in @($script:UrlSecretAnchors | Sort-Object Length -Descending)) { $Message = [regex]::Replace($Message, '(' + $a + ')[?#][^\r\n]*', '$1?***', [System.Text.RegularExpressions.RegexOptions]::None, $script:UrlRedactTimeout) }   # $a is a pattern (Register-UrlSecretParts)
        # DENY-BY-DEFAULT-1 S3: then every registered url secret part, wherever it stands (git's echo of a url without its scheme included); longest first (r1 A5: after the scheme rule)
        foreach ($p in @($script:UrlSecretParts | Sort-Object Length -Descending)) { $Message = $Message.Replace($p, '***') }
        # r2 pass 4 A2: a recorded HEAD (and the rest of its word) where it starts the line or follows a redacted part
        foreach ($h in @($script:UrlSecretHeads | Sort-Object Length -Descending)) { $Message = [regex]::Replace($Message, '(^\s*|\*\*\*[^\s''"]*?)' + [regex]::Escape($h) + '[^\s''"]*', '$1***', [System.Text.RegularExpressions.RegexOptions]::None, $script:UrlRedactTimeout) }
    } catch {
        $tx = $_.Exception; $timedOut = $false
        while ($tx) { if ($tx -is [System.Text.RegularExpressions.RegexMatchTimeoutException]) { $timedOut = $true }; $tx = $tx.InnerException }
        if (-not $timedOut) { throw }
        $Message = '(line withheld: its url-secret redaction exceeded the time bound, fail closed)'
    }
    $line = '{0} [{1}] {2}' -f (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'), $Level, $Message
    if (-not $isGate) {
        $color = @{ INFO = 'Gray'; WARN = 'Yellow'; ERROR = 'Red'; MANUAL = 'Cyan'; OK = 'Green' }[$Level]
        Write-Host $line -ForegroundColor $color
    }
    # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1 r6: a MANUAL follow-up is remembered BEFORE the append, so a log that cannot be written does not lose it
    if ($Level -eq 'MANUAL') { $script:Manual.Add($Message) }
    # AppendAllText bypasses -WhatIf on purpose: a dry run still leaves its log.
    # r6 (sol r5, hardening): an ERROR line is the line of a failure the caller registers right after it (Write-Log ... 'ERROR'; $script:Failures.Add(...), at every phase). A log that cannot be written
    # (a full disk, a locked file, a folder at the log's name) must not throw there and skip that registration, so the append of an ERROR line never throws; every other level still does.
    try { [IO.File]::AppendAllText($script:LogFile, $line + [Environment]::NewLine) }
    catch { if ($Level -ne 'ERROR') { throw } }
}

# IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1 r5: a failure is REGISTERED first and its line logged after, and a log that cannot be written (a full disk, a locked file) never undoes the
# registration: the run still ends with the precise typed failure (exit 1), never with only a thrown append or the caller's generic record.
function Add-TypedFailure {
    param([string]$Failure, [string]$Line, [string]$Level = 'ERROR')
    $script:Failures.Add($Failure)
    Write-LogSafe $Line $Level
}

# r6 (sol r5): a log line whose failure to write must never interrupt the run. Every progress or notice line of the Import phase goes through it, so a log that turns unwritable mid-run (a full disk, a
# folder at its name) cannot throw before a failure is registered, or out of a step that has not yet released its backup handles.
function Write-LogSafe {
    param([string]$Message, [string]$Level = 'INFO')
    try { Write-Log $Message $Level } catch { }
}

function Invoke-Step {
    param([string]$Description, [scriptblock]$Action)
    if ($script:Cmdlet.ShouldProcess($env:COMPUTERNAME, $Description)) {
        Write-LogSafe "DO   $Description"   # r6: an opening line that cannot be logged does not stop the step
        try { & $Action } catch {
            Add-TypedFailure -Failure $Description -Line "FAIL $Description :: $($_.Exception.Message)"
        }
    } else {
        Write-LogSafe "SKIP (WhatIf) $Description"
    }
}

# r17 F3 (sol B5; catalogue T-01; card SETUP-MLVWS-GIT-TRACE-SCRUB-1 folded here): the ONE route for a native child that may run git. Every GIT_TRACE* variable
# (GIT_TRACE, GIT_TRACE2, GIT_TRACE2_EVENT, GIT_TRACE2_PERF, GIT_TRACE_PACKET, GIT_TRACE_PERFORMANCE, GIT_TRACE_SETUP, GIT_TRACE_CURL, GIT_TRACE_PACK_ACCESS,
# GIT_TRACE_SHALLOW, GIT_TRACE_REFS, GIT_TRACE_FSMONITOR and any other GIT_TRACE* name) is removed from the process environment the child inherits, so a trace
# destination that names a tracked file is never appended to (Export promises it never modifies a source file); the parent's values are restored in a finally.
# [Environment] is used, not Remove-Item Env:, so -WhatIf cannot leave the variables in place. The script block's output (and $LASTEXITCODE) pass through unchanged.
# Its locals carry a '__gitTrace' prefix: the script block runs in a child of THIS scope (PowerShell scoping is dynamic), so a plain name ($k, $saved) would shadow a
# caller's variable of the same name inside the block.
function Invoke-GitTraceScrubbed {
    param([scriptblock]$__gitTraceBlock)
    $__gitTraceSaved = @{}
    foreach ($__gitTraceKey in @([Environment]::GetEnvironmentVariables('Process').Keys)) { if ("$__gitTraceKey" -match '^(?i)GIT_TRACE') { $__gitTraceSaved["$__gitTraceKey"] = [Environment]::GetEnvironmentVariable("$__gitTraceKey", 'Process') } }
    try {
        foreach ($__gitTraceKey in @($__gitTraceSaved.Keys)) { [Environment]::SetEnvironmentVariable($__gitTraceKey, $null, 'Process') }
        & $__gitTraceBlock
    } finally {
        foreach ($__gitTraceKey in @($__gitTraceSaved.Keys)) { [Environment]::SetEnvironmentVariable($__gitTraceKey, $__gitTraceSaved[$__gitTraceKey], 'Process') }
    }
}

function Invoke-Native {
    # Runs a native command, logs its output, throws on a non-zero exit unless -AllowFail.
    # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1 r6 (sol r5, hardening): -TimeoutSec (> 0) bounds the wait. A child that has not exited by then is killed (it is this function's own child, never
    # another process) and the call throws '<exe> did not finish within N s', so a read that stalls inside the child can no longer hold the run for ever; 0 (the default) keeps the unbounded call.
    param([string]$Exe, [string[]]$Arguments, [switch]$AllowFail, [int[]]$OkCodes = @(0), [int]$TimeoutSec = 0)
    # r10 pass 7 A5: a caller (or profile) with $PSNativeCommandUseErrorActionPreference = $true would make a non-zero exit throw before -AllowFail and
    # -OkCodes are consulted (robocopy's normal exit 1 included). This function owns exit-code handling, so it turns that off for its own scope.
    $PSNativeCommandUseErrorActionPreference = $false
    foreach ($a in @($Arguments)) { Register-UrlSecretParts $a }   # DENY-BY-DEFAULT-1 S3: before the command line and before anything the child echoes back
    Write-LogSafe ("  > {0} {1}" -f $Exe, ($Arguments -join ' '))   # r6 (adversary pass 1 A3): a log that cannot be written never stops the child (nor, below, hides its exit code)
    # r4 (sol r3 A2): an argument whose url secret holds a byte git may print in an unknown form: the child's output is withheld whole (fail closed)
    $withhold = @(@($Arguments) | Where-Object { Test-UrlSecretUnprintable $_ }).Count -gt 0
    if ($TimeoutSec -gt 0) {
        $psi = [System.Diagnostics.ProcessStartInfo]::new($Exe)
        foreach ($a in @($Arguments)) { $psi.ArgumentList.Add($a) }
        $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
        # r7 (adversary pass 1 A1): a native command run by PowerShell follows PowerShell's location (a relative -BundlePath is read from there); a child started here follows the process directory unless told
        $psLoc = Get-Location
        if ($psLoc.Provider.Name -eq 'FileSystem') { $psi.WorkingDirectory = $psLoc.ProviderPath }
        # r7 (sol r6 T-01): started through the same trace scrubber as the unbounded launch, so a GIT_TRACE* destination the parent holds is not inherited (the child may run git)
        $child = Invoke-GitTraceScrubbed { [System.Diagnostics.Process]::Start($psi) }
        try {
            $outTask = $child.StandardOutput.ReadToEndAsync(); $errTask = $child.StandardError.ReadToEndAsync()
            if (-not $child.WaitForExit([int][Math]::Min([long]$TimeoutSec * 1000, [long][int]::MaxValue))) {   # clamped: the wait takes an Int32 of milliseconds (adversary pass 2 A11)
                # r7 (sol r6 F-02): the kill is checked, not assumed. A kill that threw, or a child still alive after a short wait, is reported as not stopped.
                $killWhy = ''
                try { if ($script:NativeKillHook) { & $script:NativeKillHook $child } else { $child.Kill($true) } } catch { $killWhy = $_.Exception.Message }
                $stopWait = $(if ($script:NativeStopWaitSec) { [int]$script:NativeStopWaitSec } else { 10 })
                $stopped = $false
                try { $stopped = $child.WaitForExit($stopWait * 1000) } catch { $stopped = $false }
                # r7 (adversary pass 1 A7): a kill that FAILED is reported even when the child then exited by itself (a process it started may still run)
                if ($stopped -and -not $killWhy) { throw "$Exe did not finish within $TimeoutSec s (it was stopped)" }
                if ($stopped) { throw "$Exe did not finish within $TimeoutSec s; the kill failed ($killWhy), the child exited on its own, and a process it started may still be running" }
                throw "$Exe did not finish within $TimeoutSec s and could NOT be stopped (it may still be running$(if ($killWhy) { "; the kill failed: $killWhy" }))"
            }
            $child.WaitForExit()
            # r7 (sol r6 F-02): the child has exited, but a descendant it started can keep the output pipes open; the read of them has its own bound (30 s) instead of waiting for ever
            $grace = $(if ($script:NativeOutputGraceSec) { [int]$script:NativeOutputGraceSec } else { 30 })
            if (-not [System.Threading.Tasks.Task]::WaitAll([System.Threading.Tasks.Task[]]@($outTask, $errTask), $grace * 1000)) {
                throw "$Exe exited but its output was still open after $grace s (a process it started may hold the pipe); the output was not collected"
            }
            $out = @(($outTask.Result + $errTask.Result) -split "\r?\n")
            $code = $child.ExitCode
        } finally { $child.Dispose() }
    } else {
        $out = Invoke-GitTraceScrubbed { & $Exe @Arguments 2>&1 }   # r17 F3: no inherited GIT_TRACE* destination
        $code = $LASTEXITCODE
    }
    if ($withhold) {
        $nOut = @(@($out) | Where-Object { "$_".Trim() }).Count
        if ($nOut -gt 0) { Write-LogSafe ("    ({0} line(s) of output withheld: an argument carries a url secret with a byte outside printable ASCII, which the child may print in a form this log cannot redact)" -f $nOut) }
    } else {
        foreach ($o in @($out)) { if ("$o".Trim()) { Write-LogSafe ("    {0}" -f "$o".TrimEnd()) } }
    }
    if ($OkCodes -notcontains $code -and -not $AllowFail) { throw "$Exe exited $code" }
    return $code
}

function Test-IsAdmin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Update-SessionPath {
    $m = [Environment]::GetEnvironmentVariable('Path', 'Machine')
    $u = [Environment]::GetEnvironmentVariable('Path', 'User')
    $env:Path = ($m, $u, "$env:APPDATA\npm", "$env:LOCALAPPDATA\Python\bin" | Where-Object { $_ }) -join ';'
}

function Get-PwshPath {
    $p = 'C:\Program Files\PowerShell\7\pwsh.exe'
    if (Test-Path -LiteralPath $p) { return $p }
    $c = Get-Command pwsh -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    return $null
}

function Invoke-Robocopy {
    # Robocopy exit codes 0-7 are success. Never /MIR or /PURGE: a re-run must not delete anything.
    param([string]$From, [string]$To, [string[]]$Files = @(), [string[]]$Extra = @())
    if (-not (Test-Path -LiteralPath $From)) { Write-LogSafe "  (absent, skipped) $From" 'WARN'; return }
    $robo = Join-Path $env:SystemRoot 'System32\robocopy.exe'
    $robocopyArgs = @($From, $To) + $Files + @('/R:1', '/W:1', '/NP', '/NFL', '/NDL', '/NJH', '/NJS', '/XJ') + $Extra
    [void](Invoke-Native -Exe $robo -Arguments $robocopyArgs -OkCodes @(0, 1, 2, 3, 4, 5, 6, 7))
}

function Write-AsciiFile([string]$Path, [string]$Text) {
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $Path))
    [IO.File]::WriteAllText($Path, $Text, [Text.Encoding]::ASCII)
}

# ---------------------------------------------------------------------------------------------
# Hub lease: one host drives the board. A git ref on the fork is the shared, atomic token.
# Acquire and release are deliberate (owner or hub), never automatic; staleness never transfers it.
# ---------------------------------------------------------------------------------------------
# r22 (fable key3 r21 B2 = opus r21 H1; HUB RULING 20261117T1152Z rule 2): a configured value is read RAW. 'git config -z' ends each value with a NUL, and the bytes are taken
# off the child's stdout untouched: PowerShell's native-output line framing split a pushurl 'X<LF>X' into two urls and dropped a CR before the LF. Strict UTF-8 (a byte that is
# not UTF-8 is a failure, never a replacement character that two different values share). -Regexp reads 'git config -z --get-regexp' records ('<key><LF><value>').
# An unset key is an empty list; a failed read throws GIT_CONFIG_READ_FAILED (never an empty list).
function Get-GitConfigValuesRaw {
    # -Local (SSH-PUSHURL-1 pass 2 A3): only the repository's own config file; without it git merges the system, global and repository values (and a value outside the repository is not seen by a Codex lane with another HOME)
    # -List (SSH-PUSHURL-1 pass 5 A2): 'git config -z --list --show-scope --show-origin', every key of every scope in ONE git run (the tokens come in threes: <scope>, <origin> as 'file:<path>',
    # and <key><LF><value>; r3 A1: the origin tells a value of the repository's own config file from one that an include.path file brought in, which git labels with the including file's scope); -Key is not used
    param([string]$RepoDir, [string]$Key, [switch]$Regexp, [switch]$Local, [switch]$List)
    $psi = [System.Diagnostics.ProcessStartInfo]::new('git')
    $cfgArgs = @('-C', $RepoDir, 'config', '-z') + $(if ($List) { @('--list', '--show-scope', '--show-origin') } else { @($(if ($Local) { @('--local') } else { @() })) + @($(if ($Regexp) { '--get-regexp' } else { '--get-all' }), $Key) })
    foreach ($a in $cfgArgs) { $psi.ArgumentList.Add($a) }
    $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.CreateNoWindow = $true
    $proc = Invoke-GitTraceScrubbed { [System.Diagnostics.Process]::Start($psi) }   # r17 F3: the child inherits no GIT_TRACE* destination
    $ms = [IO.MemoryStream]::new()
    try {
        $errTask = $proc.StandardError.ReadToEndAsync()
        $proc.StandardOutput.BaseStream.CopyTo($ms)
        $proc.WaitForExit()
        $errText = "$($errTask.Result)".Trim(); $code = $proc.ExitCode
    } finally { $proc.Dispose() }
    if ($code -eq 1 -and $ms.Length -eq 0) { return [string[]]@() }   # the key is not set
    if ($code -ne 0) { throw "GIT_CONFIG_READ_FAILED git config $Key exited $code ($errText)" }
    $bytes = $ms.ToArray()
    if ($bytes.Length -eq 0 -or $bytes[$bytes.Length - 1] -ne 0) { throw "GIT_CONFIG_READ_FAILED git config -z $Key printed no NUL-terminated value" }
    try { $text = [Text.UTF8Encoding]::new($false, $true).GetString($bytes, 0, $bytes.Length - 1) } catch { throw "GIT_CONFIG_READ_FAILED git config $Key holds bytes that are not UTF-8" }
    return [string[]]$text.Split([char]0)
}

# r22: true when a remote url may not be compared or used at all: a control character (U+0000-U+001F or U+007F, CR and LF included) or a leading '-' (git would read it as an option)
function Test-RemoteUrlUnsafe([string]$Url) { return ("$Url" -match '[\x00-\x1F\x7F]' -or "$Url".StartsWith('-')) }

# r22: a remote url as a log line may show it: redacted (Get-RedactedRemoteUrl) and every control character printed as \xNN, so a CR or LF can never split or hide the line
function Format-RemoteUrlForLog([string]$Url) { return [regex]::Replace((Get-RedactedRemoteUrl $Url), '[\x00-\x1F\x7F]', { param($m) '\x{0:X2}' -f [int][char]$m.Value }) }

# r22 (HUB RULING 20261117T1152Z rules 1-2): remote <Name>'s urls, read raw ONCE. Fetch = the first remote.<name>.url (what git fetch uses); Push = every remote.<name>.pushurl, or
# every url when no pushurl is set (what git push uses). Rules = the url.<base>.insteadOf / pushInsteadOf prefixes: 'git remote get-url' used to apply them, a raw value does not,
# so a value one of them rewrites is refused by Get-RemoteUrlRefusal (Git would connect somewhere the check never saw).
function Get-RemoteUrlsRaw {
    param([string]$RepoDir, [string]$Name)
    $urls = @(Get-GitConfigValuesRaw -RepoDir $RepoDir -Key "remote.$Name.url")
    $push = @(Get-GitConfigValuesRaw -RepoDir $RepoDir -Key "remote.$Name.pushurl")
    if ($push.Count -eq 0) { $push = $urls }
    $ctx = Get-RemoteUrlContext -RepoDir $RepoDir
    return @{ Fetch = $(if ($urls.Count) { $urls[0] } else { '' }); Push = [string[]]$push; Rules = $ctx.Rules; Names = $ctx.Names }
}

# r23 (adversary pass 26 on ae45ed76, A1/A2): what Git applies to a url ARGUMENT before it connects, read raw. Rules = every url.<base>.insteadOf / pushInsteadOf prefix.
# Names = every configured remote name (the subsection of any remote.<name>.* key; r26: a legacy remotes/ or branches/ entry in the common or per-worktree git dir is
# no longer listed here but refused outright, LEASE_LEGACY_REMOTE_ALIAS_PRESENT): git fetch / ls-remote / push
# read their url argument as a remote NAME first, so a url string that is also a remote name would be resolved to that remote's url / pushurl, never the url that was checked.
# -RepoDir may be a directory outside any repository (an initial clone): the global, system and command-scope rules are read there and Names is then empty.
function Get-RemoteUrlContext {
    # r26: -RulesOnly is for an initial clone's probe directory (Get-CloneProbeDir), which need not be a repository: its callers use Rules only, so no Names census is taken
    param([string]$RepoDir, [switch]$RulesOnly)
    $rules = @(Get-GitConfigValuesRaw -RepoDir $RepoDir -Key '^url\..*\.(insteadof|pushinsteadof)$' -Regexp | ForEach-Object { $nl = $_.IndexOf("`n"); if ($nl -ge 0) { $_.Substring($nl + 1) } else { '' } })
    if ($RulesOnly) { return @{ Rules = [string[]]$rules; Names = [string[]]@() } }
    $names = [Collections.Generic.List[string]]::new()
    foreach ($rec in @(Get-GitConfigValuesRaw -RepoDir $RepoDir -Key '^remote\.' -Regexp)) {
        $k = "$rec"; $nl = $k.IndexOf("`n"); if ($nl -ge 0) { $k = $k.Substring(0, $nl) }
        $dot = $k.LastIndexOf('.'); if ($dot -gt 7) { $names.Add($k.Substring(7, $dot - 7)) }
    }
    # r26 (sol r25 B1; HUB RULING fail closed): Git reads legacy aliases from remotes/<name> and branches/<name> of the COMMON git dir, which in a linked worktree is not
    # '$RepoDir\.git' (a file there): the r23 census missed them and a url string could resolve as an alias while the guard compared the literal. Alias files are no longer
    # parsed: ANY entry under remotes\ or branches\ of the common or the per-worktree git dir refuses typed LEASE_LEGACY_REMOTE_ALIAS_PRESENT (move it aside to proceed).
    Assert-NoLegacyRemoteAlias -RepoDir $RepoDir
    return @{ Rules = [string[]]$rules; Names = [string[]]$names.ToArray() }
}

# the legacy alias census of Get-RemoteUrlContext (r26), as a function of its own so the one-read SSH push url snapshot shares it: throws LEASE_LEGACY_REMOTE_ALIAS_PRESENT
function Assert-NoLegacyRemoteAlias {
    param([string]$RepoDir)
    foreach ($gd in @(Get-GitDirsResolved -RepoDir $RepoDir)) {
        foreach ($legacy in 'remotes', 'branches') {
            $ld = Join-Path $gd $legacy
            if (-not (Test-Path -LiteralPath $ld)) { continue }
            $entry = $(if (Test-Path -LiteralPath $ld -PathType Container) { @(Get-ChildItem -LiteralPath $ld -Force -ErrorAction Stop) | Select-Object -First 1 } else { Get-Item -LiteralPath $ld -Force -ErrorAction Stop })
            if ($entry) { throw "LEASE_LEGACY_REMOTE_ALIAS_PRESENT $($entry.FullName) is a legacy remote alias entry (refused, never parsed: Git could resolve a url argument through it; move it aside and re-run)" }
        }
    }
}

# r26 (sol r25 B1): the per-worktree and the common git dir of -RepoDir, as Git resolves them ('git rev-parse --path-format=absolute --git-dir --git-common-dir').
# A failed resolution, an answer that is not exactly two lines, or a path that is not a directory throws LEASE_GIT_DIR_UNRESOLVED (never an empty list: the census refuses).
function Get-GitDirsResolved {
    param([string]$RepoDir)
    $out = @(Invoke-GitTraceScrubbed { & git -C $RepoDir rev-parse --path-format=absolute --git-dir --git-common-dir 2>$null })
    $code = $LASTEXITCODE
    $dirs = @($out | ForEach-Object { "$_".TrimEnd("`r") } | Where-Object { $_ -ne '' })
    if ($code -ne 0 -or $dirs.Count -ne 2) { throw "LEASE_GIT_DIR_UNRESOLVED git rev-parse --git-dir --git-common-dir in $RepoDir exited $code with $($dirs.Count) path(s) (the legacy remote alias census is refused)" }
    foreach ($d in $dirs) { if (-not (Test-Path -LiteralPath $d -PathType Container)) { throw "LEASE_GIT_DIR_UNRESOLVED git dir '$d' of $RepoDir is not a directory (the legacy remote alias census is refused)" } }
    return [string[]]$dirs
}

# r23 A2: the directory an initial clone's rules are read in: the nearest existing ancestor of the clone destination, else the user profile. A repository there only adds rules
# (and names), so the check can refuse more, never less, than the clone itself would rewrite.
function Get-CloneProbeDir([string]$Dest) {
    $d = Split-Path -Parent $Dest
    while ($d -and -not (Test-Path -LiteralPath $d -PathType Container)) { $d = Split-Path -Parent $d }
    return $(if ($d) { $d } else { $env:USERPROFILE })
}

# r22: '' when every url may be compared and used; otherwise the typed REMOTE_URL_UNSAFE reason (a control character, a leading '-', or a url rewrite rule that matches it)
# r23 A1: or a url string that is also the name of a configured remote (-Names; compared case-insensitively, so a case-folding file system can only refuse more)
function Get-RemoteUrlRefusal {
    param([string[]]$Urls, [string[]]$Rules, [string[]]$Names)
    foreach ($u in @($Urls)) {
        if (Test-RemoteUrlUnsafe $u) { return "REMOTE_URL_UNSAFE $(Format-RemoteUrlForLog $u) holds a control character or starts with '-' (refused, never compared)" }
        foreach ($r in @($Rules)) { if ("$u".StartsWith("$r", [StringComparison]::Ordinal)) { return "REMOTE_URL_UNSAFE $(Format-RemoteUrlForLog $u) is rewritten by a url.<base>.insteadOf/pushInsteadOf rule (refused: Git would not connect to the url that was checked)" } }
        foreach ($n in @($Names)) { if ([string]::Equals("$u", "$n", [StringComparison]::OrdinalIgnoreCase)) { return "REMOTE_URL_UNSAFE $(Format-RemoteUrlForLog $u) is also the name of a configured remote (refused: Git would resolve it as that remote, not as the url that was checked)" } }
    }
    return ''
}

function Get-HubLease {
    if (-not (Test-Path -LiteralPath (Join-Path $Repo '.git'))) { return @{ Error = "repo missing at $Repo" } }
    # r22 (sol r21 B1; HUB RULING 20261117T1152Z rule 1, check = use): the fetch url is read raw ONCE and the lease is read from that literal string, which is returned as Url;
    # no git call below resolves the remote NAME again (a configuration change in between can no longer move the read to another repository)
    try { $lr = Get-RemoteUrlsRaw -RepoDir $Repo -Name $LeaseRemote } catch { return @{ Error = "$($_.Exception.Message)" } }
    $url = $lr.Fetch
    if (-not $url) { return @{ Error = "remote '$LeaseRemote' has no url" } }
    $why = Get-RemoteUrlRefusal -Urls @($url) -Rules $lr.Rules -Names $lr.Names   # r23 A1: a url that is also a remote name is refused
    if ($why) { return @{ Error = $why } }
    Register-UrlSecretParts $url   # r4 (sol r3 A2 sibling): git's own error text may quote this url without its scheme; its secret parts are redacted in every later line
    $ls = Invoke-GitTraceScrubbed { & git -C $Repo ls-remote $url $LeaseRef 2>&1 }   # r17 F3: every native git call drops GIT_TRACE*
    if ($LASTEXITCODE -ne 0) {
        # r4 (sol r3 A2 sibling): the same fail-closed rule as Invoke-Native; the lines are joined here, so a continuation would not even start a line
        if (Test-UrlSecretUnprintable $url) { return @{ Error = "ls-remote failed (exit $LASTEXITCODE; its $(@($ls).Count) output line(s) withheld: the remote url carries a secret with a byte outside printable ASCII)" } }
        return @{ Error = "ls-remote failed: $($ls -join ' ')" }
    }
    $line = @($ls | Where-Object { "$_" -match '^[0-9a-f]{40}\s' }) | Select-Object -First 1
    if (-not $line) { return @{ Error = $null; Exists = $false; Sha = ''; Holder = ''; Data = $null; Url = $url } }
    $sha = ("$line" -split '\s+')[0]
    # r15 pass 14 A4 sibling: under -WhatIf the fetch (a write to the local lease ref and the object store) is not run; the lease is reported unread
    if ($WhatIfPreference) { return @{ Error = 'WhatIf: the lease content is not fetched (a dry run writes nothing)' } }
    Invoke-GitTraceScrubbed { & git -C $Repo fetch --quiet --no-tags $url "+${LeaseRef}:refs/hub-lease-local/mlv-app" 2>&1 } | Out-Null
    if ($LASTEXITCODE -ne 0) { return @{ Error = 'fetch of lease ref failed' } }
    $raw = Invoke-GitTraceScrubbed { & git -C $Repo show "${sha}:$LeaseFile" 2>&1 }
    if ($LASTEXITCODE -ne 0) { return @{ Error = "lease commit $sha has no $LeaseFile" } }
    try { $data = ($raw -join "`n") | ConvertFrom-Json } catch { return @{ Error = "lease JSON unreadable at $sha" } }
    return @{ Error = $null; Exists = $true; Sha = $sha; Holder = [string]$data.holder; Data = $data; Url = $url }
}

function Set-HubLease {
    param([string]$Holder, [hashtable]$Current, [string]$Reason)
    $doc = [ordered]@{
        schema = 'mlv-app/hub-lease/v1'
        holder = $Holder
        previousHolder = if ($Current.Exists) { $Current.Holder } else { '' }
        setBy = "$env:USERNAME@$env:COMPUTERNAME"
        setUtc = (Get-Date).ToUniversalTime().ToString('o')
        reason = $Reason
        rule = 'Only the holder runs board-driving tasks (MLV-HubAutopilot, FleetHeartbeatPublish, QualityLift, Fleet-HealthDaily). Release on the holder before acquiring elsewhere.'
    }
    $tmp = Join-Path $env:TEMP "hub-lease-$stamp.json"
    [IO.File]::WriteAllText($tmp, ($doc | ConvertTo-Json) + "`n", [Text.Encoding]::ASCII)
    $blob = ("$(Invoke-GitTraceScrubbed { & git -C $Repo hash-object -w --no-filters $tmp })").Trim()
    # A private temp index, not mktree on stdin: pwsh appends CRLF to piped native input, which would
    # land a carriage return in the tree entry name. The repo's real index and worktree are untouched.
    $idx = Join-Path $env:TEMP "hub-lease-index-$stamp"
    $oldIdx = $env:GIT_INDEX_FILE
    try {
        $env:GIT_INDEX_FILE = $idx
        Invoke-GitTraceScrubbed { & git -C $Repo update-index --add --cacheinfo "100644,$blob,$LeaseFile" }
        if ($LASTEXITCODE -ne 0) { throw 'update-index failed' }
        $tree = ("$(Invoke-GitTraceScrubbed { & git -C $Repo write-tree })").Trim()
    } finally {
        $env:GIT_INDEX_FILE = $oldIdx
        Remove-Item -LiteralPath $idx -ErrorAction SilentlyContinue
    }
    $msg = "hub-lease: holder=$(if ($Holder) { $Holder } else { '<released>' }) by $env:COMPUTERNAME"
    $commitArgs = @('-C', $Repo, '-c', "user.name=$GitName", '-c', "user.email=$GitEmail", 'commit-tree', $tree, '-m', $msg)
    if ($Current.Exists) { $commitArgs += @('-p', $Current.Sha) }
    $commitOut = @(Invoke-GitTraceScrubbed { & git @commitArgs 2>&1 })
    $commit = (@($commitOut | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] }) -join '').Trim()
    $commitErr = (@($commitOut | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] } | ForEach-Object { "$_" }) -join ' ').Trim()   # git's own reason, for the typed line
    # r17 pass 18 A4: every object the push publishes is proven first. A failed hash-object / write-tree / commit-tree (an empty -GitName, say: commit-tree exits 128
    # with empty stdout) used to leave '' here, and pushing ':<LeaseRef>' DELETES the lease branch while the log said the lease was acquired. Now it is typed and nothing is pushed.
    $objRx = '^[0-9a-f]{40}([0-9a-f]{24})?$'
    foreach ($o in @(@('hash-object', $blob), @('write-tree', $tree), @('commit-tree', $commit))) {
        if ("$($o[1])" -notmatch $objRx) { Remove-Item -LiteralPath $tmp -ErrorAction SilentlyContinue; throw "LEASE_OBJECT_FAILED git $($o[0]) gave no object id ('$($o[1])'$(if ($o[0] -eq 'commit-tree' -and $commitErr) { "; git: $commitErr" })); nothing was pushed, the lease ref is unchanged" }
    }
    if ($LASTEXITCODE -ne 0) { Remove-Item -LiteralPath $tmp -ErrorAction SilentlyContinue; throw "LEASE_OBJECT_FAILED git commit-tree exited $LASTEXITCODE; nothing was pushed, the lease ref is unchanged" }
    # r17 pass 19 A6: Get-HubLease reads the lease through the remote's FETCH url and a push goes to its PUSH url(s); a remote whose pushurl names another repository would
    # report the lease acquired while the fork stays unheld. Every push url must name the fetch url's repository, else LEASE_PUSH_URL_DIFFERS and nothing is pushed.
    # r22 (sol r21 B1, fable key3 r21 B2; HUB RULING 20261117T1152Z rules 1-2): the urls are read raw ONCE (Get-RemoteUrlsRaw). A value with a control character, a leading '-' or a
    # matching url rewrite rule is refused unread (REMOTE_URL_UNSAFE). The fetch url must be the very string the lease was read from ($Current.Url, set by Get-HubLease), and
    # every push url must name its repository. The push then goes to each CHECKED push url string, never to the remote name: git re-resolves a name, so a configuration change
    # after the check used to move the push to an unchecked repository while the lease was logged acquired.
    $refuse = { param($why) Remove-Item -LiteralPath $tmp -ErrorAction SilentlyContinue; throw "LEASE_PUSH_URL_DIFFERS remote '$LeaseRemote' $why; nothing was pushed, the lease ref is unchanged" }
    $lr = $null
    try { $lr = Get-RemoteUrlsRaw -RepoDir $Repo -Name $LeaseRemote } catch { & $refuse "could not be read ($($_.Exception.Message))" }
    $leaseFetchUrl = $lr.Fetch; $leasePushUrls = @($lr.Push)
    $unsafeWhy = Get-RemoteUrlRefusal -Urls (@($leaseFetchUrl) + $leasePushUrls) -Rules $lr.Rules -Names $lr.Names   # r23 A1
    if ($unsafeWhy) { & $refuse "($unsafeWhy)" }
    if ($Current.ContainsKey('Url') -and "$($Current.Url)" -cne $leaseFetchUrl) { & $refuse "reads from $(Format-RemoteUrlForLog $leaseFetchUrl) now, but the lease was read from $(Format-RemoteUrlForLog $Current.Url)" }
    if (-not $leaseFetchUrl -or $leasePushUrls.Count -eq 0 -or @($leasePushUrls | Where-Object { -not (Test-GitRemoteUrlSame $_ $leaseFetchUrl) }).Count -gt 0) {
        & $refuse "reads from $(Format-RemoteUrlForLog $leaseFetchUrl) but pushes to $((@($leasePushUrls | ForEach-Object { Format-RemoteUrlForLog $_ })) -join ', ')"
    }
    $expect = if ($Current.Exists) { $Current.Sha } else { '' }
    foreach ($pushUrl in $leasePushUrls) {
        [void](Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'push', '--porcelain', "--force-with-lease=${LeaseRef}:$expect", $pushUrl, "${commit}:$LeaseRef"))
    }
    Remove-Item -LiteralPath $tmp -ErrorAction SilentlyContinue
    Write-Log "lease now holder='$Holder' commit=$commit at $((@($leasePushUrls | ForEach-Object { Format-RemoteUrlForLog $_ })) -join ', ')" 'OK'
}

function Show-HubLease {
    $l = Get-HubLease
    if ($l.Error) { Write-Log "lease: UNKNOWN ($($l.Error))" 'WARN'; return $l }
    if (-not $l.Exists) { Write-Log 'lease: no lease ref yet (nobody holds it; acquire deliberately on the active hub)' 'WARN'; return $l }
    $who = if ($l.Holder) { $l.Holder } else { '<released>' }
    Write-Log ("lease: holder={0} setBy={1} setUtc={2} reason={3} sha={4}" -f $who, $l.Data.setBy, $l.Data.setUtc, $l.Data.reason, $l.Sha.Substring(0, 10))
    return $l
}

# ---------------------------------------------------------------------------------------------
# Phase: Host (OS settings that every multi-agent dev box needs)
# ---------------------------------------------------------------------------------------------
function Invoke-PhaseHost {
    Invoke-Step 'Enable Win32 long paths (LongPathsEnabled=1)' {
        Set-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\FileSystem' -Name LongPathsEnabled -Value 1 -Type DWord
    }
    if (-not $NoPowerChanges) {
        Invoke-Step 'Power: High performance plan, never sleep or hibernate on AC' {
            [void](Invoke-Native -Exe 'powercfg' -Arguments @('/setactive', '8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c') -AllowFail)
            foreach ($k in 'standby-timeout-ac', 'hibernate-timeout-ac', 'disk-timeout-ac') { [void](Invoke-Native -Exe 'powercfg' -Arguments @('/change', $k, '0')) }
        }
    } else { Write-Log 'power changes skipped (-NoPowerChanges)' }
    Invoke-Step 'Time sync: w32time automatic and resynced (lanes compare UTC stamps across hosts)' {
        Set-Service w32time -StartupType Automatic
        Start-Service w32time -ErrorAction SilentlyContinue
        [void](Invoke-Native -Exe 'w32tm' -Arguments @('/resync') -AllowFail)
    }
    Invoke-Step 'Execution policy RemoteSigned (LocalMachine)' {
        # Under -ExecutionPolicy Bypass the Process scope overrides the value just written, so Set-ExecutionPolicy
        # throws "Security error." even when the write landed (PC-MINI3 2026-11-13). Judge by read-back, not by the throw.
        try { Set-ExecutionPolicy -ExecutionPolicy RemoteSigned -Scope LocalMachine -Force -ErrorAction Stop } catch { Write-Log "  Set-ExecutionPolicy said: $($_.Exception.Message) (checking the value)" }
        $lm = Get-ExecutionPolicy -Scope LocalMachine
        if ($lm -notin 'RemoteSigned', 'Unrestricted', 'Bypass') { throw "LocalMachine execution policy is $lm after the set" }
        Write-Log "  LocalMachine execution policy = $lm" 'OK'
    }
    if ($PagefileMaxGB -gt 0) {
        Invoke-Step "Pagefile C:\pagefile.sys 8192 MB initial / $($PagefileMaxGB * 1024) MB max (reboot to apply)" {
            $cs = Get-CimInstance Win32_ComputerSystem
            if ($cs.AutomaticManagedPagefile) { Set-CimInstance -InputObject $cs -Property @{ AutomaticManagedPagefile = $false } }
            $pf = Get-CimInstance Win32_PageFileSetting -ErrorAction SilentlyContinue | Where-Object { $_.Name -ieq 'C:\pagefile.sys' }
            if (-not $pf) { $pf = New-CimInstance -ClassName Win32_PageFileSetting -Property @{ Name = 'C:\pagefile.sys' } }
            Set-CimInstance -InputObject $pf -Property @{ InitialSize = [uint32]8192; MaximumSize = [uint32]($PagefileMaxGB * 1024) }
        }
    } else { Write-Log 'pagefile left as is (pass -PagefileMaxGB N to set; the commit gate reads RAM + pagefile MAX)' }
    $winPs = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    if (-not $NoDefenderExclusions) {
        $paths = @($MlvTmp, $QtRoot, $Repo, (Join-Path $env:LOCALAPPDATA 'Temp\claude'))
        if ($MlvTmpTarget) { $paths += $MlvTmpTarget }
        Invoke-Step ("Defender path exclusions (via Windows PowerShell, where the Defender module is native): " + ($paths -join ', ')) {
            $list = ($paths | ForEach-Object { "'" + ($_ -replace "'", "''") + "'" }) -join ','
            [void](Invoke-Native -Exe $winPs -Arguments @('-NoProfile', '-NonInteractive', '-Command', "Add-MpPreference -ExclusionPath @($list)"))
        }
        Write-Log 'VIRTUAL-TEN manages Defender roots with C:\ProgramData\FleetDefender (imported by -Phase Import); Apply-DefenderRoots.ps1 there is the long-term owner of this list'
    } else { Write-Log 'Defender exclusions skipped (-NoDefenderExclusions)' }
}

# ---------------------------------------------------------------------------------------------
# Phase: Layout
# ---------------------------------------------------------------------------------------------
function Invoke-PhaseLayout {
    if ($MlvTmpTarget -and -not (Test-Path -LiteralPath $MlvTmp)) {
        Invoke-Step "Worktree root on $MlvTmpTarget with junction $MlvTmp" {
            [void][IO.Directory]::CreateDirectory($MlvTmpTarget)
            New-Item -ItemType Junction -Path $MlvTmp -Target $MlvTmpTarget | Out-Null
        }
    }
    foreach ($d in @($Workspace, $MlvTmp, "$MlvTmp\locks", "$MlvTmp\migrate-in", "$MlvTmp\codex-pin", $StateRoot, "$StateRoot\backups")) {
        if (-not (Test-Path -LiteralPath $d)) { Invoke-Step "Create $d" { [void][IO.Directory]::CreateDirectory($d) } }
    }
}

# ---------------------------------------------------------------------------------------------
# Phase: Packages
# ---------------------------------------------------------------------------------------------
function Install-WingetPackage {
    param([string]$Id, [string]$Label, [switch]$Optional, [string]$ManualHint = '')
    $listed = & winget list --id $Id -e --accept-source-agreements --disable-interactivity 2>&1
    if ($LASTEXITCODE -eq 0 -and (($listed -join "`n") -match [regex]::Escape($Id))) { Write-Log "present: $Label ($Id)" 'OK'; return }
    Invoke-Step "winget install $Label ($Id)" {
        $code = Invoke-Native -Exe 'winget' -Arguments @('install', '--id', $Id, '-e', '--silent', '--accept-package-agreements', '--accept-source-agreements', '--disable-interactivity') -AllowFail
        if ($code -ne 0) {
            $hint = if ($ManualHint) { $ManualHint } else { "install $Label by hand" }
            if ($Optional) { Write-Log "winget could not install $Label (exit $code): $hint" 'MANUAL' } else { throw "winget exit $code for $Id" }
        }
        # A fresh install edits the Machine/User PATH, not this process's; reload so later steps find the tool.
        Update-SessionPath
    }
}

# The version an installed codex.cmd reports itself; the folder name and the file prove none. Only for a file that is not there are both fields
# ''. When it could not be checked, started or read, was too late, failed, or did not name one version, Unverified holds the reason, and nothing
# may be installed over the file. The default -Pattern is the rule of Invoke-Lane.ps1: the word codex-cli once, at the start of a line. So is this one: a line of the error text that would be
# an answer by itself, with another version, makes the answer ambiguous, and so does the same version more than once there. An answer stands when its error text could not be read in time, or was longer than the 65536 characters whose whole lines are
# searched, and Note says so. -Arguments and -Pattern ask another program in the same way; with -NoStderr its answer counts only when the error
# stream ended in time with nothing but the white space that JSON knows. Seconds: how long an answer that counts took.
function Get-CodexCmdVersion {
    param([Parameter(Mandatory = $true)][string]$Exe, [int]$TimeoutSec = 30, [string[]]$Arguments = '--version', [switch]$NoStderr,
        [string]$Pattern = '\A(?=[\s\S]{0,4096}\z)(?!(?:[\s\S]*?codex-cli){2})(?:[\s\S]*[\r\n])?codex-cli[^\S\r\n]+([0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.]+)?)[^\S\r\n]*(?:[\r\n][\s\S]*)?\z')
    $r = [pscustomobject]@{ Version = ''; Unverified = ''; Seconds = 0.0; Note = '' }
    $child = $null; $ended = $false; $done = $false; $read = $false; $asked = "$(Split-Path -Leaf $Exe) $Arguments"
    # One limit from before the start until after the read. A process the child started can hold the pipe open after the child has ended.
    $clock = [System.Diagnostics.Stopwatch]::StartNew()
    $leftMs = { [int][Math]::Max(0, $TimeoutSec * 1000 - $clock.ElapsedMilliseconds) }
    try {
        $there = Test-Path -LiteralPath $Exe   # a folder there is no missing install either: it cannot be started
        if ((& $leftMs) -eq 0) { $r.Unverified = "$asked was not started: the check for the file did not return within $TimeoutSec s"; return $r }
        if (-not $there) { return $r }
        $psi = [System.Diagnostics.ProcessStartInfo]::new($Exe); foreach ($a in $Arguments) { $psi.ArgumentList.Add($a) }
        $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
        $child = Invoke-GitTraceScrubbed { [System.Diagnostics.Process]::Start($psi) }
        $out = $child.StandardOutput.ReadToEndAsync(); $err = $child.StandardError.ReadToEndAsync()
        $ended = $child.WaitForExit((& $leftMs)); $done = $ended -and $out.Wait((& $leftMs))
        $text = if ($done) { $out.Result } else { '' }
        $version = if ($done -and $child.ExitCode -eq 0 -and $text -match $Pattern) { $Matches[1] } else { '' }
        $start = { param($t) $t.Substring(0, [Math]::Min(4096, $t.Length)).Trim() }   # a text is cut before it is trimmed or formatted
        # Without -NoStderr the time of an answer is read here. The wait for the error text ends inside the limit and takes no answer back.
        $named = $version -and -not $NoStderr -and (& $leftMs) -gt 0; $took = [Math]::Round($clock.ElapsedMilliseconds / 1000.0, 1)
        $said = if (-not $ended) { '' } else {
            try {
                if (-not ($read = $err.Wait([Math]::Min(1000, (& $leftMs))))) { '[its error text was not read in time]' }
                elseif ($t = & $start $err.Result) { $t }
                elseif ($NoStderr -and $err.Result -notmatch '[^ \t\r\n]') { '' }   # JSON's white space is no error text, at any length
                elseif ($err.Result.Length -gt 4096) { '[its error text starts with 4096 blank characters]' }
                elseif ($NoStderr) { '[its error text is blank, but not empty]' } else { '' }
            } catch { "[its error text could not be read: $($_.Exception.GetBaseException().Message)]" } }
        $saw = if ($ended) { "(exit code $($child.ExitCode)) $(("$said $(& $start $text)".Trim() -replace '\s+', ' ') -replace '(?<=\A.{300}).+')".Trim() } else { '' }
        $lines = if ($named -and $read) { $err.Result } else { '' }; $cut = $lines.Length -gt 65536
        if ($cut) { $lines = $lines.Substring(0, $lines.LastIndexOfAny([char[]]"`r`n", 65535) + 1) }
        $also = [regex]::Match($lines, '(?i)(?:\A|[\r\n])codex-cli[^\S\r\n]+([0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.]+)?)[^\S\r\n]*(?=[\r\n]|\z)')
        if ($also.Success -and ($also.Groups[1].Value -cne $version -or ($also = $also.NextMatch()).Success)) {
            $other = if ($also.Groups[1].Value -ceq $version) { 'more than once' } else { $also.Groups[1].Value }
            $r.Unverified = "$asked gave an ambiguous answer (exit code 0): $version in its output and $other in its error text" -replace '(?<=\A.{300}).+'
        } elseif ($named) {
            $r.Version = $version; $r.Seconds = $took
            $r.Note = if (-not $read) { " $said" } elseif ($cut) { ' [its error text was searched only up to character 65536]' } else { '' }
        }
        elseif (-not $done -or (& $leftMs) -eq 0) { $r.Unverified = "$asked gave no answer within $TimeoutSec s$(if ($ended) { " $saw" })" }
        elseif ($version -and -not $said) { $r.Version = $version; $r.Seconds = $took }
        else { $r.Unverified = "$asked gave no usable answer $saw" }
    } catch { $r.Unverified = "$asked could not be started or read$(if ($ended) { " (exit code $($child.ExitCode))" }): $($_.Exception.GetBaseException().Message)" }
    if ($child -and -not $done) { try { $child.Kill($true) } catch { $r.Unverified += "; its processes could not be ended: $($_.Exception.GetBaseException().Message)" } }
    if ($child) { $child.Dispose() }
    return $r
}

function Invoke-PhasePackages {
    if (-not (Get-Command winget -ErrorAction SilentlyContinue)) {
        Write-Log 'winget missing: install "App Installer" from the Microsoft Store, then re-run' 'MANUAL'
        return
    }
    Install-WingetPackage 'Microsoft.PowerShell' 'PowerShell 7'
    Install-WingetPackage 'Git.Git' 'Git for Windows'
    Install-WingetPackage 'GitHub.cli' 'GitHub CLI'
    Install-WingetPackage 'Python.PythonInstallManager' 'Python install manager (py)' -Optional -ManualHint 'hooks expect %LOCALAPPDATA%\Python\bin\python.exe; install "Python Install Manager" from python.org'
    Install-WingetPackage 'OpenJS.NodeJS.LTS' 'Node.js LTS'
    Install-WingetPackage 'Microsoft.VisualStudioCode' 'VS Code'
    Install-WingetPackage 'Anthropic.Claude' 'Claude Desktop' -Optional -ManualHint 'download from https://claude.ai/download'
    Install-WingetPackage 'OpenAI.ChatGPT' 'ChatGPT desktop' -Optional -ManualHint 'install ChatGPT from the Microsoft Store'
    # NOT winget 'OpenAI.Codex': that id is the Codex CLI (0.168.0 on 2026-11-13), which lands on PATH ahead of the
    # npm codex and the lane pin (C:\mlvtmp\codex-pin\<CodexPinVersion>). Codex desktop comes from the Microsoft Store.
    Write-Log 'Codex desktop: install from the Microsoft Store (winget OpenAI.Codex is the CLI, not the desktop app; do not install it)' 'MANUAL'
    Install-WingetPackage 'Tailscale.Tailscale' 'Tailscale (reaches BACHELOR at bachelor.tail47abfa.ts.net)'
    Install-WingetPackage 'BurntSushi.ripgrep.MSVC' 'ripgrep'
    Install-WingetPackage '7zip.7zip' '7-Zip'
    Update-SessionPath

    if (Get-Command py -ErrorAction SilentlyContinue) {
        $have = (Invoke-GitTraceScrubbed { & py list 2>&1 }) -join "`n"
        if ($have -notmatch '3\.14') { Invoke-Step 'py install 3.14 (matches VIRTUAL-TEN python 3.14)' { [void](Invoke-Native -Exe 'py' -Arguments @('install', '3.14') -AllowFail) } }
    } else { Write-Log 'py launcher not on PATH yet; open a new shell and re-run -Phase Packages' 'WARN' }
    Update-SessionPath

    if (Get-Command npm -ErrorAction SilentlyContinue) {
        foreach ($pkg in '@anthropic-ai/claude-code', '@openai/codex') {
            $present = (Invoke-GitTraceScrubbed { & npm ls -g --depth 0 $pkg 2>&1 }) -join "`n"
            if ($present -match [regex]::Escape($pkg) + '@') { Write-Log "present: npm -g $pkg" 'OK' }
            else { Invoke-Step "npm install -g $pkg" { [void](Invoke-Native -Exe 'npm' -Arguments @('install', '-g', $pkg)) } }
        }
        $pinDir = Join-Path $MlvTmp "codex-pin\$CodexPinVersion"
        $pinFound = Get-CodexCmdVersion -Exe (Join-Path $pinDir 'node_modules\.bin\codex.cmd')
        if ($pinFound.Unverified) {
            Write-Log "codex pin $CodexPinVersion NOT VERIFIED, left as it is: $($pinFound.Unverified)" 'WARN'
        } elseif ($pinFound.Version -cne $CodexPinVersion) {
            Invoke-Step "codex lane pin $CodexPinVersion into $pinDir (promotion probe stays owner-run after sign-in)" {
                [void][IO.Directory]::CreateDirectory($pinDir)
                [void](Invoke-Native -Exe 'npm' -Arguments @('install', '--prefix', $pinDir, "@openai/codex@$CodexPinVersion"))
            }
        } else { Write-Log "present: codex pin $CodexPinVersion$($pinFound.Note)" 'OK' }
    } else { Write-Log 'npm not on PATH yet; open a new shell and re-run -Phase Packages' 'WARN' }

    if (Get-Command git -ErrorAction SilentlyContinue) {
        Invoke-Step 'git: system core.longpaths=true, global identity, credential manager' {
            [void](Invoke-Native -Exe 'git' -Arguments @('config', '--system', 'core.longpaths', 'true'))
            [void](Invoke-Native -Exe 'git' -Arguments @('config', '--global', 'core.longpaths', 'true'))
            [void](Invoke-Native -Exe 'git' -Arguments @('config', '--global', 'user.name', $GitName))
            [void](Invoke-Native -Exe 'git' -Arguments @('config', '--global', 'user.email', $GitEmail))
            [void](Invoke-Native -Exe 'git' -Arguments @('config', '--global', 'credential.helper', 'manager'))
        }
    }
    if (Get-Command gh -ErrorAction SilentlyContinue) {
        Invoke-Step 'gh: git_protocol https (remotes are https, matching VIRTUAL-TEN)' { [void](Invoke-Native -Exe 'gh' -Arguments @('config', 'set', 'git_protocol', 'https') -AllowFail) }
    }
}

# ---------------------------------------------------------------------------------------------
# Phase: Ssh (inbound key-only sshd with pwsh shell; outbound keys for GitHub and BACHELOR)
# ---------------------------------------------------------------------------------------------
# p5 A7: OpenSSH accepts '=' as well as whitespace between a keyword and its argument, and a quoted keyword. Every recognizer below uses these.
$SshdMatchKeywordRx = '^\s*"?Match"?(\s|=)'
$SshdIncludeKeywordRx = '^\s*"?Include"?(\s|=)'
# r10 A6: sshd treats these keywords as ONE option and the FIRST value wins: DSAAuthentication is PubkeyAuthentication, ChallengeResponseAuthentication and
# SkeyAuthentication are KbdInteractiveAuthentication. A rewrite of the canonical name alone leaves an earlier alias in force, and a Match block may
# re-open password / keyboard-interactive (yes or true) or close public-key (no or false) with any of the spellings.
$SshdAliases = @{
    'PubkeyAuthentication'         = @('DSAAuthentication')
    'KbdInteractiveAuthentication' = @('ChallengeResponseAuthentication', 'SkeyAuthentication')
}
$SshdPasswordYesRx = '^\s*"?(PasswordAuthentication|KbdInteractiveAuthentication|ChallengeResponseAuthentication|SkeyAuthentication)"?(\s+|\s*=\s*)"?(yes|true)\b'
$SshdPubkeyNoRx = '^\s*"?(PubkeyAuthentication|DSAAuthentication)"?(\s+|\s*=\s*)"?(no|false)\b'
function Set-SshdOption {
    param([string[]]$Lines, [string]$Name, [string]$Value)
    $matchIdx = [Array]::FindIndex($Lines, [Predicate[string]] { param($l) $l -match $SshdMatchKeywordRx })
    $end = if ($matchIdx -ge 0) { $matchIdx } else { $Lines.Count }
    # r10 A6: comment out every ACTIVE global alias line of this option, so the first effective value is the one written below.
    if ($SshdAliases.ContainsKey($Name)) {
        $aliasRx = '^\s*"?(' + ($SshdAliases[$Name] -join '|') + ')"?(\s|=)'
        for ($i = 0; $i -lt $end; $i++) {
            if ($Lines[$i] -match $aliasRx) { $Lines[$i] = '# replaced by Setup-MlvWorkstation (alias of ' + $Name + '): ' + $Lines[$i].Trim() }
        }
    }
    for ($i = 0; $i -lt $end; $i++) {
        if ($Lines[$i] -match "^\s*#?\s*`"?$Name`"?(\s|=)") { $Lines[$i] = "$Name $Value"; return , $Lines }
    }
    return , (@("$Name $Value") + $Lines)
}

# Key-only sshd_config (adversary A5, A6). Backs up first (creating the backup folder), sets the three options in the global section, REFUSES
# (before writing anything) a Match block that turns password or keyboard-interactive authentication back on, writes, validates with
# `sshd -t -f <config>` (or the -Validate seam: a scriptblock given the config path that returns the exit code), and restores the backup if
# the validator rejects the file. Throws on any failure.
function Set-SshdKeyOnlyConfig {
    param([string]$ConfigPath, [string]$BackupDir, [string]$Stamp, [scriptblock]$Validate = $null)
    [string[]]$lines = @(Get-Content -LiteralPath $ConfigPath)
    # An Include pulls in files this function does not read (a global PasswordAuthentication yes placed there, or a Match rule, still wins; adversary pass 2,
    # A6), so a config that includes anything is refused rather than judged by its main file alone.
    $inc = [Array]::FindIndex($lines, [Predicate[string]] { param($l) $l -match $SshdIncludeKeywordRx })
    if ($inc -ge 0) { throw "sshd_config line $($inc + 1) ('$($lines[$inc].Trim())') includes other files, which this script does not inspect; inline them by hand and re-run -Phase Ssh. Nothing was changed." }
    $firstMatch = [Array]::FindIndex($lines, [Predicate[string]] { param($l) $l -match $SshdMatchKeywordRx })
    if ($firstMatch -ge 0) {
        for ($i = $firstMatch; $i -lt $lines.Count; $i++) {
            if ($lines[$i] -match $SshdPasswordYesRx) {
                throw "sshd_config line $($i + 1) ('$($lines[$i].Trim())') re-enables password authentication inside a Match block; key-only is the rule, so remove it by hand and re-run -Phase Ssh. Nothing was changed."
            }
            if ($lines[$i] -match $SshdPubkeyNoRx) {
                throw "sshd_config line $($i + 1) ('$($lines[$i].Trim())') disables public-key authentication inside a Match block; key-only is the rule, so remove it by hand and re-run -Phase Ssh. Nothing was changed."
            }
        }
    }
    [void][IO.Directory]::CreateDirectory($BackupDir)
    $bak = Join-Path $BackupDir "sshd_config.$Stamp"
    Copy-Item -LiteralPath $ConfigPath -Destination $bak -Force
    $lines = Set-SshdOption -Lines $lines -Name 'PubkeyAuthentication' -Value 'yes'
    $lines = Set-SshdOption -Lines $lines -Name 'PasswordAuthentication' -Value 'no'
    $lines = Set-SshdOption -Lines $lines -Name 'KbdInteractiveAuthentication' -Value 'no'
    [IO.File]::WriteAllLines($ConfigPath, $lines, [Text.Encoding]::ASCII)
    $rc = 0
    if ($Validate) { $rc = [int](& $Validate $ConfigPath) }
    else {
        $sshd = Join-Path $env:SystemRoot 'System32\OpenSSH\sshd.exe'
        & $sshd -t -f $ConfigPath 2>&1 | ForEach-Object { Write-Log "    $_" }
        $rc = $LASTEXITCODE
    }
    if ($rc -ne 0) { Copy-Item -LiteralPath $bak -Destination $ConfigPath -Force; throw 'sshd -t rejected the new config; restored the backup' }
}

function Invoke-PhaseSsh {
    $cap = try { Get-WindowsCapability -Online -Name 'OpenSSH.Server*' -ErrorAction Stop | Select-Object -First 1 } catch { Write-Log "cannot query Windows capabilities (elevation?): $($_.Exception.Message)" 'WARN'; $null }
    if ($cap -and $cap.State -ne 'Installed') { Invoke-Step "Add Windows capability $($cap.Name)" { Add-WindowsCapability -Online -Name $cap.Name | Out-Null } }
    elseif ($cap) { Write-Log 'present: OpenSSH Server capability' 'OK' }
    elseif (-not (Get-Service sshd -ErrorAction SilentlyContinue)) {
        # The capability cmdlets fail with "Class not registered" under some pwsh hosts; DISM does the same job.
        Invoke-Step 'Add OpenSSH Server via DISM (capability query unavailable)' {
            [void](Invoke-Native -Exe (Join-Path $env:SystemRoot 'System32\dism.exe') -Arguments @('/Online', '/Add-Capability', '/CapabilityName:OpenSSH.Server~~~~0.0.1.0', '/NoRestart') -OkCodes @(0, 3010))
        }
    }

    # r14 A6: SSH fails closed whatever throws (a Write-Log append included). From the moment this phase starts sshd until the key-only config has landed, a finally
    # that does not depend on logging stops sshd and takes it off automatic start; the hardening step sets the flag only after it succeeded.
    $script:SshdStartAttempted = $false
    $script:SshKeyOnlyLanded = $false
    try {
    Invoke-Step 'sshd and ssh-agent: automatic start, running' {
        $script:SshdStartAttempted = $true
        Set-Service sshd -StartupType Automatic; Start-Service sshd
        Set-Service ssh-agent -StartupType Automatic; Start-Service ssh-agent
    }
    $pwsh = Get-PwshPath
    if ($pwsh) {
        Invoke-Step "OpenSSH DefaultShell = $pwsh" {
            if (-not (Test-Path 'HKLM:\SOFTWARE\OpenSSH')) { New-Item 'HKLM:\SOFTWARE\OpenSSH' -Force | Out-Null }
            New-ItemProperty -Path 'HKLM:\SOFTWARE\OpenSSH' -Name DefaultShell -Value $pwsh -PropertyType String -Force | Out-Null
        }
    } else { Write-Log 'pwsh not installed yet: run -Phase Packages first, then -Phase Ssh again' 'WARN' }

    Invoke-Step ("Firewall: inbound TCP 22, profiles Domain+Private, from " + ($SshAllowFrom -join ',')) {
        $rule = Get-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -ErrorAction SilentlyContinue
        if (-not $rule) { New-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -DisplayName 'OpenSSH Server (sshd)' -Direction Inbound -Protocol TCP -LocalPort 22 -Action Allow | Out-Null }
        Set-NetFirewallRule -Name 'OpenSSH-Server-In-TCP' -Enabled True -Profile Domain, Private -RemoteAddress $SshAllowFrom
    }

    $akPath = 'C:\ProgramData\ssh\administrators_authorized_keys'
    Invoke-Step "administrators_authorized_keys: $(if ($AuthorizedKey) { 'add the given key' } else { 'placeholder only' }), ACL Administrators+SYSTEM" {
        [void][IO.Directory]::CreateDirectory('C:\ProgramData\ssh')
        $cur = if (Test-Path -LiteralPath $akPath) { @(Get-Content -LiteralPath $akPath) } else { @() }
        $placeholder = '# PASTE the VIRTUAL-TEN public key line here (ssh-ed25519 AAAA... obabalola@VIRTUAL-TEN). See tools\workstation\README.md step 2.'
        if ($cur -notcontains $placeholder) { $cur = @($placeholder) + $cur }
        if ($AuthorizedKey -and ($cur -notcontains $AuthorizedKey.Trim())) { $cur += $AuthorizedKey.Trim() }
        [IO.File]::WriteAllLines($akPath, [string[]]$cur, [Text.Encoding]::ASCII)
        [void](Invoke-Native -Exe 'icacls.exe' -Arguments @($akPath, '/inheritance:r', '/grant', '*S-1-5-32-544:F', '/grant', '*S-1-5-18:F'))
    }

    $cfg = 'C:\ProgramData\ssh\sshd_config'
    if (Test-Path -LiteralPath $cfg) {
        Invoke-Step 'sshd_config: PubkeyAuthentication yes, PasswordAuthentication no, validate, restart' {
            try {
                Set-SshdKeyOnlyConfig -ConfigPath $cfg -BackupDir (Join-Path $StateRoot 'backups') -Stamp $stamp
                Restart-Service sshd
                $script:SshKeyOnlyLanded = $true   # r14 A6: only now may sshd stay up
            } catch {
                # Fail closed (adversary A6): sshd was started and its firewall rule opened above with the stock config, which allows passwords.
                # If the hardening did not land, the service does not stay up on that config.
                try { Stop-Service sshd -Force -ErrorAction Stop; Write-Log 'sshd STOPPED because the key-only config did not land; fix the cause and re-run -Phase Ssh' 'ERROR' } catch { Write-Log "could not stop sshd after a failed hardening: $($_.Exception.Message)" 'ERROR' }
                throw
            }
        }
    } else { Write-Log "sshd_config not created yet ($cfg); start sshd once and re-run -Phase Ssh" 'WARN' }
    } finally {
        if ($script:SshdStartAttempted -and -not $script:SshKeyOnlyLanded) {
            # no logging before the stop: a log that cannot be written must not keep password-enabled sshd running (r14 A6)
            $stopErr = ''
            try { Stop-Service sshd -Force -ErrorAction Stop } catch { $stopErr = $_.Exception.Message }
            try { Set-Service sshd -StartupType Manual -ErrorAction Stop } catch { if (-not $stopErr) { $stopErr = $_.Exception.Message } }
            try {
                if ($stopErr) { Write-Log "could not fully stop sshd after the key-only config did not land: $stopErr" 'ERROR' }
                else { Write-Log 'sshd STOPPED and set to Manual start because the key-only config did not land; fix the cause and re-run -Phase Ssh' 'ERROR' }
            } catch { }
        }
    }
    if (-not $AuthorizedKey) { Write-Log 'SSH is key-only and no source key is installed yet: paste the VIRTUAL-TEN public key (README step 3)' 'MANUAL' }

    $sshDir = Join-Path $env:USERPROFILE '.ssh'
    if (-not $WhatIfPreference) { [void][IO.Directory]::CreateDirectory($sshDir) }   # -WhatIf must not create it (adversary A9)
    foreach ($k in @(@{ File = 'id_ed25519_github'; Purpose = 'github' }, @{ File = 'id_ed25519_bachelor'; Purpose = 'bachelor' })) {
        $kp = Join-Path $sshDir $k.File
        if (Test-Path -LiteralPath $kp) { Write-Log "present: $kp" 'OK'; continue }
        Invoke-Step "Generate $kp (ed25519, no passphrase so unattended lanes can use it)" {
            [void](Invoke-Native -Exe 'ssh-keygen' -Arguments @('-q', '-t', 'ed25519', '-f', $kp, '-N', '', '-C', "$env:USERNAME@$env:COMPUTERNAME-$($k.Purpose)"))
        }
    }
    $sshCfg = Join-Path $sshDir 'config'
    $existing = if (Test-Path -LiteralPath $sshCfg) { Get-Content -LiteralPath $sshCfg -Raw } else { '' }
    $blocks = @()
    if ($existing -notmatch '(?m)^Host\s+github\.com\b') {
        $blocks += "Host github.com`n    User git`n    IdentityFile ~/.ssh/id_ed25519_github`n    IdentitiesOnly yes`n"
    }
    if ($existing -notmatch '(?m)^Host\s+bachelor\b') {
        $blocks += "# Bachelor (Windows GPU host, user layib) over Tailscale - mirrors VIRTUAL-TEN.`nHost bachelor`n    HostName bachelor.tail47abfa.ts.net`n    User layib`n    IdentityFile ~/.ssh/id_ed25519_bachelor`n    IdentitiesOnly yes`n    StrictHostKeyChecking accept-new`n    ConnectTimeout 8`n    ServerAliveInterval 30`n"
    }
    if ($blocks) { Invoke-Step "Append $($blocks.Count) Host block(s) to $sshCfg" { [IO.File]::AppendAllText($sshCfg, "`n" + ($blocks -join "`n"), [Text.Encoding]::ASCII) } }
}

# ---------------------------------------------------------------------------------------------
# Phase: Clone
# ---------------------------------------------------------------------------------------------
function Invoke-PhaseClone {
    foreach ($u in @($ForkUrl, $UpstreamUrl, $DoctrineUrl)) { Register-UrlSecretParts $u }   # DENY-BY-DEFAULT-1 S3: before any message names one of them
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) { Write-Log 'CLONE_PREREQ_MISSING git missing: run -Phase Packages first' 'ERROR'; $script:Failures.Add('CLONE_PREREQ_MISSING git'); return }   # r15 pass 14 A5 sibling: a failure (exit 1)
    if (-not (Test-Path -LiteralPath (Join-Path $Repo '.git'))) {
        Invoke-Step "Clone MLV-App fork into $Repo (remote 'fork' = SuperDimensionalSpaceFortress, 'origin' = ilia3101, as on VIRTUAL-TEN)" {
            # r23 (adversary pass 26 A2 sibling): the clone url is checked against the url rewrite rules BEFORE the clone (a rewritten url would clone another repository)
            $cWhy = ''
            try { $cCtx = Get-RemoteUrlContext -RepoDir (Get-CloneProbeDir $Repo) -RulesOnly; $cWhy = Get-RemoteUrlRefusal -Urls @($ForkUrl) -Rules $cCtx.Rules } catch { $cWhy = "$($_.Exception.Message)" }
            if ($cWhy) { $script:Failures.Add("CLONE_REMOTE_MISMATCH $Repo fork"); throw "CLONE_REMOTE_MISMATCH $Repo clone url $ForkUrl is refused ($cWhy); nothing was cloned" }
            [void](Invoke-Native -Exe 'git' -Arguments @('-c', 'core.longpaths=true', 'clone', '--origin', 'fork', $ForkUrl, $Repo))
        }
    } else { Write-Log "present: $Repo" 'OK' }
    if (Test-Path -LiteralPath (Join-Path $Repo '.git')) {
        Invoke-Step 'MLV-App remotes, fetch, master tracks fork/master' {
            $remotes = @(Invoke-GitTraceScrubbed { & git -C $Repo remote })
            # r15 pass 13 A5: an EXISTING remote must name the intended repository (fork = $ForkUrl, origin = $UpstreamUrl). A remote that names another repository (the
            # two swapped, say) is refused typed CLONE_REMOTE_MISMATCH before anything is fetched or tracked; it is never silently accepted or rewritten.
            # r22 (sol r21 B1 siblings; HUB RULING 20261117T1152Z rules 1-2): each remote's urls are read raw once, a REMOTE_URL_UNSAFE value is a mismatch (never compared), and
            # the fetches below go to the CHECKED url string ($checked), never to the remote name that git would resolve again
            $checked = @{}
            foreach ($want in @(@('fork', $ForkUrl), @('origin', $UpstreamUrl))) {
                if ($remotes -notcontains $want[0]) { continue }
                $ru = $null; $readWhy = ''
                try { $ru = Get-RemoteUrlsRaw -RepoDir $Repo -Name $want[0] } catch { $readWhy = "$($_.Exception.Message)" }
                $have = $(if ($ru) { $ru.Fetch } else { '' })
                $haveWhy = $(if ($readWhy) { $readWhy } else { Get-RemoteUrlRefusal -Urls @($have) -Rules $ru.Rules -Names $ru.Names })
                if ($haveWhy -or -not (Test-GitRemoteUrlSame $have $want[1])) {
                    $script:Failures.Add("CLONE_REMOTE_MISMATCH $Repo $($want[0])")
                    # r15 pass 14 A2: the URL is printed with any user:password part redacted (the log and the console never carry a credential)
                    throw "CLONE_REMOTE_MISMATCH $Repo remote '$($want[0])' is $(Format-RemoteUrlForLog $have), expected $($want[1])$(if ($haveWhy) { " ($haveWhy)" }) (nothing was fetched; fix the remote by hand and re-run -Phase Clone)"
                }
                # r17 pass 19 A6 sibling: a push url (remote.<name>.pushurl) that names another repository is the same mismatch
                foreach ($pu in @($ru.Push)) {
                    $puWhy = Get-RemoteUrlRefusal -Urls @($pu) -Rules $ru.Rules -Names $ru.Names
                    if ($puWhy -or -not (Test-GitRemoteUrlSame $pu $want[1])) {
                        $script:Failures.Add("CLONE_REMOTE_MISMATCH $Repo $($want[0]) pushurl")
                        throw "CLONE_REMOTE_MISMATCH $Repo remote '$($want[0])' pushes to $(Format-RemoteUrlForLog $pu), expected $($want[1])$(if ($puWhy) { " ($puWhy)" }) (nothing was fetched; fix the push url by hand and re-run -Phase Clone)"
                    }
                }
                $checked[$want[0]] = $have
            }
            # r23 (adversary pass 26 A2): an ADDED remote's url gets the same full refusal as a configured one (rewrite rules and remote names, not only the character check),
            # BEFORE it is added; and every url about to be fetched is checked once more against the configuration as it is after the adds
            $ctx = $null
            try { $ctx = Get-RemoteUrlContext -RepoDir $Repo } catch { $script:Failures.Add("CLONE_REMOTE_MISMATCH $Repo fork"); throw "CLONE_REMOTE_MISMATCH $Repo url rewrite rules could not be read ($($_.Exception.Message)); nothing was fetched" }
            foreach ($add in @(@('fork', $ForkUrl), @('origin', $UpstreamUrl))) {
                if ($remotes -contains $add[0]) { continue }
                $addWhy = Get-RemoteUrlRefusal -Urls @($add[1]) -Rules $ctx.Rules -Names $ctx.Names
                if ($addWhy) { $script:Failures.Add("CLONE_REMOTE_MISMATCH $Repo $($add[0])"); throw "CLONE_REMOTE_MISMATCH $Repo remote '$($add[0])' url $($add[1]) is refused ($addWhy); it was not added and nothing was fetched" }
                [void](Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'remote', 'add', $add[0], $add[1])); $checked[$add[0]] = $add[1]
            }
            try { $ctx = Get-RemoteUrlContext -RepoDir $Repo } catch { $script:Failures.Add("CLONE_REMOTE_MISMATCH $Repo fork"); throw "CLONE_REMOTE_MISMATCH $Repo url rewrite rules could not be read ($($_.Exception.Message)); nothing was fetched" }
            foreach ($k in @($checked.Keys)) {
                $useWhy = Get-RemoteUrlRefusal -Urls @($checked[$k]) -Rules $ctx.Rules -Names $ctx.Names
                if ($useWhy) { $script:Failures.Add("CLONE_REMOTE_MISMATCH $Repo $k"); throw "CLONE_REMOTE_MISMATCH $Repo remote '$k' url $(Format-RemoteUrlForLog $checked[$k]) is refused ($useWhy); nothing was fetched" }
            }
            [void](Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'config', 'core.longpaths', 'true'))
            [void](Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'fetch', '--quiet', $checked['fork'], '+refs/heads/*:refs/remotes/fork/*'))
            # r20 sibling: the upstream (origin) fetch stays non-fatal by design (fork is the base), but its failure is now said, not discarded
            $originCode = Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'fetch', '--quiet', $checked['origin'], '+refs/heads/*:refs/remotes/origin/*') -AllowFail
            if ($originCode -ne 0) { Write-Log "CLONE_ORIGIN_FETCH_FAILED git fetch origin exited $originCode (non-fatal: fork is the base; re-run -Phase Clone when the upstream is reachable)" 'WARN' }
            # r20 (sol r19 INV-12; r18 OPEN A7): 'master tracks fork/master' is promised by this step, so a non-zero exit (1, or 128 'branch master does not exist') is a recorded
            # typed failure (the setup exits non-zero); it used to be discarded with -AllowFail and the run reported done / exit 0
            $trackCode = Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'branch', '--set-upstream-to=fork/master', 'master') -AllowFail
            if ($trackCode -ne 0) {
                $script:Failures.Add("CLONE_TRACKING_FAILED $Repo")
                throw "CLONE_TRACKING_FAILED $Repo 'git branch --set-upstream-to=fork/master master' exited $trackCode (the local master does not track fork/master; create or check out master, then re-run -Phase Clone)"
            }
        }
        # SETUP-MLVWORKSTATION-SSH-PUSHURL-1: push over SSH when this host's GitHub key authenticates; the https fetch url is untouched (see Invoke-SshPushUrl)
        Invoke-Step 'fork push url: SSH when ssh -T git@github.com authenticates (remote.fork.pushurl; fetch stays https)' { Invoke-SshPushUrl }
    }
    if (-not (Test-Path -LiteralPath (Join-Path $DoctrineRepo '.git'))) {
        Invoke-Step "Clone doctrine bus into $DoctrineRepo" {
            # r23 (adversary pass 26 A2 sibling): the doctrine clone url is checked against the url rewrite rules before the clone, like the MLV-App clone above
            $dcWhy = ''
            try { $dcCtx = Get-RemoteUrlContext -RepoDir (Get-CloneProbeDir $DoctrineRepo) -RulesOnly; $dcWhy = Get-RemoteUrlRefusal -Urls @($DoctrineUrl) -Rules $dcCtx.Rules } catch { $dcWhy = "$($_.Exception.Message)" }
            if ($dcWhy) { $script:Failures.Add("CLONE_DOCTRINE_REMOTE_MISMATCH $DoctrineRepo"); throw "CLONE_DOCTRINE_REMOTE_MISMATCH $DoctrineRepo clone url $DoctrineUrl is refused ($dcWhy); nothing was cloned" }
            $code = Invoke-Native -Exe 'git' -Arguments @('clone', $DoctrineUrl, $DoctrineRepo) -AllowFail
            if ($code -ne 0) { Write-Log 'doctrine bus clone failed (private repo?): run "gh auth login", then re-run -Phase Clone' 'MANUAL' }
        }
    } else {
        # r15 pass 13 A5: an existing doctrine checkout must BE the doctrine repository (its 'origin' names $DoctrineUrl); any other checkout is a typed failure
        # r22: read raw once (Get-RemoteUrlsRaw); a REMOTE_URL_UNSAFE fetch or push url is a mismatch, never compared
        $dr = $null; $dWhy = ''
        try { $dr = Get-RemoteUrlsRaw -RepoDir $DoctrineRepo -Name 'origin' } catch { $dWhy = "$($_.Exception.Message)" }
        $dHave = $(if ($dr) { $dr.Fetch } else { '' })
        if (-not $dWhy -and $dr) { $dWhy = Get-RemoteUrlRefusal -Urls @($dHave) -Rules $dr.Rules -Names $dr.Names }
        # r19 pass 21 A3: every PUSH url of that origin must name it too ('remote.origin.pushurl' naming another repository is the same mismatch)
        $dPush = $(if ($dr) { @($dr.Push) } else { @() })
        $dBadPush = @($dPush | Where-Object { (Get-RemoteUrlRefusal -Urls @($_) -Rules $dr.Rules -Names $dr.Names) -or -not (Test-GitRemoteUrlSame $_ $DoctrineUrl) })
        if (-not $dWhy -and (Test-GitRemoteUrlSame $dHave $DoctrineUrl) -and $dBadPush.Count -eq 0) { Write-Log "present: $DoctrineRepo" 'OK' }
        else {
            $dPushNote = $(if ($dBadPush.Count -gt 0) { " and pushes to $((@($dBadPush | ForEach-Object { Format-RemoteUrlForLog $_ })) -join ', ')" } else { '' })
            Write-Log "CLONE_DOCTRINE_REMOTE_MISMATCH $DoctrineRepo (origin is '$(Format-RemoteUrlForLog $dHave)'$dPushNote$(if ($dWhy) { "; $dWhy" }), expected $DoctrineUrl; it is left as it is: move it aside and re-run -Phase Clone)" 'ERROR'
            $script:Failures.Add("CLONE_DOCTRINE_REMOTE_MISMATCH $DoctrineRepo")
        }
    }
}

# r15 pass 14 A2: a remote URL as it may be printed: every 'scheme://<userinfo>@' part (a user, a user:password, a token) is replaced by 'scheme://***@'.
# r26 (fable key3 r25 B1): a second '@' (or a '?', '#' or '\') in the authority now prints the whole value as 'scheme://***' (Test-UrlAuthorityPlain); the r17 text below
# describes a plain authority.
# r17 F2 (opus key3 B2 = sol B3 = fable B2): the userinfo runs to the LAST '@' before the path ('https://alice:p@ssw0rd@github.com/...' prints 'https://***@github.com/...',
# not '***@ssw0rd@'), and everything after a '?' or '#' (a query-string token, a fragment) is dropped and printed '?***'. It works on any text (a log line, a
# git error that quotes the URL), so Write-Log applies it to every line it writes. An scp-like 'git@github.com:o/r.git' has no scheme and no secret; it is unchanged.
function Get-RedactedRemoteUrl {
    param([string]$Url)
    Register-UrlSecretParts $Url   # DENY-BY-DEFAULT-1 S3: a url printed once is redacted in every later line too (git may echo it without its scheme)
    # r26 (fable key3 r25 B1): the authority rule (Test-UrlAuthorityPlain). An authority that is not [userinfo@]host[:port], or an '@' anywhere after the authority (path,
    # query or fragment), prints as 'scheme://***' and nothing more: no host the url does not contact, and no tail of a password that held a '/'.
    $mA = [regex]::Match("$Url", '(?is)^(\s*[a-z][a-z0-9+.\-]*://)(.*)$')
    if ($mA.Success) {
        $rest = $mA.Groups[2].Value; $sl = $rest.IndexOf('/')
        $auth = $(if ($sl -ge 0) { $rest.Substring(0, $sl) } else { $rest })
        if (-not (Test-UrlAuthorityPlain $auth) -or ($sl -ge 0 -and $rest.Substring($sl).Contains('@'))) { return ($mA.Groups[1].Value + '***') }
    }
    # r17 pass 18 A1: the value is ONE URL, so a space in it ends nothing: userinfo runs to the last '@' of the whole value, and everything after its first '?' or '#' goes
    $u = [regex]::Replace("$Url", '(?is)^(\s*[a-z][a-z0-9+.\-]*://).*@', '$1***@')
    $u = [regex]::Replace($u, '(?s)^([^?#]*)[?#].*$', '$1?***')
    return (ConvertTo-RedactedUrlText $u)   # the one free-text rule, defined beside Write-Log (it runs before this point of the script is reached)
}

# r15 pass 13 A5: true when two git remote URLs name the same repository (r20: exactly; see below). An empty or unparseable URL never matches.
#
# r20 (sol r19 INV-1; hub ruling): the lease reads one repository and pushes to another when this says two URLs are the same, so equality is EXACT on the repository: the PATH
# compares ordinally (case-sensitive) and a '.git' suffix or a trailing slash is significant. The host name (case-insensitive) is normalised and the ssh user is kept.
# r21 (sol r20 B1; hub ruling 20261117T0822Z, which withdrew the r20 scp = ssh:// control): an ssh URL is normalised to (user, host, the server path AS GIT SENDS IT to
# git-upload-pack). scp-like 'host:/p' is the absolute '/p' and equals 'ssh://host/p'; scp-like 'host:p' and 'host:~/p' are home-relative '~/p' and equal 'ssh://host/~/p'
# but NOT 'ssh://host/p' (Git sends 'p' for the first and '/p' for the second: two repositories). A spelling that cannot be normalised with certainty (another scheme, a port,
# a '~user' path, a query) compares UNEQUAL unless the two strings are identical: the lease guard then refuses.
# r22: deny by default (see the ssh branches): only a plain user, host and path alphabet is normalised; scp 'host:/~/p' and 'host:a~b/p' (Git strips them to '~' forms) are raw.
# Two documented exceptions: github.com (case-insensitive owner/repo, '.git' optional, https and 'git@' ssh the same repository) and a Windows drive or UNC local path (NTFS
# is case-insensitive; separators and a trailing slash do not change it). Any other local path (a POSIX path, 'file://') is ordinal.
function Test-GitRemoteUrlSame {
    param([string]$A, [string]$B)
    $norm = {
        param($u)
        $s = "$u"
        # r21 pass 25 A4: whitespace around a URL is part of what Git sends ('repos/lease.git ' is not 'repos/lease.git'), so it is never trimmed away; compared only as the identical string
        if ($s -match '^\s|\s$|[\r\n]') { return "raw:$s" }   # r21 pass 26 A3: a CR or LF anywhere in it counts too
        $scheme = ''; $user = ''; $hostName = ''; $path = ''
        # r22 (fable key3 r21 B1 + H1, opus r21 H2; HUB RULING 20261117T1152Z rule 3): DENY BY DEFAULT in both ssh branches. A spelling is normalised only when the user is
        # [A-Za-z0-9._-]+ (no ':'), the host is [A-Za-z0-9.-]+ (no port, no IPv6 literal) and the path is [A-Za-z0-9._/-]+ after exactly one of: '/~/' (ssh://host/~/p), '~/' or
        # nothing (scp home-relative), or a '/' NOT followed by '~'. Anything else ('~user', a second-character '~' that Git strips to a '~user' form, '%', '?', a port, a user
        # with ':' that Git's first-colon scp split reads as the host...) is uncertain and keyed by its raw string: equal only to the identical spelling, so the guard refuses.
        $plainUser = '^[A-Za-z0-9._-]+$'; $plainHost = '^[A-Za-z0-9.-]+$'; $plainPath = '^[A-Za-z0-9._/-]+$'
        $mUrl = [regex]::Match($s, '^(?i)(?!file://)([a-z][a-z0-9+.\-]*)://([^/]*)(.*)$')
        # scp-like as Git splits it: no '://', the FIRST ':' at index 2 or later (index 1 is a Windows drive, 'C:/repos'), no '/' before it, and not 'file:'
        $colon = $s.IndexOf(':'); $slash = $s.IndexOf('/')
        $isScp = (-not $mUrl.Success) -and $colon -ge 2 -and ($slash -lt 0 -or $slash -gt $colon) -and -not $s.Contains('://') -and $s -notmatch '^(?i)file:'
        if ($mUrl.Success) {
            $scheme = $mUrl.Groups[1].Value.ToLowerInvariant(); $auth = $mUrl.Groups[2].Value; $path = $mUrl.Groups[3].Value
            # r26 (fable key3 r25 B1; HUB RULING fail closed): every scheme's authority must be exactly [userinfo@]host[:port] (Test-UrlAuthorityPlain: no '?', '#', '\' or
            # second '@'), else the url is keyed raw. 'https://evil.example#@github.com/o/r' used to split at the last '@' and key as the GitHub fork while Git contacts evil.example.
            if (-not (Test-UrlAuthorityPlain $auth)) { return "raw:$s" }
            $at = $auth.LastIndexOf('@')
            if ($at -ge 0) { $user = $auth.Substring(0, $at); $hostName = $auth.Substring($at + 1) } else { $hostName = $auth }
            if ($scheme -eq 'ssh') {
                if ($user -cnotmatch $plainUser -or $hostName -cnotmatch $plainHost) { return "raw:$s" }
                # ssh://host/~/p is home-relative '~/p' (Git strips the slash); ssh://host/p is absolute '/p'
                if ($path.StartsWith('/~/') -and $path.Substring(3) -cmatch $plainPath) { $path = $path.Substring(1) }
                elseif ($path.Length -gt 1 -and $path[0] -eq '/' -and $path[1] -ne '~' -and $path.Substring(1) -cmatch $plainPath) { }
                else { return "raw:$s" }
            }
        } elseif ($isScp) {
            # r21 B1 (sol r20): the server path is what Git sends to git-upload-pack. scp-like 'host:/p' is the absolute '/p'; 'host:p' and 'host:~/p' are both home-relative
            # and are kept as '~/p', NEVER given a leading '/' (that made 'host:p' equal to the absolute 'ssh://host/p').
            $scheme = 'ssh'; $before = $s.Substring(0, $colon); $sp = $s.Substring($colon + 1)
            $mB = [regex]::Match($before, '^([^@]*)@(.*)$')
            if (-not $mB.Success) { return "raw:$s" }
            $user = $mB.Groups[1].Value; $hostName = $mB.Groups[2].Value
            if ($user -cnotmatch $plainUser -or $hostName -cnotmatch $plainHost) { return "raw:$s" }
            if ($sp.Length -gt 1 -and $sp[0] -eq '/' -and $sp[1] -ne '~' -and $sp.Substring(1) -cmatch $plainPath) { $path = $sp }
            elseif ($sp.StartsWith('~/') -and $sp.Substring(2) -cmatch $plainPath) { $path = $sp }
            elseif ($sp -cmatch $plainPath -and $sp[0] -ne '/') { $path = '~/' + $sp }
            else { return "raw:$s" }
        } else {
            # r19 pass 21 A2: a LOCAL path names a directory exactly: '.git', '?x' and '#x' are part of it, so 'C:/repos/lease' and 'C:/repos/lease.git' are two repositories.
            if ($s -match '^(?:[a-zA-Z]:[\\/]|\\\\)') { return (($s -replace '\\', '/') -replace '/+$', '').ToLowerInvariant() }   # a drive or UNC path: separators, case, trailing slash
            return ($s -replace '/+$', '')   # r20: any other local path is ordinal
        }
        $hostName = $hostName.ToLowerInvariant()
        if (-not $hostName -or $hostName -match '[\s]') { return '' }
        # r21 B1 / pass 25 A3 (a '~user' path, a port, an IPv6 literal, a '%' that Git decodes for ssh:// only) are all outside the r22 plain alphabet above, so an ssh spelling
        # that reaches this point was mapped with certainty
        # github.com: documented case-insensitive and '.git'-optional; https (any userinfo is a token) and the 'git@' ssh forms name one repository
        if ($hostName -ceq 'github.com' -and (($scheme -in @('http', 'https')) -or ($scheme -in @('ssh') -and $user -ceq 'git'))) {
            $gp = (($path -replace '[?#].*$', '') -replace '^~/', '').Trim('/') -replace '(?i)\.git$', ''
            if (-not $gp) { return '' }
            return ('https://github.com/' + $gp).ToLowerInvariant()
        }
        if (-not $path -or $path -eq '/' -or $path -eq '~/') { return '' }
        # r21 B1: the key keeps the two path kinds apart: an absolute path starts with '/', a home-relative one with '~/' (they never compare equal)
        if ($scheme -eq 'ssh') { return "ssh://$user@$hostName|$path" }
        if ($scheme -in @('http', 'https')) { return "${scheme}://$hostName$path" }   # a user / token part does not change which repository an https URL names
        return "${scheme}://$user@$hostName$path"   # any other scheme: kept whole (user included); equal only when spelled identically
    }
    $x = & $norm $A; $y = & $norm $B
    return ($x.Length -gt 0 -and $x -ceq $y)
}

# ---------------------------------------------------------------------------------------------
# Fork push url over SSH (SETUP-MLVWORKSTATION-SSH-PUSHURL-1). The global credential.helper is 'manager' (Invoke-PhasePackages), so every https push rides an OAuth token
# that an account event can kill. When 'ssh -T git@github.com' authenticates, remote.fork.pushurl is set to the SSH form of the fork url and the https FETCH url stays as it
# is. It lives in the repo's own config (not ~/.gitconfig), so a Codex lane with a separate HOME pushes the same way. This code never creates, copies, prints or registers a
# key and never writes under ~/.ssh (the probe runs with its own generated -F config, so the user's ssh config is never parsed, and with BatchMode, StrictHostKeyChecking=yes,
# CheckHostIP=no and UpdateHostKeys=no, so not even known_hosts is written); an unregistered key is an owner-only MANUAL line.
# credential.helper is NOT changed here. Only 'fork' is handled: 'origin' is the upstream ilia3101 repository, which is fetched and never pushed to.
# ---------------------------------------------------------------------------------------------
# '' when the url is not a plain github.com https or 'git@' ssh url of owner/repo; otherwise the SSH form 'git@github.com:owner/repo.git'. The owner and repo alphabet is
# [A-Za-z0-9._-] (\z, not $, so a trailing LF is never matched); an https url with userinfo, a port, a query or another host gives ''.
function ConvertTo-GitHubSshUrl {
    param([string]$Url)
    $m = [regex]::Match("$Url", '^(?:https://github\.com/|git@github\.com:)([A-Za-z0-9._-]+)/([A-Za-z0-9._-]+?)(?:\.git)?/?\z', [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
    if (-not $m.Success) { return '' }
    if ($m.Value.StartsWith('git@', [StringComparison]::OrdinalIgnoreCase) -and $m.Value -cnotmatch '^git@github\.com:[^/]+/[^/]+$') { return '' }   # the ssh form is exact: no trailing slash, lower-case user and host
    $owner = $m.Groups[1].Value; $repoName = $m.Groups[2].Value
    if ($owner -match '^\.+$' -or $repoName -match '^\.+$') { return '' }
    return "git@github.com:$owner/$repoName.git"
}

# What 'ssh -T git@github.com' said: authenticated only on exit 1 with GitHub's "successfully authenticated" text (exit 255 is a refused key, a host key or a network error).
function Get-GitHubSshProbeVerdict {
    param([int]$ExitCode, [string]$Output)
    if ($ExitCode -eq 1 -and "$Output" -match '(?i)successfully authenticated') { return @{ Authenticated = $true; Detail = 'authenticated' } }
    $first = @("$Output" -split "[`r`n]+" | Where-Object { $_.Trim() } | Select-Object -First 1)
    $text = $(if ($first.Count) { "$($first[0])".Trim() } else { 'no output' })
    if ($text.Length -gt 160) { $text = $text.Substring(0, 160) }
    return @{ Authenticated = $false; Detail = "ssh exited $ExitCode ($text)" }
}

# r4 B1 / B2 (class: a location or a file identity judged by its spelling, where only the file system knows what a path is): the canonical path and the file identity of an EXISTING
# path as the file system reports them, from one handle that follows the whole link chain: GetFinalPathNameByHandle resolves a SUBST drive, a DOS device
# mapping, a junction, a symbolic link and an 8.3 short name to the real long path; the volume serial plus file index identify one file whatever its spelling or case. Returns
# @{ Final; Id } or $null when the path cannot be opened or the native call is unavailable (callers fail closed). Id is '' when the volume reports no file index.
$script:PathIdentityOverride = $null   # test seam: a scriptblock taking the path and returning @{ Final; Id } or $null
function Initialize-PathIdentityType {
    if (-not ('MlvSetup.PathIdentity' -as [type])) {
        try {
            Add-Type -ErrorAction Stop -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
namespace MlvSetup {
    public static class PathIdentity {
        [StructLayout(LayoutKind.Sequential)]
        struct ByHandleInfo { public uint Attrs, C1, C2, A1, A2, W1, W2, Vol, SizeHigh, SizeLow, Links, IdHigh, IdLow; }
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern uint GetFinalPathNameByHandleW(SafeFileHandle h, StringBuilder buffer, uint length, uint flags);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool GetFileInformationByHandle(SafeFileHandle h, out ByHandleInfo info);
        // { final path, file identity } or null; access 0 (no data access), share all, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS (opens a directory too); a reparse point is followed
        public static string[] Query(string path) {
            using (SafeFileHandle h = CreateFileW(path, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
                if (h.IsInvalid) return null;
                StringBuilder sb = new StringBuilder(4096);
                uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0);
                if (n == 0 || n >= sb.Capacity) return null;
                ByHandleInfo info;
                string id = "";
                if (GetFileInformationByHandle(h, out info) && (info.IdHigh != 0 || info.IdLow != 0)) id = info.Vol.ToString("x8") + ":" + info.IdHigh.ToString("x8") + info.IdLow.ToString("x8");
                return new string[] { sb.ToString(), id };
            }
        }
        // r4 pass 9: the canonical path of the file an OPEN handle refers to (where a file this code just created physically is, whatever its path spells now), or null
        public static string FinalPath(SafeFileHandle h) {
            StringBuilder sb = new StringBuilder(4096);
            uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0);
            if (n == 0 || n >= sb.Capacity) return null;
            return sb.ToString();
        }
    }
}
'@
        } catch { return $false }
    }
    return $true
}
# r6 B1 (class: a lossy path transformation): the native '\\?\' prefix is dropped ONLY when the ordinary spelling names exactly the same file. Win32 path parsing removes a trailing dot or
# space from every segment (judge. becomes judge, a different folder), maps a reserved device name (CON, NUL.x, COM1 ...) to a device, and a path of MAX_PATH or more is not usable by
# a program that is not long-path aware: for those the native spelling is kept, which is the only exact one. A caller that must hand the path to another program refuses a native
# spelling (see Invoke-GitHubSshProbe); a caller that only deletes or compares uses it as it is.
function Test-OrdinarySpellingExact([string]$Plain) {
    if ($Plain.Length -ge 260) { return $false }
    $segs = @($Plain -split '\\')
    for ($i = 0; $i -lt $segs.Count; $i++) {
        $s = "$($segs[$i])"
        if (-not $s) { continue }
        if ($i -eq 0 -and $s -match '^[A-Za-z]:$') { continue }                       # the drive
        if ($s.EndsWith('.') -or $s.EndsWith(' ')) { return $false }
        if ($s.Contains(':')) { return $false }                                         # a stream name or a device-like segment
        if ((($s -split '\.', 2)[0]).TrimEnd(' ') -match '^(?i:CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|COM[0-9\u00B9\u00B2\u00B3]|LPT[0-9\u00B9\u00B2\u00B3])$') { return $false }
    }
    return $true
}
function Format-FinalPathName([string]$Final) {
    if ($Final.StartsWith('\\?\UNC\', [StringComparison]::OrdinalIgnoreCase)) {
        $plain = '\\' + $Final.Substring(8)
        if ((Test-OrdinarySpellingExact $plain)) { return $plain } else { return $Final }
    }
    if ($Final.StartsWith('\\?\', [StringComparison]::Ordinal)) {
        $plain = $Final.Substring(4)
        if ((Test-OrdinarySpellingExact $plain)) { return $plain } else { return $Final }
    }
    return $Final
}
function Get-PathIdentity {
    param([string]$Path)
    if ($script:PathIdentityOverride) { return (& $script:PathIdentityOverride $Path) }
    if (-not (Initialize-PathIdentityType)) { return $null }
    try { $q = [MlvSetup.PathIdentity]::Query([IO.Path]::GetFullPath($Path)) } catch { return $null }
    if (-not $q) { return $null }
    return @{ Final = (Format-FinalPathName "$($q[0])"); Id = "$($q[1])" }
}
# '' when the canonical path of the file behind an open handle cannot be read
function Get-HandleFinalPath($Handle) {
    if (-not (Initialize-PathIdentityType)) { return '' }
    try { $f = [MlvSetup.PathIdentity]::FinalPath($Handle) } catch { return '' }
    if (-not $f) { return '' }
    return (Format-FinalPathName "$f")
}
# Removes the given files (retried for about 2 s, whatever the caller's -WhatIf / -Confirm preference) and returns the ones that are still there.
function Remove-ProbeConfigFiles {
    param([string[]]$Paths)
    $list = @(@($Paths) | Where-Object { $_ } | Select-Object -Unique)
    for ($try = 0; $try -lt 20; $try++) {
        foreach ($p in $list) { try { Remove-Item -LiteralPath $p -Force -WhatIf:$false -Confirm:$false -ErrorAction SilentlyContinue } catch { } }   # a non-empty directory in its place throws even under SilentlyContinue
        if (@($list | Where-Object { Test-Path -LiteralPath $_ }).Count -eq 0) { break }
        Start-Sleep -Milliseconds 100
    }
    return @($list | Where-Object { Test-Path -LiteralPath $_ })
}

# r3 A3 (class: a location judged by its spelling, not by where it physically is): true when -Path, or any ancestor of it, has a '.ssh' segment, or is a link (directory junction or symbolic
# link) whose resolved target does (checked again on the target, up to 8 hops). A link that cannot be resolved counts as under .ssh (fail closed).
# r4 B1: and when the file system's own canonical path of the nearest existing ancestor has one (a SUBST drive or a DOS device mapping keeps its drive spelling in every .NET path and
# has no LinkTarget); a path whose canonical form cannot be read counts as under .ssh.
function Test-PathUnderSshDirectory {
    param([string]$Path, [int]$Depth = 0)
    if ($Depth -gt 8) { return $true }
    $full = [IO.Path]::GetFullPath($Path)
    if (@($full -split '[\\/]+' | Where-Object { $_ -ieq '.ssh' }).Count -gt 0) { return $true }
    $anchor = $full
    while ($anchor -and -not (Test-Path -LiteralPath $anchor)) {
        $up = Split-Path -Parent $anchor
        if (-not $up -or $up -ceq $anchor) { $anchor = ''; break }
        $anchor = $up
    }
    if (-not $anchor) { return $true }
    $canon = Get-PathIdentity -Path $anchor
    if (-not $canon -or -not $canon.Final) { return $true }
    if (@("$($canon.Final)" -split '[\\/]+' | Where-Object { $_ -ieq '.ssh' }).Count -gt 0) { return $true }
    $d = $full
    while ($d) {
        $item = Get-Item -LiteralPath $d -Force -ErrorAction SilentlyContinue
        if ($item -and $item.LinkTarget) {
            try { $target = $item.ResolveLinkTarget($true) } catch { return $true }
            if (-not $target) { return $true }
            if (Test-PathUnderSshDirectory -Path $target.FullName -Depth ($Depth + 1)) { return $true }
        }
        $parent = Split-Path -Parent $d
        if (-not $parent -or $parent -ceq $d) { break }
        $d = $parent
    }
    return $false
}

# The probe: ssh -T git@github.com with its own generated -F config (the user's ssh config is not read), never interactive (BatchMode, no password prompt, no host-key prompt and
# no known_hosts write), bounded by ConnectTimeout and a hard kill.
function Invoke-GitHubSshProbe {
    # -KeyFile is the key the Ssh phase configures for github.com; a test passes a scratch path. -TimeoutSec is clamped to 1..600 (pass 3 A7: WaitForExit takes int milliseconds)
    param([string]$SshExe = '', [int]$TimeoutSec = 20, [string]$KeyFile = '')
    $TimeoutSec = [Math]::Min(600, [Math]::Max(1, $TimeoutSec))
    if (-not $SshExe) { $c = Get-Command ssh -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1; if ($c) { $SshExe = $c.Source } }
    if (-not $SshExe) { return @{ Authenticated = $false; Detail = 'the OpenSSH client (ssh) is not installed' } }
    if (-not $KeyFile) { $KeyFile = Join-Path (Join-Path $env:USERPROFILE '.ssh') 'id_ed25519_github' }
    # adversary pass 3 A1 + A2 (class: the probe parsed the USER's whole ssh config, which can run commands while it is parsed (Match exec) and can turn on writes under ~/.ssh
    # (CheckHostIP appends the IP's host key to known_hosts even under StrictHostKeyChecking=yes)). The user's config is never read: ssh runs with -F <a minimal config this probe
    # writes into the temp folder and deletes afterwards>, and -F also drops the system-wide ssh_config. The generated config holds only what the probe needs: the key the Ssh
    # phase configures (when that file exists) and options that make the probe run nothing and write nothing: StrictHostKeyChecking=yes adds no host key, CheckHostIP=no and
    # UpdateHostKeys=no stop the two known_hosts writes that remain, ControlMaster=no / ControlPath=none leave no multiplexing socket, PermitLocalCommand=no, RemoteCommand=none,
    # ClearAllForwardings=yes and ForwardAgent=no stop a local or remote command and any forwarding. known_hosts is still read (the host key is checked against it).
    $cfgLines = [Collections.Generic.List[string]]::new()
    $cfgLines.Add('Host github.com'); $cfgLines.Add('    HostName github.com'); $cfgLines.Add('    User git')
    # adversary pass 4 A3: the key file goes on the command line (-i, handed over as UTF-16 and so exact for a profile path like C:\Users\Jose-with-accent), never into the config
    # file, which is plain ASCII and would turn a non-ASCII character of the path into '?' (IdentitiesOnly then missed the key). The config carries no path at all.
    $keyArgs = @()
    if (Test-Path -LiteralPath $KeyFile -PathType Leaf) { $keyArgs = @('-i', $KeyFile); $cfgLines.Add('    IdentitiesOnly yes') }
    foreach ($o in @('BatchMode yes', 'ConnectTimeout 10', 'StrictHostKeyChecking yes', 'CheckHostIP no', 'UpdateHostKeys no', 'ControlMaster no', 'ControlPath none', 'PermitLocalCommand no', 'RemoteCommand none', 'ClearAllForwardings yes', 'ForwardAgent no')) { $cfgLines.Add("    $o") }
    # adversary pass 5 A4: the config is never written beneath a '.ssh' directory (a TEMP / TMP that points into ~/.ssh would otherwise put it there): the first of the temp folder and
    # %LOCALAPPDATA%\Temp that exists and has no '.ssh' path segment is used; none = the probe fails closed without running ssh
    $cfgDir = ''
    foreach ($cand in @([IO.Path]::GetTempPath(), $(if ($env:LOCALAPPDATA) { Join-Path $env:LOCALAPPDATA 'Temp' } else { '' }))) {
        if (-not $cand -or -not (Test-Path -LiteralPath $cand -PathType Container)) { continue }
        $full = [IO.Path]::GetFullPath($cand)
        if (-not (Test-PathUnderSshDirectory $full)) { $cfgDir = $full; break }
    }
    if (-not $cfgDir) { return @{ Authenticated = $false; Detail = 'no temp folder outside a .ssh directory is available for the probe config (ssh was not run)' } }
    $cfgPath = Join-Path $cfgDir ("mlv-ssh-probe-" + [guid]::NewGuid().ToString('N') + '.conf')
    # r4 A2 / pass 9 (class: a mutable path used after it was checked): the folder was judged a moment ago, and a junction can be re-pointed between that judgement and any later use of
    # the path. So after the folder check the config is only ever handled by where it PHYSICALLY is: it is created with CreateNew (a file that already exists is never opened, so
    # only a file this call created is ever touched), its canonical path is read from the creating HANDLE (not from the path again), and that physical path is what ssh is given
    # (-F), what the cleanup deletes and what the leftover report names. Under a '.ssh' folder, or an unreadable location -> that file is removed and the probe fails closed before
    # ssh runs, through the same retrying removal and PROBE_CONFIG_NOT_DELETED report as after a probe.
    $cfgPhysical = ''; $cfgFail = ''; $cfgCreated = $false
    $cfgBytes = [Text.Encoding]::ASCII.GetBytes((($cfgLines -join "`n") + "`n"))
    if ($script:SshProbeConfigRaceHook) { & $script:SshProbeConfigRaceHook 'before-write' $cfgDir }   # test seam: a re-point between the folder check and the write
    $cfgStream = $null
    try {
        $cfgStream = [IO.FileStream]::new($cfgPath, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::Read)
        $cfgCreated = $true
        $cfgStream.Write($cfgBytes, 0, $cfgBytes.Length); $cfgStream.Flush()
        $cfgPhysical = Get-HandleFinalPath $cfgStream.SafeFileHandle
        if (-not $cfgPhysical) { $cfgFail = 'the probe config location could not be resolved after it was written' }
        elseif (@($cfgPhysical -split '[\\/]+' | Where-Object { $_ -ieq '.ssh' }).Count -gt 0) { $cfgFail = 'the probe config landed under a .ssh folder (the temp folder changed after it was checked)' }
        # r6 B1: a physical path that keeps its native '\\?\' spelling has no ordinary spelling that names the same file (a folder ending in a dot or space, a device name, a path of MAX_PATH or
        # more), so ssh cannot be handed that exact file: refused before ssh runs, and the cleanup below removes the file by this exact native path
        elseif ($cfgPhysical.StartsWith('\\?\', [StringComparison]::Ordinal)) { $cfgFail = 'the probe config landed at a path that has no ordinary spelling (a folder name ending in a dot or space, a device name, or a path over 259 characters), so ssh could not be given that exact file' }
    } catch { $cfgFail = "the probe's ssh config could not be written ($($_.Exception.Message))" }
    finally { if ($cfgStream) { try { $cfgStream.Dispose() } catch { } } }
    if ($script:SshProbeConfigRaceHook) { try { & $script:SshProbeConfigRaceHook 'after-create' $cfgDir $cfgPhysical } catch { } }   # test seam: another process holds the file that was just created
    if ($cfgFail) {
        $gone = @()
        if ($cfgCreated) { $gone = @(Remove-ProbeConfigFiles @($(if ($cfgPhysical) { $cfgPhysical } else { $cfgPath }))) }   # only a file this call created is removed
        if ($gone.Count -gt 0) { return @{ Authenticated = $false; Detail = "PROBE_CONFIG_NOT_DELETED $($gone -join ', ') could not be removed ($cfgFail; ssh was not run; delete it by hand)" } }
        return @{ Authenticated = $false; Detail = "$cfgFail (ssh was not run)" }
    }
    try {
        $psi = [System.Diagnostics.ProcessStartInfo]::new($SshExe)
        # the same options again on the command line (they win over the file): a second, independent statement of the no-run / no-write contract
        $sshOpts = @('BatchMode=yes', 'ConnectTimeout=10', 'StrictHostKeyChecking=yes', 'CheckHostIP=no', 'UpdateHostKeys=no', 'ControlMaster=no', 'ControlPath=none', 'PermitLocalCommand=no', 'RemoteCommand=none', 'ClearAllForwardings=yes', 'ForwardAgent=no')
        foreach ($a in @('-F', $cfgPhysical) + $keyArgs + @('-T') + @($sshOpts | ForEach-Object { '-o'; $_ }) + @('git@github.com')) { $psi.ArgumentList.Add($a) }
        $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.RedirectStandardInput = $true; $psi.CreateNoWindow = $true
        $proc = $null; $verdict = $null
        if ($script:SshProbeConfigRaceHook) { try { & $script:SshProbeConfigRaceHook 'before-ssh' $cfgDir $cfgPhysical } catch { } }   # test seam: a re-point between the physical check and ssh reading its -F file
        try { $proc = [System.Diagnostics.Process]::Start($psi) } catch { $verdict = @{ Authenticated = $false; Detail = "ssh could not be started ($($_.Exception.Message))" } }
        if (-not $verdict) {
            # r4 H1 (class: a child process whose termination is assumed): once ssh has started, EVERY way out of this block ends with the child terminated and the outcome known. A throw
            # after the start (the stdin close, a read task) is a failed verdict, never an escape with the child still running; a kill that throws is retried and then checked.
            $pid_ = $proc.Id
            try {
                if ($script:SshProbeAfterStartHook) { & $script:SshProbeAfterStartHook $proc }   # test seam: a failure right after the process started
                $proc.StandardInput.Close()
                $outTask = $proc.StandardOutput.ReadToEndAsync(); $errTask = $proc.StandardError.ReadToEndAsync()
                if (-not $proc.WaitForExit($TimeoutSec * 1000)) {
                    $verdict = @{ Authenticated = $false; Detail = "ssh did not answer within $TimeoutSec s" }
                } else {
                    # r8 B1 (class: an unbounded wait on a redirected pipe): the client has exited, but a descendant it started (a wrapper's background command) can keep the redirected
                    # stdout/stderr handles open, so the pipes never reach EOF and a bare .Result would wait for that descendant. The output is collected under its own bound; a pipe that
                    # stays open is a typed failed verdict, and the config cleanup below still runs.
                    $proc.WaitForExit()
                    if (-not [Threading.Tasks.Task]::WaitAll(@($outTask, $errTask), 3000)) {
                        $verdict = @{ Authenticated = $false; Detail = 'ssh exited but its output stayed open for more than 3 s (a process it started still holds the output pipes); the probe result is not used' }
                    } else {
                        $verdict = Get-GitHubSshProbeVerdict -ExitCode $proc.ExitCode -Output ("$($outTask.Result)`n$($errTask.Result)")
                    }
                }
            } catch {
                $verdict = @{ Authenticated = $false; Detail = "the ssh probe failed after ssh started ($($_.Exception.Message))" }
            } finally {
                $stopped = $false
                for ($k = 0; $k -lt 3 -and -not $stopped; $k++) {
                    try { if (-not $proc.HasExited) { $proc.Kill($true); [void]$proc.WaitForExit(5000) } } catch { }
                    try { $stopped = $proc.HasExited } catch { $stopped = $false }
                }
                if (-not $stopped) { $verdict = @{ Authenticated = $false; Detail = "ssh (pid $pid_) could not be terminated after the probe; the probe result is not used" } }
                $proc.Dispose()
            }
        }
    } finally {
        # adversary pass 4 A4: this is the probe's own temp file, so it is removed whatever the caller's -WhatIf / -Confirm preference is (Verify runs the probe under -WhatIf too).
        # adversary pass 5 A5: a removal that fails (a scanner or another process holds the file) is retried for about 2 s
        # r4 A2 / pass 9: only the PHYSICAL path of the file this call created is removed and checked: the path the probe was handed can be re-pointed (a junction) at a folder that holds an
        # unrelated file of the same name, which must never be deleted
        if ($script:SshProbeConfigRaceHook) { try { & $script:SshProbeConfigRaceHook 'after-ssh' $cfgDir $cfgPhysical } catch { } }   # test seam: a re-point between the ssh run and the cleanup
        $leftover = @(Remove-ProbeConfigFiles @($cfgPhysical))
    }
    # a config that is still there after the retries is a failed probe, whatever ssh said (fail closed: the contract is that the probe leaves nothing behind)
    if ($leftover.Count -gt 0) { return @{ Authenticated = $false; Detail = "PROBE_CONFIG_NOT_DELETED $($leftover -join ', ') could not be removed after the probe (delete it by hand); the probe result is not used" } }
    return $verdict
}

# PURE decision (no process, no config read): what to do with remote <fork>'s push url. -Urls = every remote.fork.url, -PushUrls = every remote.fork.pushurl (empty when unset),
# -Rules / -Names = Get-RemoteUrlContext. -Probe is invoked only after every url check passed (a refused remote never reaches the network). Returns @{ Decision; PushUrl; Reason }:
#   REFUSED       not a single url naming the fork, or a rewrite rule / remote name makes a url something Git would not connect to: change nothing
#   SKIPPED       the fork url is not a github.com https or ssh url: nothing to do
#   UNREGISTERED  ssh -T did not authenticate: SSH_KEY_UNREGISTERED (owner-only); change nothing
#   NOOP          pushes already go to exactly the SSH form
#   READY         authenticated and the push url is unset (or equals the https fetch url): set pushurl to PushUrl
#   FOREIGN       authenticated but a push url is neither the fetch url nor the SSH form: left as it is (fail closed)
# adversary pass 3 A4: a rewrite rule or a remote name that holds a control character (or starts with '-') cannot be compared as a string with certainty, so it is unsafe: '' when
# every rule and name is plain, otherwise the typed REMOTE_URL_UNSAFE reason.
function Get-SshContextRefusal {
    param([string[]]$Rules, [string[]]$Names)
    foreach ($x in @(@($Rules) | ForEach-Object { @{ K = 'url rewrite rule'; V = "$_" } }) + @(@($Names) | ForEach-Object { @{ K = 'remote name'; V = "$_" } })) {
        if (Test-RemoteUrlUnsafe "$($x.V)") { return "REMOTE_URL_UNSAFE a $($x.K) holds a control character or starts with '-' (refused: it cannot be compared with certainty)" }   # pass 4 A5: a leading '-' too
    }
    return ''
}

function Get-SshPushUrlDecision {
    # -Urls / -PushUrls are read across every config scope (what Git uses); -LocalUrls / -LocalPushUrls are the repository's own config file only (what a lane with another HOME sees).
    # A caller that passes no Local list says they are the same (pass 2 A3).
    param([string[]]$Urls, [string[]]$PushUrls, [string[]]$LocalUrls, [string[]]$LocalPushUrls, [string]$ExpectedUrl, [string[]]$Rules, [string[]]$Names, [scriptblock]$Probe)
    $Urls = @($Urls); $PushUrls = @($PushUrls)
    $LocalUrls = $(if ($PSBoundParameters.ContainsKey('LocalUrls')) { @($LocalUrls) } else { $Urls })
    $LocalPushUrls = $(if ($PSBoundParameters.ContainsKey('LocalPushUrls')) { @($LocalPushUrls) } else { $PushUrls })
    if ($Urls.Count -ne 1) { return @{ Decision = 'REFUSED'; PushUrl = ''; Reason = "remote.fork.url holds $($Urls.Count) value(s), expected exactly one" } }
    if (($LocalUrls -join "`n") -cne ($Urls -join "`n")) { return @{ Decision = 'REFUSED'; PushUrl = ''; Reason = 'remote.fork.url is not set only in the repository config (a global or system value counts too)' } }
    $fetch = "$($Urls[0])"
    $why = Get-SshContextRefusal -Rules $Rules -Names $Names
    if ($why) { return @{ Decision = 'REFUSED'; PushUrl = ''; Reason = $why } }
    $why = Get-RemoteUrlRefusal -Urls @($fetch) -Rules $Rules -Names $Names
    if ($why) { return @{ Decision = 'REFUSED'; PushUrl = ''; Reason = $why } }
    if (-not (Test-GitRemoteUrlSame $fetch $ExpectedUrl)) { return @{ Decision = 'REFUSED'; PushUrl = ''; Reason = "remote.fork.url $(Format-RemoteUrlForLog $fetch) does not name $ExpectedUrl" } }
    $ssh = ConvertTo-GitHubSshUrl $fetch
    if (-not $ssh) { return @{ Decision = 'SKIPPED'; PushUrl = ''; Reason = "remote.fork.url $(Format-RemoteUrlForLog $fetch) is not a plain github.com https or git@ url" } }
    $why = Get-RemoteUrlRefusal -Urls @($ssh) -Rules $Rules -Names $Names
    if ($why) { return @{ Decision = 'REFUSED'; PushUrl = $ssh; Reason = $why } }
    # adversary pass 1 A4: every configured push url gets the same refusal as the fetch url, BEFORE the probe (a control character, a rewrite rule or a remote name in a pushurl
    # is something Git would not connect to as written)
    foreach ($pu in $PushUrls) {
        $why = Get-RemoteUrlRefusal -Urls @("$pu") -Rules $Rules -Names $Names
        if ($why) { return @{ Decision = 'REFUSED'; PushUrl = $ssh; Reason = "remote.fork.pushurl: $why" } }
    }
    $p = & $Probe
    # adversary pass 1 A5: only a real [bool] $true authenticates; a string 'false' or a missing verdict is not an authentication
    if ($p -isnot [hashtable] -or $p.Authenticated -isnot [bool]) { return @{ Decision = 'UNREGISTERED'; PushUrl = $ssh; Reason = 'the probe returned no [bool] Authenticated verdict' } }
    if (-not $p.Authenticated) { return @{ Decision = 'UNREGISTERED'; PushUrl = $ssh; Reason = "$($p.Detail)" } }
    # adversary pass 2 A3: a push url that Git merges in from the global or system config is not in the repository config, so a lane with another HOME would not push over ssh: it is
    # neither counted as the ssh form nor replaced (a second pushurl in the repository would also make Git push to both)
    if (($LocalPushUrls -join "`n") -cne ($PushUrls -join "`n")) { return @{ Decision = 'FOREIGN'; PushUrl = $ssh; Reason = 'remote.fork.pushurl is also set outside the repository config (global or system), which a lane with another HOME would not see' } }
    # r4 B3 (class: an implicit default accepted where the contract names an explicit value): NOOP is exactly ONE repository-config push url equal to the SSH form. A fork FETCH url that is
    # already the SSH form with no push url set is not a NOOP: it is READY below (Setup writes the explicit push url, Verify reports SSH_PUSHURL_MISSING).
    if ($PushUrls.Count -eq 1 -and "$($PushUrls[0])" -ceq $ssh) { return @{ Decision = 'NOOP'; PushUrl = $ssh; Reason = 'pushes already go to the SSH form' } }
    if ($PushUrls.Count -eq 0 -or ($PushUrls.Count -eq 1 -and "$($PushUrls[0])" -ceq $fetch)) { return @{ Decision = 'READY'; PushUrl = $ssh; Reason = 'ssh authenticates' } }
    return @{ Decision = 'FOREIGN'; PushUrl = $ssh; Reason = "remote.fork.pushurl is $((@($PushUrls | ForEach-Object { Format-RemoteUrlForLog $_ })) -join ', '), neither the fetch url nor $ssh" }
}

# Test seam: a scriptblock that returns @{ Authenticated; Detail } instead of running ssh (the tests never touch the network).
$script:SshProbeOverride = $null
$script:SshProbeAfterStartHook = $null   # test seam: runs inside the probe right after ssh started (may throw)
$script:SshProbeConfigRaceHook = $null   # test seam: runs inside the probe with ('before-write' | 'after-ssh', the temp folder that was checked)
$script:SshPushUrlWriteHook = $null   # test seam: runs right before the pushurl write
$script:SshPushUrlAfterWriteHook = $null   # test seam: runs right after the write, before the post-write snapshot
$script:SshPushUrlTakeBackHook = $null   # test seam: runs right before the take-back of our value

# A git config value-pattern (POSIX ERE) that matches exactly this value: '^' + the value with every regex metacharacter escaped + '$'.
function ConvertTo-GitValueRegex([string]$Value) { return ('^' + [regex]::Replace("$Value", '([.^$*+?()\[\]{}|\\])', '\$1') + '$') }

# r3 A1: true when a 'git config --show-origin' origin ('file:<path>') names exactly -File (a full path). git prints a path relative to its working directory (-RepoDir) for the
# repository's own config in an ordinary clone and an absolute one in a linked worktree; an origin that is not a 'file:' one (command line, stdin, blob) is never the repository's file.
function Test-GitConfigOriginIsFile {
    param([string]$Origin, [string]$RepoDir, [string]$File)
    if (-not "$Origin".StartsWith('file:', [StringComparison]::Ordinal)) { return $false }
    try { $p = "$Origin".Substring(5); $full = [IO.Path]::GetFullPath($(if ([IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $RepoDir $p })) } catch { return $false }
    # r4 B2 (class: file identity judged by a case-folded spelling): an exact spelling match is the file; any other spelling (another case, a short name, a link) is the same file only when
    # the file system says so (volume serial + file index), since a case-sensitive directory holds 'Repo' and 'repo' as two files. No identity for either side -> not the file (fail closed).
    if ([string]::Equals($full, $File, [StringComparison]::Ordinal)) { return $true }
    if (-not (Test-Path -LiteralPath $full -PathType Leaf) -or -not (Test-Path -LiteralPath $File -PathType Leaf)) { return $false }
    $a = Get-PathIdentity -Path $full; $b = Get-PathIdentity -Path $File
    if (-not $a -or -not $b -or -not $a.Id -or -not $b.Id) { return $false }
    return ("$($a.Id)" -ceq "$($b.Id)")
}

# Everything the push url decision depends on, read once: the fork urls and push urls (every scope, and the repository's own file), the url rewrite rules and the remote names.
function Get-SshPushUrlConfigSnapshot {
    # adversary pass 5 A2 (class: a snapshot assembled from several git runs can mix two states of the configuration): every field comes from ONE 'git config -z --list --show-scope'
    # run, so urls, push urls, rewrite rules and remote names are one read of each config file, never a rule read before a writer and a url read after it.
    Assert-NoLegacyRemoteAlias -RepoDir $Repo
    # r3 A1 (class: a value is judged by a label that does not say where it is stored): a value is the REPOSITORY's own only when git labels it scope=local AND its origin is the repository's
    # own config file (the common git dir's 'config'); a value from an include.path file carries the including file's scope, but lives in a file a lane with another HOME may not have.
    $ownCfg = [IO.Path]::GetFullPath((Join-Path @(Get-GitDirsResolved -RepoDir $Repo)[1] 'config'))
    $tok = @(Get-GitConfigValuesRaw -RepoDir $Repo -List)
    $urls = [Collections.Generic.List[string]]::new(); $localUrls = [Collections.Generic.List[string]]::new(); $push = [Collections.Generic.List[string]]::new(); $localPush = [Collections.Generic.List[string]]::new()
    $rules = [Collections.Generic.List[string]]::new(); $names = [Collections.Generic.List[string]]::new()
    if ($tok.Count % 3 -ne 0) { throw "GIT_CONFIG_READ_FAILED git config --list --show-scope --show-origin printed $($tok.Count) token(s), expected scope/origin/entry triples" }
    for ($i = 0; $i -lt $tok.Count; $i += 3) {
        $scope = "$($tok[$i])"; $origin = "$($tok[$i + 1])"; $entry = "$($tok[$i + 2])"
        $nl = $entry.IndexOf("`n"); $key = $(if ($nl -ge 0) { $entry.Substring(0, $nl) } else { $entry }); $val = $(if ($nl -ge 0) { $entry.Substring($nl + 1) } else { '' })
        $own = ($scope -ceq 'local' -and (Test-GitConfigOriginIsFile -Origin $origin -RepoDir $Repo -File $ownCfg))
        if ($key -ceq 'remote.fork.url') { $urls.Add($val); if ($own) { $localUrls.Add($val) } }
        elseif ($key -ceq 'remote.fork.pushurl') { $push.Add($val); if ($own) { $localPush.Add($val) } }
        if ($key -match '^url\..*\.(insteadof|pushinsteadof)$') { $rules.Add($val) }
        if ($key.StartsWith('remote.', [StringComparison]::Ordinal)) { $dot = $key.LastIndexOf('.'); if ($dot -gt 7) { $names.Add($key.Substring(7, $dot - 7)) } }
    }
    return @{ Urls = [string[]]$urls.ToArray(); LocalUrls = [string[]]$localUrls.ToArray(); Push = [string[]]$push.ToArray(); LocalPush = [string[]]$localPush.ToArray(); Rules = [string[]]$rules.ToArray(); Names = [string[]]$names.ToArray() }
}
# adversary pass 3 A4: an unambiguous key. Every list is '<count>[<length>:<value>,...]' (a value is read by its length, so no value can look like a separator): the old
# U+001F / U+001E join made ["a<US>b"] and ["a","b"] one key.
function Get-SshPushUrlSnapshotKey($Snapshot) {
    return ((@('Urls', 'LocalUrls', 'Push', 'LocalPush', 'Rules', 'Names') | ForEach-Object {
        $items = @($Snapshot[$_] | ForEach-Object { "$_" })
        "$_=$($items.Count)[" + (($items | ForEach-Object { "$($_.Length):$_" }) -join ',') + ']'
    }) -join ';')
}

# Applies (or, with -VerifyOnly, only reports) the decision for the clone at $Repo. Setup: sets remote.fork.pushurl on READY. Verify: a READY or FOREIGN outcome is a typed
# failure (the probe authenticates, so the push url must already be the SSH form); a probe that does not authenticate is a MANUAL line, never a failure.
function Invoke-SshPushUrl {
    param([switch]$VerifyOnly, [scriptblock]$Probe = $null)
    if (-not $Probe) { $Probe = $(if ($script:SshProbeOverride) { $script:SshProbeOverride } else { { Invoke-GitHubSshProbe } }) }
    if (-not (Test-Path -LiteralPath (Join-Path $Repo '.git'))) { Write-Log "SSH_PUSHURL skipped: no clone at $Repo yet"; return }
    $snap = Get-SshPushUrlConfigSnapshot
    if ($snap.Urls.Count -eq 0) {
        # adversary pass 3 A6: Verify cannot confirm the push url of a clone that has no 'fork' remote (the Clone phase fails such a repo too), so there it is a typed failure, never a skip.
        # A clone that does not exist yet (above) stays a skip.
        if ($VerifyOnly) { Write-Log "SSH_PUSHURL_MISSING remote=fork: $Repo has no 'fork' remote, so no push url can be confirmed (run -Phase Clone)" 'ERROR'; $script:Failures.Add('SSH_PUSHURL_MISSING remote=fork') }
        else { Write-Log "SSH_PUSHURL skipped: $Repo has no 'fork' remote" }
        return
    }
    $d = Get-SshPushUrlDecision -Urls $snap.Urls -LocalUrls $snap.LocalUrls -PushUrls $snap.Push -LocalPushUrls $snap.LocalPush -ExpectedUrl $ForkUrl -Rules $snap.Rules -Names $snap.Names -Probe $Probe
    $ssh = $d.PushUrl
    # adversary pass 2 A1 / A4: the probe takes seconds and the decision used the configuration as it was BEFORE it. A READY or NOOP verdict (the two that claim an ssh push) is
    # only kept when the urls, the push urls in every scope, the rewrite rules and the remote names are still exactly what the decision saw.
    if ($d.Decision -ceq 'READY' -or $d.Decision -ceq 'NOOP') {
        $after = Get-SshPushUrlConfigSnapshot
        if ((Get-SshPushUrlSnapshotKey $snap) -cne (Get-SshPushUrlSnapshotKey $after)) {
            $script:Failures.Add('PUSHURL_CHANGED_DURING_PROBE remote=fork')
            throw "PUSHURL_CHANGED_DURING_PROBE the fork urls, push urls, url rewrite rules or remote names changed while ssh was probed (push urls now: $((@($after.Push | ForEach-Object { Format-RemoteUrlForLog $_ })) -join ', ')); nothing was written, re-run the phase"
        }
    }
    switch ($d.Decision) {
        'NOOP' { Write-Log "SSH_PUSH_READY remote=fork pushurl=$ssh" 'OK' }
        'READY' {
            if ($VerifyOnly) {
                Write-Log "SSH_PUSHURL_MISSING remote=fork expected=$ssh (ssh authenticates but remote.fork.pushurl is not set to it: run -Phase Clone)" 'ERROR'
                $script:Failures.Add('SSH_PUSHURL_MISSING remote=fork')
            } else {
                # adversary pass 2 A1: compare-and-set, not read-then-write. An UNSET pushurl is written with --add (it never replaces anything); an https pushurl equal to the fetch
                # url is replaced with --replace-all restricted to that exact value (git does it under its own config lock, and a value that is no longer there matches nothing,
                # so it is only appended to). Either way a foreign value that appeared between the re-read and the write is never removed: the read-back then holds more than
                # our value, we take back exactly ours, and the run fails typed.
                if ($script:SshPushUrlWriteHook) { & $script:SshPushUrlWriteHook }   # test seam: a writer that lands between the re-read above and the write below
                if ($snap.Push.Count -eq 0) { [void](Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'config', '--add', 'remote.fork.pushurl', $ssh)) }
                else { [void](Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'config', '--replace-all', 'remote.fork.pushurl', $ssh, (ConvertTo-GitValueRegex "$($snap.Push[0])"))) }
                if ($script:SshPushUrlAfterWriteHook) { & $script:SshPushUrlAfterWriteHook }   # test seam: a writer that lands right after the write
                # adversary pass 4 A1 (class: a verdict computed from a read that is older than the read it is checked against): ONE snapshot after the write ($post) decides everything
                # below, push urls included (ours / others come from $post.Push, never from an earlier read-back), so a push url that changed after the write is seen by the very
                # checks that decide the outcome.
                # r3 A4 (class: a throw before the cleanup): the re-read can throw (the legacy remote alias census, an unreadable config, LEASE_GIT_DIR_UNRESOLVED), and it then used to leave
                # both push urls in place with no typed failure. A throw is now a refusal like any other: ownership falls back to the repository config read on its own (one --local --get-all, no
                # census), our single copy is taken back, and the failure is recorded with the exception text. When even that read fails, nothing is taken back (ownership is unknown).
                $post = $null; $postPush = @(); $refusal = ''; $ours = 0; $others = 0; $scopeMismatch = $false
                try {
                $post = Get-SshPushUrlConfigSnapshot
                # adversary pass 5 A1: ownership is judged on the REPOSITORY's own push urls (LocalPush), and a push url that Git also merges in from the global or system config is a
                # failure of its own ($scopeMismatch): the value this run wrote lives in the repository config, so a copy elsewhere must not stand in for it
                $ours = @($post.LocalPush | Where-Object { "$_" -ceq $ssh }).Count; $others = @($post.LocalPush).Count - $ours
                if ($others -eq 0 -and $ours -ge 2) {
                    # adversary pass 3 A3: another run wrote the identical value. Two copies of one value are a PASS, normalised to one: the --replace-all is restricted to a pattern that
                    # matches only our exact value, so it can never remove anything else and never deletes both copies. The outcome is then decided from a fresh snapshot.
                    [void](Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'config', '--replace-all', 'remote.fork.pushurl', $ssh, (ConvertTo-GitValueRegex $ssh)))
                    $post = Get-SshPushUrlConfigSnapshot
                    $ours = @($post.LocalPush | Where-Object { "$_" -ceq $ssh }).Count; $others = @($post.LocalPush).Count - $ours
                }
                $scopeMismatch = ((Get-SshPushUrlSnapshotKey @{ Push = $post.Push }) -cne (Get-SshPushUrlSnapshotKey @{ Push = $post.LocalPush }))
                # adversary pass 3 A5: the refusal checks of the decision are run again AFTER the write, with the rules and names as they are now (a rule added between the last
                # snapshot compare and the write rewrites the ssh url, and a push url read back only looks at push urls). The fork url must also still be the one the decision saw.
                $refusal = Get-SshContextRefusal -Rules $post.Rules -Names $post.Names
                if (-not $refusal) { $refusal = Get-RemoteUrlRefusal -Urls (@($post.Urls) + @($post.Push)) -Rules $post.Rules -Names $post.Names }
                if (-not $refusal -and (Get-SshPushUrlSnapshotKey @{ Urls = $post.Urls; LocalUrls = $post.LocalUrls }) -cne (Get-SshPushUrlSnapshotKey @{ Urls = $snap.Urls; LocalUrls = $snap.LocalUrls })) { $refusal = 'the fork url changed during the write' }
                if (-not $refusal -and $scopeMismatch) { $refusal = 'a push url is also set outside the repository config (global or system, or an include.path file), which a lane with another HOME would not see' }
                $postPush = @($post.Push)
                } catch {
                    $refusal = "the configuration could not be re-read after the write: $($_.Exception.Message)"
                    $post = $null; $ours = 0; $others = 0
                    try { $postPush = @(Get-GitConfigValuesRaw -RepoDir $Repo -Key 'remote.fork.pushurl' -Local); $ours = @($postPush | Where-Object { "$_" -ceq $ssh }).Count; $others = $postPush.Count - $ours }
                    catch { $postPush = @(); $ours = 0; $others = 0; $refusal += "; and the repository push urls could not be read either: $($_.Exception.Message)" }
                }
                if ($others -gt 0 -or $ours -ne 1 -or $refusal) {
                    # take back only a value that is certainly ours: exactly one copy of the ssh url. Two or more copies with a foreign value present are left as they are (we cannot tell
                    # whose copy is whose, and never delete another run's value). adversary pass 4 A2/A6: the take-back is 'git config --unset' (not --unset-all): git does it under its
                    # config lock and REFUSES (exit 5, nothing deleted) when more than one value matches, so an identical value another run appended after the snapshot is never deleted
                    # with ours; and its exit code is what the message reports.
                    $takeBack = 'no value was taken back'
                    if ($ours -eq 1) {
                        if ($script:SshPushUrlTakeBackHook) { & $script:SshPushUrlTakeBackHook }   # test seam: a writer that lands between the snapshot and the take-back
                        $ub = Invoke-Native -Exe 'git' -Arguments @('-C', $Repo, 'config', '--unset', 'remote.fork.pushurl', (ConvertTo-GitValueRegex $ssh)) -AllowFail
                        # r4 A1: git config holds no owner for a value, so a copy of the ssh url that another run wrote is indistinguishable from ours (the declared identical-writer limit);
                        # the message says exactly that and names the copy count, so nobody reads "ours" as proven ownership
                        if ($ub -eq 0) { $takeBack = 'our value was taken back (one copy of the ssh url was removed; git config cannot tell an identical value that another run wrote from ours, so check remote.fork.pushurl by hand)' }
                        else {
                            # r3 A5: the message says what the configuration holds NOW: a --unset that found no match (a writer removed ours first) is "already gone", not "still set"
                            $left = -1; try { $left = @(Get-GitConfigValuesRaw -RepoDir $Repo -Key 'remote.fork.pushurl' -Local | Where-Object { "$_" -ceq $ssh }).Count } catch { }
                            $takeBack = $(if ($left -eq 0) { "our value is already gone (git config --unset exited ${ub}: no match)" } elseif ($left -gt 0) { "our value could NOT be taken back (git config --unset exited $ub; it is still set)" } else { "our value could NOT be taken back (git config --unset exited $ub; its state could not be re-read)" })
                        }
                    }
                    $script:Failures.Add('PUSHURL_CHANGED_DURING_PROBE remote=fork')
                    throw "PUSHURL_CHANGED_DURING_PROBE remote.fork.pushurl read back as '$((@($postPush | ForEach-Object { Format-RemoteUrlForLog $_ })) -join ' | ')' after the write, expected only $ssh$(if ($refusal) { "; $refusal" }); $takeBack and every other value was left as it is"
                }
                Write-Log "SSH_PUSH_READY remote=fork pushurl=$ssh" 'OK'
            }
        }
        'UNREGISTERED' { Write-Log "SSH_KEY_UNREGISTERED remote=fork ($($d.Reason)): owner-only. Register this host's GitHub key (owner-only checklist step 2, gh ssh-key add) and trust github.com once with ssh; no key was created, copied or registered, and remote.fork.pushurl was not changed" 'MANUAL' }
        'FOREIGN' {
            Write-Log "PUSHURL_FOREIGN remote=fork $($d.Reason): left as it is (never overwritten)" 'MANUAL'
            if ($VerifyOnly) { $script:Failures.Add('PUSHURL_FOREIGN remote=fork') }
        }
        'REFUSED' {
            Write-Log "PUSHURL_REFUSED remote=fork $($d.Reason): remote.fork.pushurl was not changed" 'MANUAL'
            # adversary pass 1 A1: Verify cannot confirm the push url of a refused remote (the probe was never run), so it fails closed like the Clone phase's CLONE_REMOTE_MISMATCH
            if ($VerifyOnly) { $script:Failures.Add('PUSHURL_REFUSED remote=fork') }
        }
        default { Write-Log "SSH_PUSHURL skipped: $($d.Reason)" }
    }
}

# ---------------------------------------------------------------------------------------------
# Phase: Qt (the repo pins Qt 6.10.2 win64_mingw + MinGW 13.1 via hash-locked aqtinstall)
# ---------------------------------------------------------------------------------------------
function Invoke-PhaseQt {
    $qmake = Join-Path $QtRoot "$QtVersion\mingw_64\bin\qmake.exe"
    $make = Join-Path $MingwDir 'bin\mingw32-make.exe'
    if ((Test-Path -LiteralPath $qmake) -and (Test-Path -LiteralPath $make)) { Write-Log "present: Qt $QtVersion and MinGW 13.1" 'OK'; return }
    $req = Join-Path $Repo '.github\requirements\aqtinstall.txt'
    if (-not (Test-Path -LiteralPath $req)) { Write-Log "QT_PREREQ_MISSING missing ${req}: run -Phase Clone first" 'ERROR'; $script:Failures.Add("QT_PREREQ_MISSING $req"); return }   # r15 pass 14 A5 sibling: a failure (exit 1)
    Update-SessionPath
    $venv = Join-Path $MlvTmp 'venv-aqt'
    $vpy = Join-Path $venv 'Scripts\python.exe'
    Invoke-Step "aqtinstall venv at $venv (hash-locked requirements from the repo)" {
        $ok = $false
        foreach ($sel in @('-3', '-V:3.12')) {
            if (Test-Path -LiteralPath $venv) { Remove-Item -LiteralPath $venv -Recurse -Force }
            if ($sel -eq '-V:3.12') { [void](Invoke-Native -Exe 'py' -Arguments @('install', '3.12') -AllowFail) }
            if ((Invoke-Native -Exe 'py' -Arguments @($sel, '-m', 'venv', $venv) -AllowFail) -ne 0) { continue }
            if ((Invoke-Native -Exe $vpy -Arguments @('-m', 'pip', 'install', '--disable-pip-version-check', '--no-input', '--only-binary=:all:', '--require-hashes', '-r', $req) -AllowFail) -eq 0) { $ok = $true; break }
            Write-Log "pip install under py $sel failed; trying the next interpreter" 'WARN'
        }
        if (-not $ok) { throw 'no interpreter could install the hash-locked aqtinstall' }
    }
    if (-not (Test-Path -LiteralPath $qmake)) {
        Invoke-Step "aqt install-qt $QtVersion win64_mingw (+qtmultimedia) into $QtRoot" {
            [void](Invoke-Native -Exe $vpy -Arguments @('-m', 'aqt', 'install-qt', '--outputdir', $QtRoot, 'windows', 'desktop', $QtVersion, 'win64_mingw', '-m', 'qtmultimedia'))
        }
    }
    if (-not (Test-Path -LiteralPath $make)) {
        Invoke-Step "aqt install-tool tools_mingw1310 into $QtRoot" {
            [void](Invoke-Native -Exe $vpy -Arguments @('-m', 'aqt', 'install-tool', '--outputdir', $QtRoot, 'windows', 'desktop', 'tools_mingw1310', 'qt.tools.win64_mingw1310'))
        }
    }
    if (-not ((Test-Path -LiteralPath $qmake) -and (Test-Path -LiteralPath $make)) -and -not $WhatIfPreference) {
        Write-Log "Qt fallback: run the Qt Online Installer (needs your Qt account), install to $QtRoot : Qt $QtVersion > MinGW 64-bit (+ Qt Multimedia) and Developer Tools > MinGW 13.1.0 64-bit" 'MANUAL'
    }
}

# ---------------------------------------------------------------------------------------------
# Phase: Export (SOURCE machine). Read-only towards tasks, hooks and the repo; writes only under
# $ExportDir. Secrets, credentials, auth tokens, ssh keys and session transcripts never enter it.
# ---------------------------------------------------------------------------------------------
# r16 (adversary pass 16 A1 sibling): a separator RUN ('[_.\-]*') may stand inside a compound name word, as the classifier allows (its role guards also call
# Test-CredentialNamePresent, which asks the classifier itself; this regex is never the narrower of the two)
$CredentialNameWords = 'SECRET|PASS[_.\-]*W(?:OR)?D|PRIVATE[_.\-]*KEY|API[_.\-]*KEY|ACCESS[_.\-]*KEY|AUTH[_.\-]*KEY|TOKEN|CREDENTIAL'
# r14 (hub ruling on adversary pass 10 A1-A3; replaces the r3..r12 per-format regex set: p5 A1, r10 A1, r11 S-B1, r12 A1/A2, r12 pass 9 B1/B2).
# Every pass since r10 found three more spellings of the same detector, so the per-format patterns (a quoted name/value pattern, an unquoted '=' pattern,
# two YAML patterns, two flow patterns, two netrc patterns, an npmrc pattern) are gone. There is ONE shape-agnostic rule, Get-CredentialKeyValueHitIndex:
#   a text is refused when a SECRET-NAMED KEY is followed by ANY NON-EMPTY VALUE, in
#     - a line form:  'k=v', 'k = v', 'k: v', 'set k=v', '"k": "v"', 'k = """v"""' (TOML triple quotes, across lines);
#     - a block form: 'k:' then the next non-blank, non-comment line, at any indent, with any number of comment and blank lines between ('password:\n  hunter2',
#                     'password: |\n  hunter2', 'password: # note\n  hunter2');
#     - a flow form:  '{k: v}', '{a: 1, k: v}', 'svc: { k: v }', and across line breaks ('{password:\n hunter2}');
#   plus a netrc record ('machine h login u password v', the same across lines, with any number of comment lines between; Get-CredentialNetrcHitIndex).
# A secret-named key is any key whose letters (case-insensitive, any separator: '_', '-', '.', camelCase) say password / passwd / pass_word, secret,
# credential, api_key / apikey, private_key, access_key, auth_key, token, or that has a part 'auth', 'authorization' or 'pwd' ('_auth', 'x-auth', 'AuthHeader';
# not 'author').
# r15 (hub ruling on adversary pass 12 A1-A3; doctrine bus 0fc7511 'spelling-chase-scanner-needs-a-deny-by-default-name' and d6d115b 'scanner-narrowing-needs-a-
# generated-must-refuse-sweep'): DENY BY DEFAULT on the key NAME. Five passes in a row drew three new spellings each, because r14 still STRIPPED the value
# (quotes, braces inside a sequence, comments, CDATA) before its exemption test and so judged a value that was not the one written. Now:
#   1. a text is refused when a secret-named key appears in it with ANY value. The value is the RAW text from the separator to the end of the record: the line form
#      to the end of the line; the block form ('k:' alone) through the next non-blank, non-comment line plus every following more-indented line; a flow
#      mapping / sequence element up to its ',' or the enclosing close; an XML element up to its matching close tag. A quoted run or a container is followed
#      across line breaks to its close. Nothing is stripped before the exemption test.
#   2. the ONLY exemptions (Test-CredentialValueExempt) are a closed literal list compared against that whole raw value after trimming outer whitespace only:
#      the empty string, '""', "''", 'null', '~', '[]', '{}', '***', an anchored '${NAME}' env reference and an anchored '<words>' placeholder; for XML an element
#      with no content at all. Anything else refuses: '[]hunter2', '""hunter2', '"x"', 'false', '4096' under 'max_tokens', '{ type: x }' under 'auth', and a
#      script variable assigned from code ('$Token = Get-Token'). Over-refusal is accepted (a dropped file is named in SECRET-SCAN.txt).
#   3. netrc: a netrc-shaped text in which 'password' / 'passwd' is followed by ANY further token refuses (no record tokenizer).
#   4. tools/workstation/test-workstation-state.ps1 carries a GENERATED must-refuse sweep over every wrapper combination and form.
#   5. MINI3-CUTOVER-CREDENTIAL-DETECTOR-DENY-BY-DEFAULT-1: a key NAME is judged as a reader decodes it. The second pass decodes every escape form a reader decodes in a
#      key (ConvertFrom-CredentialEscapes: YAML/JSON/TOML, XML character references, PowerShell backtick, octal, Python \N{}, URL %NN), and a key that still holds an
#      escape it could not decode is secret-named (deny by default). An XML element whose key= / name= attribute VALUE is secret-named and that carries any other
#      non-exempt attribute or content is a hit (Get-CredentialXmlAttrPairHitIndex). The generated sweep covers every escape form and the attribute pair.
#      r2: the second pass reads ONE normal form (Get-CredentialNormalForm: the whole text decoded to a fixed point, with a mask of decoded characters that keeps a
#      decoded value off the exemption list); an XML element's content runs to its depth-matched close tag.
#   NOT covered: a key name built from pieces at run time ('$k = "pass" + "word"'), a value produced by run-time evaluation, and a secret under a key whose name
#   says nothing (only the known token shapes in $SecretPatterns catch those).
# The r14 exemption list that r15 retires (kept here as the record of what changed): an unquoted boolean / null word (true, false, none, nil, undefined); a TOKEN
# key's all-digit count ('max_tokens = 4096'); a mapping value ('auth: { type: x }'); a script variable assigned from code ('$Token = Get-Token'); a quoted placeholder
# ('"${NAME}"'); three or more asterisks ('****'). Quoting never ends a value: text after a closing quote is part of the value ('""hunter2', '"x"y').
# A prose line such as 'Password: see the owner' is a hit by design (fail closed: a false positive costs one dropped file named in SECRET-SCAN.txt; a miss ships a
# secret). The detector is never narrowed to make a staged file pass (r11 F-B1). Every guard site (the Export stage scan and its typed EXPORT_CREDENTIAL_HIT line,
# the archive re-check, the Import bundle and host guards, the locked copy, the settings.json rewrite and the backup copy) calls Test-CredentialText /
# Get-CredentialHitLine, which call this rule and nothing else besides the known token shapes below.
# r15 pass 13 A2: between the name and its separator up to three CLOSING characters may stand (a quote, ']', ')', '}'), so a subscripted or braced script key is a key
# too: '${env:DB_PASSWORD} = ''x''', '$config[''password''] = ''x''', '$c["token"]="x"', '(password) = x'. (Blanks may stand before and after them.)
# r15 pass 14 A1: any whitespace, line breaks included, may stand between the name (and its closers) and the separator ('{"password"\n:"hunter2"}' is valid JSON).
# r16 (adversary pass 16 A1): the candidate name list is built from the classifier's own words with a RUN of separators ('[_.\-]*') allowed between ANY two letters,
# because Get-CredentialKeyClass strips every '_', '.' and '-' before it decides ('api__key', 'private..key', 'pass--word' are strong there). The old candidate
# regexes allowed at most one separator, and only at one place, so such a key was never even offered to the classifier. A wider candidate set is always safe: the
# classifier still decides every candidate ('a_u_t_h' is offered and rejected, as 'author' is).
# r16 (adversary pass 16 A2): any number of CLOSING characters may stand between the name and its separator ('$c[(("password"))] = "x"' has four); the r15 bound of
# three let a fourth closer hide the key. The run is linear (each step needs one closer), so it cannot backtrack catastrophically.
$CredentialNameCore = (@('password', 'passwd', 'secret', 'credential', 'apikey', 'privatekey', 'accesskey', 'auth', 'token', 'pwd') | ForEach-Object { (@($_.ToCharArray()) | ForEach-Object { [string]$_ }) -join '[_.\-/\\]*' }) -join '|'   # r19 pass 22 A1: '/' and '\' separate letters as '_' does ('api/key')
# r19 pass 21 A1: a '/' or '\' may stand inside a key name ('password/primary', 'vault\secret'): the name run is the classifier's own separators plus those two
# MINI3-CUTOVER-CREDENTIAL-KEY-NONASCII-NAME-1 (r2 pass 6 A4 successor, defect class: an ASCII-only name class): a non-ASCII character never hides a core. It is handled
# in ONE place, Get-CredentialKeyClass, which takes every non-ASCII character as a part boundary ('alphaPwd', 'authEtat' with an accented E, 'e-acute + Auth').
# The key run, its lookbehind and the part run below stay ASCII ON PURPOSE (r1 adversary A1): a non-ASCII character is a key-START boundary, and the key start decides
# the value framing (Test-CredentialFlowContext reads the character before it). A Unicode run started '{e-acute + auth=null,hunter2' right after '{', read it as a flow
# element and cut the value at ',' ('null', exempt); starting after the accent, as here, the value is 'null,hunter2'. The ASCII part run already splits at a non-ASCII
# character, so the key/value rule needs no Unicode class to find the core.
$CredentialKeyPattern = '(?i)(?<![A-Za-z0-9_.\-/\\])([A-Za-z0-9_.\-/\\]*?(?:' + $CredentialNameCore + ')[^\s"''`:=,;{}\[\]()<>]*)((?:\s*["''\]\)\}])*)\s*(:|=(?!=))'
$script:CredentialKeyRegex = [regex]::new($CredentialKeyPattern)
$script:CredentialKeyPartRegex = [regex]::new('[A-Za-z0-9_.\-/\\]+')   # r10: the name characters of a key candidate, one part per run (Get-CredentialKeyValueHitIndex)
# r15 (hub ruling on adversary pass 12 A1-A3, DENY BY DEFAULT on the key name): the value span regexes, the quoted-run regexes and the netrc record tokenizer of
# r14 are gone (they stripped quotes, braces, comments and CDATA before the exemption test). What is left is the CLOSED exemption list, compared against the whole
# RAW value after trimming outer whitespace only (Test-CredentialValueExempt), and the two netrc regexes (Get-CredentialNetrcHitIndex).
$script:CredentialExemptLiterals = @('""', "''", 'null', '~', '[]', '{}', '***')
# r15 pass 13 A1: every line separator form, rewritten to one '\n' at the detector's entry (Get-CredentialHitLine)
$script:CredentialLineBreakRegex = [regex]::new("\r\n|\r|\u0085|\u2028|\u2029")
$script:CredentialPlaceholderRegex = [regex]::new('^(?:\$\{[A-Za-z_][A-Za-z0-9_]*\}|<[A-Za-z_ -]+>)$')
# a netrc-shaped text: it carries a whitespace-delimited netrc keyword that opens or names a record ('machine', 'default', 'login', 'macdef')
# r25 (adversary pass 29 A1): a netrc reader (Python's netrc, curl) accepts a double-quoted token and a backslash inside a token, so 'login alice "password" hunter2' and
# 'password' written 'pass\word' are the same keywords. $q is the run of quote and backslash characters allowed around and between the letters of a keyword.
$script:NetrcQ = '[\\"'']*'
function Get-NetrcKeywordPattern([string]$Word) { return (($Word.ToCharArray() | ForEach-Object { [regex]::Escape([string]$_) }) -join $script:NetrcQ) }
$script:CredentialNetrcShapeRegex = [regex]::new('(?i)(?<!\S)' + $script:NetrcQ + '(?:' + ((@('machine', 'default', 'login', 'macdef') | ForEach-Object { Get-NetrcKeywordPattern $_ }) -join '|') + ')' + $script:NetrcQ + '(?!\S)')
# in a netrc-shaped text, the token 'password' (or 'passwd') followed by ANY further token (any line, comments included) is a credential
$script:CredentialNetrcPasswordRegex = [regex]::new('(?i)(?<!\S)' + $script:NetrcQ + '(?:' + (Get-NetrcKeywordPattern 'password') + '|' + (Get-NetrcKeywordPattern 'passwd') + ')' + $script:NetrcQ + '(?!\S)\s+\S')
# Files that hold credentials by ROLE on the host that receives a bundle, whatever else they contain (Import never replaces one that carries a credential).
$CredentialRoleFiles = @('settings.json', 'settings.local.json', 'config.toml', '.mcp.json', 'mcp.json', 'mcp_settings.json', 'hosts.yml', '.npmrc', '.netrc', '.git-credentials', 'credentials')
# Known token SHAPES: a secret by its own form, whatever key (if any) it stands under. These are not spellings of the key/value rule above.
$SecretPatterns = @(
    'sk-ant-[A-Za-z0-9_\-]{20,}', 'sk-proj-[A-Za-z0-9_\-]{20,}', 'sk-[A-Za-z0-9]{40,}',
    'gh[pousr]_[A-Za-z0-9]{30,}', 'github_pat_[A-Za-z0-9_]{30,}', 'xox[abprs]-[A-Za-z0-9\-]{10,}',
    '-----BEGIN [A-Z ]*PRIVATE KEY-----', '"(access|refresh|id)_?[Tt]oken"\s*:\s*"[^"]{16,}"', 'AKIA[0-9A-Z]{16}',
    # r14: a URL that carries a user AND a password ('https://alice:hunter2@example.org', the .git-credentials shape)
    # r19 pass 22 A3: an apostrophe is a legal password character ('https://alice:p''ass@host/'), so only '"', '<', '>' and blanks end the password run
    # r20 pass 23 A2: the same holds for the user part ('https://o''brien:hunter2@host/')
    # r25 pass 30 A3: a double quote (raw, or '\"' inside a JSON string) is a legal user or password character too ('https://alice:p"ass@host/'): git's own parser takes it
    '(?i)\b[a-z][a-z0-9+.\-]*://[^\s/:@<>]+:[^\s/@<>]+@'
)
# r14: the XML element form of the key/value rule ('<password>hunter2</password>', '<DbPassword>x</DbPassword>'); the attribute form 'password="x"' is the line form.
# r15 (pass 12 A2): the element's RAW content, from just after its opening tag to its matching closing tag (or to the end of the text when it is never closed), is
# its value. Nothing is removed first: a comment, a CDATA section ('<![CDATA[<!--hunter2-->]]>') or a child element is content, so it is never empty. This regex
# finds the OPENING tag of a secret-named element (Get-CredentialXmlHitIndex finds its close); a self-closing tag ('<password/>') has no content at all.
# r16 (adversary pass 16 A1 sibling): the same separator-run name list ($CredentialNameCore) as the key/value rule ('<api__key>x</api__key>')
# r1 adversary A6 sibling: a namespace prefix (or any name part) may hold non-ASCII name characters ('<e:password>' with an accented 'e'); only what ends a name is excluded
# r4 (adversary pass 9 A3, defect class: a quote-unaware tag tail): the tail of a start tag skips QUOTED attribute values whole, so '<password note="/>">hunter2</password>'
# ends at its real '>' and is not read as self-closing. A quoted value never holds a '<' (XML forbids it; an unmatched quote is one character), and the loop is atomic, so the
# tail is linear in the tag's length.
$script:CredentialXmlTagTail = '(?>(?:[^<>"'']|"[^"<]*"|''[^''<]*''|["''])*)>'
$script:CredentialXmlOpenRegex = [regex]::new('(?i)<(?![!?/])([^\s<>/="'']*?(?:' + $CredentialNameCore + ')[^\s<>/="'']*)(?=[\s/>])' + $script:CredentialXmlTagTail)
$script:SecretShapeRegex = [regex]::new(($SecretPatterns -join '|'))

# '' = not a secret-named key; 'strong' = the key says its value is a secret; 'count' = a TOKEN key that names a count ('max_tokens').
# r15: both non-empty classes are secret-named and meet the SAME closed exemption list; a count key's number ('max_tokens = 4096') is no longer exempt (accepted
# over-refusal: the file is dropped and named in SECRET-SCAN.txt). The class is kept so the report and a later narrowing can still tell the two apart.
# -AsciiParts (KEY-NONASCII-NAME-1 r1 adversary A1): the base split (separators and ASCII camelCase only). The key/value rule uses it: its ASCII part run already ends a
# part at a non-ASCII character, and a whole key that only the non-ASCII split makes strong would move the key start (and so the value framing) off the base reading.
function Get-CredentialKeyClass {
    param([string]$Key, [switch]$AsciiParts)
    $flat = ($Key -replace '[_.\-/\\]', '').ToLowerInvariant()   # r19 pass 21 A1: '/' and '\' separate a name's parts too
    if ($flat -match 'password|passwd|secret|credential|apikey|privatekey|accesskey|authkey') { return 'strong' }
    # KEY-NONASCII-NAME-1: every non-ASCII character (a letter, a mark, a digit, a symbol) is a part boundary, replaced BEFORE lowercasing (a non-ASCII letter that
    # lowercases to ASCII, the Kelvin sign, stays a boundary). The camelCase split was ASCII-only, so 'e-acute + Auth' and 'auth + E-acute + tat' made one part.
    # Deny by default: 'e-acute + auth' is strong here, where 'xauth' (an ASCII letter: another word, as 'author') is not. ASCII-only keys get the same parts as before.
    # -creplace, never -replace: a case-INSENSITIVE '[^\x00-\x7F]' skips the Kelvin sign U+212A and the dotted capital I U+0130 (case-equivalent to 'k' and 'i').
    $split = $Key -creplace '(?<=[a-z0-9])(?=[A-Z])', '_'
    if (-not $AsciiParts) { $split = $split -creplace '[^\x00-\x7F]+', '_' }
    $parts = @($split.ToLowerInvariant() -split '[_.\-/\\]+' | Where-Object { $_ })
    foreach ($p in $parts) { if ($p -ceq 'auth' -or $p -ceq 'pwd' -or $p -ceq 'authorization') { return 'strong' } }
    if (-not $flat.Contains('token')) { return '' }
    # a TOKEN key that names a count ('max_tokens', 'token_count', 'token_limit', 'num_tokens', 'token_budget') may hold a number; any other TOKEN key ('GH_TOKEN') is strong
    if ($flat -match 'tokens|count|limit|max|min|budget|num|size|usage|used') { return 'count' }
    return 'strong'
}

# r15 (hub ruling on adversary pass 12 A1-A3: DENY BY DEFAULT on the key NAME). This replaces Get-CredentialPlainSpan and Read-CredentialValueAt, which judged a
# value they had rewritten first: they stripped the quotes ('"x"' judged as 'x'), the braces inside a sequence ('["{hunter2}"]' judged as '[""]', pass 12 A1), a
# trailing ' #' comment, a trailing ';' or ',', and they returned an empty container without looking at what followed it ('[]hunter2', '{}hunter2', pass 12 A1).
# Nothing is stripped now. The value of a secret-named key is the RAW text from just after its separator to the end of the record, and only that raw text (outer
# whitespace trimmed, nothing else) meets the closed exemption list in Test-CredentialValueExempt.
#
# Get-CredentialRawValueEnd: the index just past the raw value that starts at $At. The scan walks the text once and tracks:
#   - a double-quoted run (a backslash escapes the next character) and a single-quoted run. A quote opens a run wherever it stands (also after other text), and a
#     run may cross line breaks; an unterminated run takes the rest of the text, which is never exempt (fail closed).
#   - the depth of '[' and '{' outside a quoted run. A container may cross line breaks; an unclosed container takes the rest of the text (fail closed).
# At depth 0 and outside a quoted run the value ends at a line break. Inside a flow mapping or flow sequence ($Flow) it also ends at a ',' and at a ']' or '}'
# that closes the ENCLOSING container. Nothing else ends a value: text after a closing quote, after an empty container or after a comment marker ('""hunter2',
# '[]hunter2', '{}hunter2', '"" # note') is part of it, so such a value is never one of the exempt literals.
function Get-CredentialRawValueEnd {
    param([string]$Text, [int]$At, [bool]$Flow)
    $n = $Text.Length
    $i = $At
    $depth = 0
    $quote = [char]0
    while ($i -lt $n) {
        $c = $Text[$i]
        if ($quote -ne [char]0) {
            if ($quote -eq [char]'"' -and $c -eq [char]'\' -and $i + 1 -lt $n) { $i += 2; continue }
            if ($c -eq $quote) { $quote = [char]0 }
            $i++
            continue
        }
        if ($c -eq [char]'"' -or $c -eq [char]"'") { $quote = $c; $i++; continue }
        if ($c -eq [char]'[' -or $c -eq [char]'{') { $depth++; $i++; continue }
        if ($c -eq [char]']' -or $c -eq [char]'}') {
            if ($depth -gt 0) { $depth--; $i++; continue }
            if ($Flow) { return $i }   # the close of the enclosing flow container
            $i++
            continue
        }
        if ($depth -eq 0) {
            if ($c -eq [char]"`n" -or $c -eq [char]"`r") { return $i }
            if ($Flow -and $c -eq [char]',') { return $i }
        }
        $i++
    }
    return $n
}

# True when the raw text ends at a line break (or at the end of the text) from $At on: only blanks and tabs stand between.
function Test-CredentialAtLineEnd {
    param([string]$Text, [int]$At)
    $i = $At
    while ($i -lt $Text.Length -and ($Text[$i] -eq [char]' ' -or $Text[$i] -eq [char]"`t")) { $i++ }
    return ($i -ge $Text.Length -or $Text[$i] -eq [char]"`r" -or $Text[$i] -eq [char]"`n")
}

# The index of the first character of the next line (after $From, which is at a line break or the end) that is neither blank nor a '#' comment; -1 when none.
function Get-CredentialNextValueLine {
    param([string]$Text, [int]$From)
    $n = $Text.Length
    $p = $From
    while ($p -lt $n) {
        $nl = $Text.IndexOf("`n", $p)
        if ($nl -lt 0) { return -1 }
        $p = $nl + 1
        $q = $p
        while ($q -lt $n -and ($Text[$q] -eq ' ' -or $Text[$q] -eq "`t" -or $Text[$q] -eq "`r")) { $q++ }
        if ($q -ge $n) { return -1 }
        if ($Text[$q] -eq "`n") { $p = $q; continue }
        if ($Text[$q] -eq '#') { $p = $q; continue }
        return $q
    }
    return -1
}

# r14 pass 11 A2: the text of the lines after $From (a line break or the end) that are more indented than the key ($KeyIndent), up to the first non-blank line that is
# not; blank lines are skipped, and '#' comment lines too unless -KeepComments (a block scalar's '#' is content). Joined with blanks.
function Get-CredentialIndentedBlock {
    param([string]$Text, [int]$From, [int]$KeyIndent, [bool]$KeepComments)
    $n = $Text.Length
    $parts = [System.Collections.Generic.List[string]]::new()
    $p = $From
    while ($p -lt $n) {
        $nl = $Text.IndexOf("`n", $p)
        if ($nl -lt 0) { break }
        $s = $nl + 1
        $e = $Text.IndexOf("`n", $s); if ($e -lt 0) { $e = $n }
        $line = $Text.Substring($s, $e - $s).TrimEnd("`r")
        $p = $e
        if (-not $line.Trim()) { continue }
        $ind = $line.Length - $line.TrimStart(' ', "`t").Length
        # r15 (pass 12, deny by default): a '#' comment line never ends the block, at any indent ('password: ""\n# note\n  hunter2' keeps 'hunter2' in the value),
        # and with -KeepComments it is part of the raw value (the r15 caller always passes $true: nothing is stripped before the exemption test)
        $isComment = $line.TrimStart().StartsWith('#')
        if ($ind -le $KeyIndent -and -not $isComment) { break }
        if (-not $KeepComments -and $isComment) { continue }
        $parts.Add($line.Trim())
    }
    return ($parts -join ' ')
}

# True when the key at $KeyStart stands inside a flow mapping: the previous non-blank character (line breaks included) is '{', or a ',' (for '=' only when a '{'
# opened earlier on that line is still open: a TOML inline table, not a cmd / CSV ',KEY=value,more' line).
function Test-CredentialFlowContext {
    param([string]$Text, [int]$KeyStart, [string]$Sep)
    $i = $KeyStart - 1
    if ($i -ge 0 -and ($Text[$i] -eq '"' -or $Text[$i] -eq "'")) { $i-- }
    while ($i -ge 0 -and [char]::IsWhiteSpace($Text[$i])) { $i-- }
    if ($i -lt 0) { return $false }
    if ($Text[$i] -eq '{') { return $true }
    if ($Text[$i] -ne ',') { return $false }
    if ($Sep -eq ':') { return $true }
    $ls = $Text.LastIndexOf("`n", $i) + 1
    $seg = $Text.Substring($ls, $i - $ls)
    return (($seg.Split('{').Count - 1) -gt ($seg.Split('}').Count - 1))
}

# r15 (hub ruling, pass 12): the CLOSED exemption list, and nothing else. $Raw is the whole raw value as written (Get-CredentialRawValueEnd, the block lines, or an
# XML element's content); only its outer whitespace is trimmed. Exempt: the empty string, '""', "''", 'null', '~', '[]', '{}', '***' (each compared exactly,
# case-sensitive), an env reference '${NAME}' and a placeholder '<words>' (each anchored over the whole value). Everything else is a credential, including any text
# after an empty container ('[]hunter2'), a quoted literal ('"x"'), a boolean ('false'), a number ('4096') and a mapping ('{ type: x }'). Over-refusal is accepted.
# r2 (the one normalisation step, Get-CredentialNormalForm): in the DECODED pass, $script:CredentialDecodedMask marks every character a decode produced. A value whose
# span [$From, $To) holds one is NEVER exempt (deny by default: '"password": \156ull' reads as 'password: null' only because the value was decoded too).
# -Xml: an XML element's content is never the '<words>' placeholder ('<entry key="password"><entry></entry>hunter2</entry>': '<entry>' is a child element).
$script:CredentialDecodedMask = $null
function Test-CredentialValueExempt {
    param([string]$Raw, [int]$From = -1, [int]$To = -1, [switch]$Xml)
    if ($From -ge 0 -and $null -ne $script:CredentialDecodedMask) {
        $mk = $script:CredentialDecodedMask
        $a = [Math]::Min($From, $mk.Length); $b = [Math]::Min([Math]::Max($To, $a), $mk.Length)
        if ($b -gt $a -and $mk.IndexOf('1', $a, $b - $a) -ge 0) { return $false }
    }
    $s = $(if ($null -eq $Raw) { '' } else { $Raw.Trim() })
    if ($s.Length -eq 0) { return $true }
    if ($script:CredentialExemptLiterals -ccontains $s) { return $true }
    if ($Xml -and $s.StartsWith('<')) { return $false }
    return $script:CredentialPlaceholderRegex.IsMatch($s)
}

# r2 (pass 3 A2, and its pre-existing twin in Get-CredentialXmlHitIndex): the index of the close tag that MATCHES the element opened just before $Start (depth-aware: a
# nested '<name>' opens one more level, '<name/>' none), -1 when it is never closed.
function Get-CredentialXmlCloseIndex {
    param([string]$Text, [string]$Name, [int]$Start)
    $depth = 1
    foreach ($t in [regex]::new('(?i)<(/?)' + [regex]::Escape($Name) + '(?=[\s/>])' + $script:CredentialXmlTagTail).Matches($Text, $Start)) {   # r4 pass 9 A3 sibling: quote-aware tail
        if ($t.Groups[1].Value -eq '/') { $depth--; if ($depth -eq 0) { return $t.Index } }
        elseif (-not $t.Value.EndsWith('/>')) { $depth++ }
    }
    return -1
}

# DENY-BY-DEFAULT-1 S1 (deny by default): an escape that is still in the text after ConvertFrom-CredentialEscapes could not be decoded (an out-of-range '\U0011FFFF',
# '&#99999999;' or '`u{110FFFF}', an unknown '\N{NAME}', a '\x' or octal form with no valid digits). A key that holds one is secret-named whatever its letters say
# (Get-CredentialKeyValueHitIndex -Residual, Get-CredentialXmlAttrPairHitIndex -Residual), so no spelling a reader might still decode to 'password' can hide a key.
# Only the DECODED copy is judged this way (Get-CredentialHitLine): in the raw text every escape is still present and the rule would refuse an accented key.
# r1 adversary A3: a '%NN' still in a key after decoding (it decodes to a character that is not a name character, '%20') is undecodable too ('a%20b=c' refuses: accepted
# over-refusal). A backtick before a letter is NOT an introducer (a Markdown code span '`token`: x' would refuse everywhere); '`u{' is.
# r1 adversary pass 2 A3: an XML entity reference other than the five predefined ones ('&w;' declared in a DTD) is undecodable here too.
# r2 (pass 3 A4): an entity NAME is any run of XML name characters, non-ASCII included ('&' + U+00E9 + ';'); only what cannot stand in a name ends it.
# r2 (pass 3 A1, defect class "a key is found only after a listed predecessor"): a residual key starts after ANY character (no lookbehind), so 'db:pass&w;ord=' and
# 'db=pass\U0011FFFFord:' are keys too. Over-refusal is accepted.
$script:CredentialResidualIntro = '(?:\\N\{[^}\n]*\}|(?<!\\)\\[xuUN0-7]|&#|`u\{[0-9A-Fa-f]*\}?|%[0-9A-Fa-f]{2}|&(?!(?:amp|lt|gt|quot|apos);)[^\s&;<>"''=]+;)'
$script:CredentialResidualUnit = '(?:\\N\{[^}\n]*\}|`u\{[0-9A-Fa-f]*\}?|[^\s"''=:,{}\[\]()<>])'
$script:CredentialResidualIntroRegex = [regex]::new($script:CredentialResidualIntro)
# r4 (sol r3 A3 sibling, unbounded work): the lazy unit run before the introducer is quadratic on a long run of name characters, so this rule runs only when the text holds an
# introducer at all, and under a match timeout: a timeout is the typed CREDENTIAL_DECODE_LIMIT refusal (Test-CredentialDecodeLimitError), deny by default.
$script:CredentialResidualKeyRegex = [regex]::new('(' + $script:CredentialResidualUnit + '*?' + $script:CredentialResidualIntro + $script:CredentialResidualUnit + '*)((?:\s*["''\]\)\}])*)\s*(:|=(?!=))', [System.Text.RegularExpressions.RegexOptions]::None, [TimeSpan]::FromSeconds(20))

# The one key/value rule: the index of the first secret-named key that carries a value, -1 when there is none.
# DENY-BY-DEFAULT-1: with -Residual a key that holds an undecodable escape ($script:CredentialResidualKeyRegex) is a candidate too, and always secret-named.
function Get-CredentialKeyValueHitIndex {
    param([string]$Text, [bool]$Residual = $false)
    $n = $Text.Length
    $cands = [System.Collections.Generic.List[object]]::new()
    foreach ($m in $script:CredentialKeyRegex.Matches($Text)) { $cands.Add([pscustomobject]@{ M = $m; Residual = $false }) }
    if ($Residual -and $script:CredentialResidualIntroRegex.IsMatch($Text)) { foreach ($m in $script:CredentialResidualKeyRegex.Matches($Text)) { $cands.Add([pscustomobject]@{ M = $m; Residual = $true }) } }
    # r1 adversary A8: in text order, so the first hit (and the line the report names) is the earliest key of either kind
    foreach ($cand in @($cands | Sort-Object { $_.M.Groups[1].Index })) {
        $m = $cand.M
        $key = $m.Groups[1].Value
        $class = $(if ($cand.Residual) { 'strong' } else { Get-CredentialKeyClass $key -AsciiParts })   # KEY-NONASCII-NAME-1 r1 A1: the base framing
        $keyOff = 0
        # r10 (adversary pass 18 A1, defect class: a wider candidate swallows a narrower one): the candidate's trailing run takes any character that does not end a key (r9 B2), so the
        # leftmost match of 'https://author.example/?pwd=hunter2' is '//author.example/?pwd' (rejected as a whole) and the matches never overlap, which hid the real key 'pwd'. A rejected
        # candidate is judged again PART BY PART: each run of the classifier's own name characters, in text order (disjoint runs, so linear). The first secret-named part is the key.
        if (-not $class) {
            foreach ($seg in $script:CredentialKeyPartRegex.Matches($key)) {
                $segClass = Get-CredentialKeyClass $seg.Value -AsciiParts
                if ($segClass) { $class = $segClass; $keyOff = $seg.Index; break }
            }
        }
        if (-not $class) { continue }
        $keyStart = $m.Groups[1].Index + $keyOff
        $sep = $m.Groups[3].Value
        # r15: a script variable ('$Token = Get-Token') is no longer exempt (deny by default: the ONLY exemptions are the closed literal list)
        $flow = Test-CredentialFlowContext -Text $Text -KeyStart $keyStart -Sep $sep
        $p = $m.Index + $m.Length
        while ($p -lt $n -and ($Text[$p] -eq ' ' -or $Text[$p] -eq "`t")) { $p++ }
        # r15 LINE form (and flow / sequence form): the raw text from the separator to the end of the record (a line break at depth 0; in a flow container also a ','
        # or the enclosing close); a quoted run or a container that crosses line breaks is followed to its close.
        $end = Get-CredentialRawValueEnd -Text $Text -At $p -Flow $flow
        $raw = $Text.Substring($p, $end - $p)
        # r2: the span the decoded-character mask is read over (Test-CredentialValueExempt -From -To). r2 pass 4 A1 (defect class: a decoded character that SHAPES the
        # value, not only one inside it): the span runs from the separator itself (a decoded blank before 'null' is skipped by the reader above), through the character that
        # ENDS the value (a decoded ',' or line break), and over every line a block-form lookup reads (a decoded '#' turns a line into a comment).
        $vFrom = $m.Groups[3].Index; $vTo = $end + 1
        if ($sep -eq ':') {
            $ls0 = $(if ($keyStart -eq 0) { 0 } else { $Text.LastIndexOf("`n", $keyStart - 1) + 1 })
            $keyIndent = 0
            while ($ls0 + $keyIndent -lt $n -and ($Text[$ls0 + $keyIndent] -eq ' ' -or $Text[$ls0 + $keyIndent] -eq "`t")) { $keyIndent++ }
            # r15 BLOCK form: nothing after 'k:' on its line. The value is the raw text from that line break through the first later line that is neither blank nor a
            # '#' comment (at ANY indent; the comment lines between are part of the raw value) and the record that line opens.
            if (-not $raw.Trim() -and (Test-CredentialAtLineEnd -Text $Text -At $end)) {
                $q = Get-CredentialNextValueLine $Text $end
                $vTo = $n
                if ($q -ge 0) {
                    $qEnd = Get-CredentialRawValueEnd -Text $Text -At $q -Flow $flow
                    $raw = $Text.Substring($end, $qEnd - $end)
                    $end = $qEnd
                }
            }
            # r15: outside a flow container every following line more indented than the key is part of the value too (a block scalar 'password: |', a plain
            # continuation 'password: ""\n  hunter2'), comment lines included and never ending it
            if (-not $flow) {
                $more = Get-CredentialIndentedBlock -Text $Text -From $end -KeyIndent $keyIndent -KeepComments $true
                if ($more.Trim()) { $raw = $raw + "`n" + $more; $end = $n }   # r2: the mask span runs to the end (over-refusal only)
            }
        }
        # r16 (adversary pass 15 A1, deny by default): 'k=' with nothing after it on its line takes the next line that is neither blank nor a '#' comment as its value,
        # exactly like the ':' block form. PowerShell continues an assignment across the line break ('$password =' then "'hunter2'" assigns hunter2), so the old reading
        # ('k=' then a later line is not a key/value record) let that through. 'k=' at the very end of the text (no later value line) is still the empty raw value
        # (exempt). Over-refusal is accepted: an ini 'password=' followed by an unrelated 'user=bob' line is now refused (the file is named in SECRET-SCAN.txt).
        if ($sep -ne ':' -and -not $raw.Trim() -and (Test-CredentialAtLineEnd -Text $Text -At $end)) {
            $q = Get-CredentialNextValueLine $Text $end
            $vTo = $n
            if ($q -ge 0) {
                $qEnd = Get-CredentialRawValueEnd -Text $Text -At $q -Flow $flow
                $raw = $Text.Substring($end, $qEnd - $end)
                $end = $qEnd
            }
        }
        if (Test-CredentialValueExempt $raw -From $vFrom -To ([Math]::Max($vTo, $end + 1))) { continue }
        return $keyStart
    }
    return -1
}

# r15 (hub ruling on pass 12 A3): netrc WITHOUT a record tokenizer. The r14 tokenizer split a quoted multi-word login ('login "alice smith"') on its blank, read
# 'smith"' as a word that ends the record and so ignored the 'password hunter2' after it. The decision now needs no record at all: a NETRC-SHAPED text (one that
# carries a whitespace-delimited 'machine', 'default', 'login' or 'macdef' token anywhere) in which the token 'password' or 'passwd' is followed by ANY further
# token (on any later line, a '#' comment or a quoted '""' included) is a credential. Over-refusal is accepted: prose that says 'login' and then 'password x' is a
# hit. Returns the index of that 'password' token, -1 when there is none.
function Get-CredentialNetrcHitIndex {
    param([string]$Text)
    if (-not $script:CredentialNetrcShapeRegex.IsMatch($Text)) { return -1 }
    $pw = $script:CredentialNetrcPasswordRegex.Match($Text)
    if ($pw.Success) { return $pw.Index }
    return -1
}

# r15 (pass 12 A2): the XML element form. For every OPENING tag of a secret-named element (namespace prefix ignored) that is not self-closing, the value is the RAW
# content from just after that tag to the first matching closing tag '</name>' (or to the end of the text when it is never closed). Nothing is removed first: a
# comment, a CDATA section or a child element is content. Exempt only when that content is empty after trimming outer whitespace (an element with no content at
# all) or one of the closed literals of Test-CredentialValueExempt. Returns the index of the opening tag, -1 when there is none.
function Get-CredentialXmlHitIndex {
    param([string]$Text)
    foreach ($xm in $script:CredentialXmlOpenRegex.Matches($Text)) {
        $name = $xm.Groups[1].Value
        if (-not (Get-CredentialKeyClass ($name -replace '^.*:', ''))) { continue }
        if ($xm.Value.EndsWith('/>')) { continue }   # '<password/>', '<password x="1" />': no content at all (its attributes are judged by the line form)
        $start = $xm.Index + $xm.Length
        $ci = Get-CredentialXmlCloseIndex -Text $Text -Name $name -Start $start   # r2 (pass 3 A2 pre-existing twin): depth-aware, '<password><password></password>x</password>'
        if ($ci -lt 0) { $ci = $Text.Length }
        if (Test-CredentialValueExempt $Text.Substring($start, $ci - $start) -From ($start - 1) -To ($ci + 1) -Xml) { continue }   # r2 pass 4 A1 sibling: the delimiters too
        return $xm.Index
    }
    return -1
}

# r19 pass 21 A1: a TOML / INI TABLE whose header names a secret ('[auth]', '[[auth.primary]]', '[tool.token]') holds a credential whenever any line of its body (up to the
# next table header) carries a value that is not on the closed exemption list, or has no key/value form at all (deny by default: 'key = "hunter2"' under '[auth]' names no
# secret by its own key). A body of blank and '#' comment lines holds nothing. Returns the index of the header, -1 when there is none.
# r19 pass 22 A2: a quoted name part may hold brackets ('["secret[primary]"]'), so a quoted run is one unit of the header name
# r23 (adversary pass 27 A2): an INI header may end in a ';' comment too ('[auth] ; connection settings'); only '#' was allowed, so that table was never seen
$script:CredentialTableHeaderRegex = [regex]::new('(?m)^[ \t]*\[{1,2}[ \t]*((?:"(?:[^"\\\r\n]|\\[^\r\n])*"|''[^''\r\n]*''|[^\[\]\r\n"''])+?)[ \t]*\]{1,2}[ \t]*(?:[#;][^\n]*)?$')
# r1 adversary A7: with -Residual (the decoded copy) a header name that still holds an undecodable escape ('["pass\U0011FFFFord"]') is secret-named too (deny by default).
function Get-CredentialTableHitIndex {
    param([string]$Text, [bool]$Residual = $false)
    $heads = @($script:CredentialTableHeaderRegex.Matches($Text))
    for ($h = 0; $h -lt $heads.Count; $h++) {
        $name = ($heads[$h].Groups[1].Value -replace '["'']', '')
        if (-not (Get-CredentialKeyClass $name) -and -not ($Residual -and $script:CredentialResidualIntroRegex.IsMatch($heads[$h].Groups[1].Value))) { continue }
        $from = $heads[$h].Index + $heads[$h].Length
        $to = $(if ($h + 1 -lt $heads.Count) { $heads[$h + 1].Index } else { $Text.Length })
        $lo = $from
        foreach ($line in @($Text.Substring($from, $to - $from) -split "`n")) {
            $lFrom = $lo; $lo += $line.Length + 1
            $l = $line.Trim()
            if (-not $l -or $l.StartsWith('#')) { continue }
            $kv = [regex]::Match($l, '^[^=:]*[=:]\s*(.*)$')
            if (-not $kv.Success -or -not (Test-CredentialValueExempt $kv.Groups[1].Value -From $lFrom -To ($lFrom + $line.Length + 1))) { return $heads[$h].Index }
        }
    }
    return -1
}

# DENY-BY-DEFAULT-1 S2: the XML ATTRIBUTE PAIR. A .NET config ('<add key="password" value="x" />', '<add name="Db" connectionString="..." />'), a settings file
# ('<setting name="ApiToken" serializeAs="String"><value>x</value></setting>') or a Java properties XML ('<entry key="db.password">x</entry>') puts the secret NAME in
# an attribute VALUE, where the key-name rule never looks. A start tag is a hit when one of its naming attributes ($CredentialXmlNameAttrs: key, name, id, property,
# variable, setting, param, parameter, field) has a value that is secret-named (Get-CredentialKeyClass, blanks removed first: 'DB Password'), or, with -Residual, holds an
# undecodable escape, AND either another attribute's value is not on the closed exemption list (deny by default: any other attribute, 'serializeAs="String"' included) or
# the element is not self-closing and its raw content up to its matching close tag is not exempt. Over-refusal is accepted ('<input type="password" name="pw">').
# A 'Password=' or 'Pwd=' inside any attribute value (a connection string) is the key/value rule's line form already.
# r1 adversary A6: an XML name is any run of name characters, not only ASCII ('<add key="password" value="x" caf&#233;="1" />' written with a literal accent, a namespace
# prefix '<e:add xmlns:e="urn:cfg" ...>' with one); the grammar only excludes what ends a name (blank, '<', '>', '/', '=', a quote). '<!' and '<?' are not start tags.
# r1 adversary A1: each attribute VALUE is decoded on its own (ConvertFrom-CredentialEscapes, so '&#119;' and '&#x77;' are read as an XML reader reads them) before its
# name test; the whole-document decoded copy can no longer hide the pair ('value="hunt&#34;er2"' decoded in place breaks the quoting). An undecodable escape left in a
# naming attribute's decoded value makes it secret-named (deny by default) in either pass.
# r1 adversary A2: every OTHER attribute is judged against the exemption list, the other naming attributes included ('<add key="password" name="hunter2" />').
$script:CredentialXmlStartTagRegex = [regex]::new('<(?![!?/])([^\s<>/="'']+)((?:\s+[^\s<>/="'']+\s*=\s*(?:"[^"]*"|''[^'']*''))+)\s*(/?)>')
$script:CredentialXmlAttrRegex = [regex]::new('([^\s<>/="'']+)\s*=\s*(?:"([^"]*)"|''([^'']*)'')')
$script:CredentialXmlNameAttrs = @('key', 'name', 'id', 'property', 'variable', 'setting', 'param', 'parameter', 'field')
# r9 (sol r8 B1 sibling): the attribute NAME is judged without backslashes and control characters, as the VALUE is: a JavaScript reader takes 'k\ey' as 'key' (the identity escape of a letter).
# r2 pass 4 A4: -NameOnly returns the first start tag whose naming attribute is secret-named (or holds an undecodable escape) WHATEVER the other values are; the Import
# credential-ROLE guard (Test-CredentialNamePresent) asks whether a name is present, not whether a value is.
function Get-CredentialXmlAttrPairHitIndex {
    param([string]$Text, [bool]$Residual = $false, [switch]$NameOnly)
    foreach ($tm in $script:CredentialXmlStartTagRegex.Matches($Text)) {
        $attrs = @(foreach ($am in $script:CredentialXmlAttrRegex.Matches($tm.Groups[2].Value)) {
                $vg = $(if ($am.Groups[2].Success) { $am.Groups[2] } else { $am.Groups[3] })
                [pscustomobject]@{ N = (($am.Groups[1].Value -replace '^.*:', '') -replace '[\\\p{Cc}]', '').ToLowerInvariant(); V = $vg.Value; At = $tm.Groups[2].Index + $vg.Index }
            })
        $namer = -1
        for ($j = 0; $j -lt $attrs.Count; $j++) {
            if ($script:CredentialXmlNameAttrs -notcontains $attrs[$j].N) { continue }
            # r3 pass 7 A2: the value is judged at EVERY decode level, not only the fixed point: 'auth&#92;u0068eader' is 'authheader'
            # (a secret name) to a reader that decodes once, and only the deeper 'authheader' is a plain word
            # (an escape still standing at a shallower level is decodable by definition: the undecodable residual is judged on the fixed point only)
            # r4 (sol r3 A1, defect class: a judge that drops the spelling AS WRITTEN once a decode exists): the RAW value is the first candidate ('authheader' is
            # a strong name as written, a plain word decoded); then every level as it is produced (r4 A3: none retained; past the bound the caller refuses typed)
            $v = $attrs[$j].V
            # r5 (sol r4 A2, defect class: an escape a reader decodes that the normaliser left as written): blanks AND control characters are removed first (a decoded
            # '\L' '\P' '\v' is a blank; a decoded '\a' '\e' '\b' is a control character a reader may drop), so 'pass\Lword' is 'password'
            if (Get-CredentialKeyClass ($v -replace '[\s\p{Cc}]', '')) { $namer = $j; break }
            $vnf = Get-CredentialNormalForm $v -OnStage { param($lvText, $lvMask) if (Get-CredentialKeyClass ($lvText -replace '[\s\p{Cc}]', '')) { 0 } else { -1 } }
            if ($vnf.Hit -ge 0 -or $script:CredentialResidualIntroRegex.IsMatch($vnf.Text)) { $namer = $j; break }
        }
        if ($namer -lt 0) { continue }
        if ($NameOnly) { return $tm.Index }
        for ($j = 0; $j -lt $attrs.Count; $j++) { if ($j -ne $namer -and -not (Test-CredentialValueExempt $attrs[$j].V -From ($attrs[$j].At - 1) -To ($attrs[$j].At + $attrs[$j].V.Length + 1))) { return $tm.Index } }
        if ($tm.Groups[3].Value -ne '/') {
            $start = $tm.Index + $tm.Length
            # r2 (pass 3 A2): depth-aware close, and XML content is never the '<words>' placeholder
            $ci = Get-CredentialXmlCloseIndex -Text $Text -Name $tm.Groups[1].Value -Start $start
            if ($ci -lt 0) { $ci = $Text.Length }
            if (-not (Test-CredentialValueExempt $Text.Substring($start, $ci - $start) -From ($start - 1) -To ($ci + 1) -Xml)) { return $tm.Index }
        }
    }
    return -1
}

# The index of the first credential in the text (a known token shape, the key/value rule, or a netrc record), -1 when there is none.
# DENY-BY-DEFAULT-1: -Residual (the decoded copy only) also treats a key holding an undecodable escape as secret-named; the XML attribute pair rule always runs.
function Get-CredentialHitIndex {
    param([string]$Text, [bool]$Residual = $false)
    $best = -1
    $m = $script:SecretShapeRegex.Match($Text)
    if ($m.Success) { $best = $m.Index }
    # r15: the XML element form (Get-CredentialXmlHitIndex) judges the element's RAW content; the comment, CDATA and markup strip of r14 (pass 12 A2) is gone
    $xml = Get-CredentialXmlHitIndex $Text
    foreach ($i in @((Get-CredentialKeyValueHitIndex -Text $Text -Residual $Residual), (Get-CredentialNetrcHitIndex $Text), $xml, (Get-CredentialTableHitIndex -Text $Text -Residual $Residual), (Get-CredentialXmlAttrPairHitIndex -Text $Text -Residual $Residual))) {
        if ($i -ge 0 -and ($best -lt 0 -or $i -lt $best)) { $best = $i }
    }
    return $best
}

# r23 (adversary pass 27 A1; pass 26 A3): the escapes a TOML, YAML or JSON reader decodes in a key or value: \uXXXX, \UXXXXXXXX (TOML), \xXX (YAML) and \/ (JSON).
# Only \uXXXX used to be decoded, so '"\U00000070assword" = "hunter2"' and '"\x70assword": hunter2' named no secret. A \U value that is not a Unicode scalar is left as written.
# r25 (adversary pass 29 A2): a YAML or TOML double-quoted scalar also takes a backslash at the end of a line as an escaped line break: the break and the leading blanks of the
# next line are dropped ('"pass\<newline>  word"' is 'password'). The text has one '\n' per separator by the time it gets here (Get-CredentialHitLine).
# MINI3-CUTOVER-CREDENTIAL-DETECTOR-DENY-BY-DEFAULT-1 S1 (doctrine bus 0fc7511 + d6d115b: fix the CLASS, not one more spelling): every escape form a reader of a file
# Export may ship decodes in a KEY is decoded on the COPY that the second pass judges: YAML/JSON/TOML '\xNN' '\uNNNN' '\UNNNNNNNN' '\/' and the escaped line break;
# XML/HTML character references '&#NNN;' and '&#xNN;' (an attribute value is decoded by every XML reader: '<add key="pass&#119;ord" .../>'); PowerShell '`u{NN}' and
# '`<char>' (an unknown backtick escape is the character itself: "pass`word" is 'password'; the special '`0 `a `b `e `f `n `r `t `v' are decoded on their own level, r5, and any other
# character after a backtick, punctuation, blank, tab and line break included, is that character, r6); a doubled quote inside a quoted string (r6); C / Python octal
# '\NNN' and Python '\N{LATIN SMALL LETTER W}' (also CAPITAL, DIGIT ZERO..NINE, LOW LINE, HYPHEN-MINUS, FULL STOP, SOLIDUS); URL '%NN'. The octal and '%NN' forms are
# decoded only to a name character ([A-Za-z0-9_.-/\]), so a path or a query value is not rewritten into line breaks. The decode repeats until nothing changes, so a
# nested spelling ('&#92;x77' is '\x77' is 'w') is decoded too. What is still an escape after that cannot be decoded and is judged deny by default
# ($script:CredentialResidualKeyRegex). Over-decoding is safe: the copy only adds hits, the raw text was judged first.
$script:CredentialPyNames = @{ 'LOW LINE' = '_'; 'HYPHEN-MINUS' = '-'; 'FULL STOP' = '.'; 'SOLIDUS' = '/' }
$credDigitNames = @('ZERO', 'ONE', 'TWO', 'THREE', 'FOUR', 'FIVE', 'SIX', 'SEVEN', 'EIGHT', 'NINE')
for ($credDigit = 0; $credDigit -lt 10; $credDigit++) { $script:CredentialPyNames['DIGIT ' + $credDigitNames[$credDigit]] = [string]$credDigit }
# r4 (adversary pass 10 A1-A2, defect class: an escape a reader decodes that the normaliser left as written): JSON, YAML, TOML and C also decode the escaped backslash
# '\\' (so '"pass\\U0011FFFFord"' is the key 'pass\U0011FFFFord', whose undecodable escape is deny by default) and the one-letter escapes '\n' '\t' '\r' '\b' '\f' '\"'
# ('<add key=''pass\nword'' .../>' inside a JSON string is the naming value 'pass<LF>word', 'password' once its blanks are removed). Each is decoded on its own level.
# r9 (sol r8 B1, defect class: an escape a reader decodes that the normaliser left as written): JavaScript, Python and C read a backslash before any character they have no escape
# for as that character ("<add key\='p a s s w o r d' value='hunter2' />" is an intact pair to Node), so the identity escape of any punctuation character ('\=' '\>' '\:' ...) is decoded
# (group idp; a letter or digit after a backslash stays as written: the name rules already treat '\' as a name separator). Over-decoding is safe: the copy only adds hits.
# r5 (sol r4 A2, defect class: an escape a reader decodes that the normaliser left as written): the rest of the YAML double-quoted escape table is decoded on its own level
# too: '\v' (VT), '\a' (BEL), '\e' (ESC), '\L' (U+2028) and '\P' (U+2029), '\_' (U+00A0), '\ ' (a blank) and '\<TAB>'. '\0' and '\N' stay undecoded, which the residual rule refuses.
$script:CredentialEscapeRegex = [regex]::new('\\(?:u(?<u4>[0-9a-fA-F]{4})|U(?<u8>[0-9a-fA-F]{8})|x(?<x>[0-9a-fA-F]{2})|(?<sl>/)|(?<nl>\n[ \t]*)|(?<bs>\\)|(?<one>[ntrbf"''?vaeLP_ \t])|(?<oct>[0-7]{3})|N\{(?<nm>[A-Za-z0-9 \-]+)\}|(?<idp>[^\w\s]))|&#(?<dec>[0-9]{1,8});|&#[xX](?<hex>[0-9a-fA-F]{1,8});|`u\{(?<psu>[0-9a-fA-F]{1,8})\}|`(?<psq>["''`$])|`(?<psl>[\s\S])|%(?<pct>[0-9A-Fa-f]{2})|&(?<ent>amp|lt|gt|quot|apos);')
$script:CredentialEntities = @{ 'amp' = '&'; 'lt' = '<'; 'gt' = '>'; 'quot' = '"'; 'apos' = "'" }
# r5 (adversary pass 12 A1, defect class: an escape a reader decodes that the normaliser left as written): the special PowerShell backtick escapes were kept as written
# ('"pass`nword"' is 'pass<LF>word' to PowerShell); each is decoded on its own level now, and a backtick-escaped quote, '$' or backtick is that character ('`"password`"' frames an XML pair).
# (ordinal: '`N' is the letter N, only '`n' is a line break)
# r6 (sol r5 A1 + opus r5 B1, same class): PowerShell reads a backtick before ANY other character as that character, not only before a letter, a digit, '_', '.' or '-'. The class
# was a list of the characters seen so far; it is now every character ('"pass`/word"' is the key 'pass/word', "pass` word" is 'pass word', a backtick before the '>' of a start tag is '>').
# A backtick at the very end of the text has nothing to decode and is left. (Over-decoding is safe: the raw text is judged first, and the copy only adds hits.)
# r6 (sol r5 A2 + opus r5 hardening, same class): a DOUBLED quote inside a quoted string is one quote to a PowerShell (and a YAML single-quoted, and a CSV) reader. Two rules, both
# on the decoded copy, each shortening the text: (1) a quoted RUN ('...' or "...", the doubled form of its own quote kept inside it) that holds a doubled quote has the pair
# collapsed; (2) a doubled quote with a name character right before or after it (the run rule's alignment can break on an apostrophe in prose) is collapsed too. A lone empty
# literal ('', "" between separators) is neither: '$p = ''x''' decodes, "password: ''" and 'value=""/>' stay the empty literals that the exemption list names.
$script:CredentialQuoteRunRegex = [regex]::new('''(?>[^'']+|'''')*''|"(?>[^"]+|"")*"', [System.Text.RegularExpressions.RegexOptions]::None, [TimeSpan]::FromSeconds(20))
$script:CredentialQuoteNearNameRegex = [regex]::new('(?<=[\w.\-/\\$])(?:''''|"")|(?:''''|"")(?=[\w.\-\\$])', [System.Text.RegularExpressions.RegexOptions]::None, [TimeSpan]::FromSeconds(20))
$script:CredentialQuoteRunEval = {
    param($m)
    $v = $m.Value
    if ($v.Length -lt 4) { return $v }
    $q = [string]$v[0]; $pair = $q + $q
    $inner = $v.Substring(1, $v.Length - 2)
    if (-not $inner.Contains($pair)) { return $v }
    return $q + $inner.Replace($pair, $q) + $q
}
$script:CredentialQuoteNearNameEval = { param($m) $m.Value.Substring(0, 1) }
# r6 (adversary pass 14 A1-A2): the characters an escape starts with (the gate of the residual view), and the two halves of the escape decoder (outer reader: backslash and backtick forms;
# inner reader: XML character references, XML entities, URL '%NN'), used to judge each half alone on a level that holds both (Get-CredentialNormalForm)
$script:CredentialEscapeStarts = [char[]]@([char]92, [char]38, [char]37, [char]96)
# r8 (adversary pass 16 A1, defect class: an alternative reading judged ONE step and then discarded, the readers split too coarsely): a text can be read by up to THREE nested readers, and
# each one decodes only its own escapes: family 0 the backslash forms (JSON, Python, C: \uXXXX \xXX \" \/ octal \N{..}), family 1 the PowerShell backtick forms (`" `$ `` `n `u{N}), family 2 the
# markup forms (&#N; &#xN; &name; %XX). '$x = "<add key=`"password`" value=`"hunt"er2`" />"' is a PowerShell string that holds an intact XML pair after the PowerShell reader alone; decoding the
# backslash form on the same level turns " into a quote inside the value and ends the pair. Each family's own partial decode is an alternative (Get-CredentialDecodeChildren).
$script:CredentialEscapeFamilyOf = { param($m) $g = $m.Groups; if ($g['ent'].Success -or $g['dec'].Success -or $g['hex'].Success -or $g['pct'].Success) { return 2 }; if ($g['psu'].Success -or $g['psq'].Success -or $g['psl'].Success) { return 1 }; return 0 }
$script:CredentialEscapeFamilyEvals = @(
    { param($m) if ((& $script:CredentialEscapeFamilyOf $m) -eq 0) { return (& $script:CredentialEscapeEval $m) }; return $m.Value },
    { param($m) if ((& $script:CredentialEscapeFamilyOf $m) -eq 1) { return (& $script:CredentialEscapeEval $m) }; return $m.Value },
    { param($m) if ((& $script:CredentialEscapeFamilyOf $m) -eq 2) { return (& $script:CredentialEscapeEval $m) }; return $m.Value }
)
$script:CredentialPsControls = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
foreach ($credPs in @(@('0', [string][char]0), @('a', [string][char]7), @('b', [string][char]8), @('e', [string][char]27), @('f', [string][char]12), @('n', "`n"), @('r', "`r"), @('t', "`t"), @('v', [string][char]11))) { $script:CredentialPsControls[$credPs[0]] = $credPs[1] }
$script:CredentialOneLetterEscapes = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
foreach ($credOne in @(@('n', "`n"), @('t', "`t"), @('r', "`r"), @('b', [string][char]8), @('f', [string][char]12), @('"', '"'), @("'", "'"), @('?', '?'),
        @('v', [string][char]11), @('a', [string][char]7), @('e', [string][char]27), @('L', [string][char]0x2028), @('P', [string][char]0x2029), @('_', [string][char]0xA0), @(' ', ' '), @("`t", "`t"))) { $script:CredentialOneLetterEscapes[$credOne[0]] = $credOne[1] }
# r2: true when the normaliser has anything to do in the text: an escape it decodes changes the text, or an undecodable one is left (deny by default). It is derived from the
# normaliser itself, so no escape form can be missing from a separate trigger list (pass 3 A3: '&w;' had no trigger and the residual rule never ran).
function Test-CredentialEscapesPresent([string]$Text) { return ($script:CredentialResidualIntroRegex.IsMatch("$Text") -or ((ConvertFrom-CredentialEscapes $Text) -cne "$Text")) }
function ConvertFrom-CredentialEscapes([string]$Text) { return (Get-CredentialNormalForm $Text).Text }
$script:CredentialEscapeEval = {
        param($m)
        $g = $m.Groups
        if ($g['ent'].Success) { return $script:CredentialEntities[$g['ent'].Value] }
        if ($g['nl'].Success) { return '' }
        if ($g['sl'].Success) { return '/' }
        if ($g['bs'].Success) { return '\' }   # r4 pass 10 A1
        if ($g['one'].Success) { return $script:CredentialOneLetterEscapes[$g['one'].Value] }   # r4 pass 10 A2
        if ($g['idp'].Success) { return $g['idp'].Value }   # r9 sol r8 B1: an identity escape, '\' before any other punctuation character is that character
        if ($g['x'].Success) { return [string][char][Convert]::ToInt32($g['x'].Value, 16) }
        if ($g['psq'].Success) { return $g['psq'].Value }   # r5 adversary pass 12 A1: a backtick-escaped quote, '$' or backtick is that character
        if ($g['psl'].Success) { if ($script:CredentialPsControls.ContainsKey($g['psl'].Value)) { return $script:CredentialPsControls[$g['psl'].Value] }; return $g['psl'].Value }
        if ($g['nm'].Success) {
            $nm = $g['nm'].Value.ToUpperInvariant()
            $lm = [regex]::Match($nm, '^LATIN (SMALL|CAPITAL) LETTER ([A-Z])$')
            if ($lm.Success) { if ($lm.Groups[1].Value -eq 'SMALL') { return $lm.Groups[2].Value.ToLowerInvariant() }; return $lm.Groups[2].Value }
            if ($script:CredentialPyNames.ContainsKey($nm)) { return $script:CredentialPyNames[$nm] }
            return $m.Value
        }
        if ($g['oct'].Success -or $g['pct'].Success) {
            $c = $(if ($g['oct'].Success) { [Convert]::ToInt32($g['oct'].Value, 8) } else { [Convert]::ToInt32($g['pct'].Value, 16) })
            $ch = [string][char]$c
            # KEY-NONASCII-NAME-1: deliberately ASCII. A '%NN' or octal form is one BYTE (a UTF-8 'e-acute' is '%C3%A9'), so a non-ASCII result is left as written and the
            # residual rule refuses the key (deny by default), which is wider than decoding it to a Latin-1 letter.
            if ($ch -cmatch '^[A-Za-z0-9_.\-/\\]$') { return $ch }   # r1 adversary A3: '/' and '\' separate a name's parts ('api%2Fkey' is 'api/key')
            return $m.Value
        }
        $codePoint = $(if ($g['u4'].Success) { [Convert]::ToInt64($g['u4'].Value, 16) } elseif ($g['u8'].Success) { [Convert]::ToInt64($g['u8'].Value, 16) } elseif ($g['dec'].Success) { [Convert]::ToInt64($g['dec'].Value, 10) } elseif ($g['hex'].Success) { [Convert]::ToInt64($g['hex'].Value, 16) } else { [Convert]::ToInt64($g['psu'].Value, 16) })
        if ($g['u4'].Success) { return [string][char][int]$codePoint }   # r23: a lone \uD800 stays one UTF-16 unit, as before
        if ($codePoint -gt 0x10FFFF -or ($codePoint -ge 0xD800 -and $codePoint -le 0xDFFF)) { return $m.Value }
        return [char]::ConvertFromUtf32([int]$codePoint)
    }

# r2 DEFECT CLASS (r1 found 16 decoder gaps one at a time): the detector decoded escaped and entity forms by a LIST OF SPECIAL CASES (key names only, after a listed
# predecessor character, behind a separate trigger list). Get-CredentialNormalForm is the ONE normalisation step every check reads: the WHOLE text, every escape form
# ($script:CredentialEscapeRegex: \uXXXX \UXXXXXXXX \xXX \/ the escaped line break, octal, \N{NAME}, &#N; &#xN;, the five predefined &name; entities, `u{N}, `letter, %XX)
# decoded to a FIXED POINT (nesting included: '&amp;#119;' is '&#119;' is 'w'), line separators made one '\n' at every step. It also returns a MASK ('1' for each
# character a decode produced, '0' for each one copied as written), so the exemption list can never be met by a decoded value (Test-CredentialValueExempt -From -To):
# a value is decoded for the key and token rules, and judged as written for the exemption. What the step cannot decode stays as written and is deny by default
# ($script:CredentialResidualKeyRegex, $script:CredentialResidualIntroRegex). Each replacement is no longer than what it replaces and the loop stops when nothing changes.
function Invoke-CredentialMaskedReplace {
    param([string]$S, [string]$Mask, [regex]$Regex, [scriptblock]$Eval)
    $sb = [System.Text.StringBuilder]::new(); $mb = [System.Text.StringBuilder]::new(); $last = 0; $changed = $false; $pendingMark = $false; $pendingAt = 0
    foreach ($m in $Regex.Matches($S)) {
        $r = [string](& $Eval $m)
        if ($r -ceq $m.Value) { continue }
        [void]$sb.Append($S, $last, $m.Index - $last); [void]$mb.Append($Mask, $last, $m.Index - $last)
        if ($pendingMark -and $mb.Length -gt $pendingAt) { $mb[$pendingAt] = '1' }
        $pendingMark = $false
        [void]$sb.Append($r); [void]$mb.Append('1', $r.Length)
        # r2 pass 5 A1 (defect class: a decode that DELETES leaves no mark): an empty replacement (the escaped line break) marks the characters on both sides of where it
        # stood, so '"password": \<newline>  null' (a decoded backslash that joins the next line) never reads as an exempt 'null'.
        if ($r.Length -eq 0) { if ($mb.Length -gt 0) { $mb[$mb.Length - 1] = '1' }; $pendingMark = $true; $pendingAt = $mb.Length }
        $last = $m.Index + $m.Length; $changed = $true
    }
    if (-not $changed) { return $null }
    [void]$sb.Append($S, $last, $S.Length - $last); [void]$mb.Append($Mask, $last, $S.Length - $last)
    if ($pendingMark -and $mb.Length -gt $pendingAt) { $mb[$pendingAt] = '1' }
    return [pscustomobject]@{ Text = $sb.ToString(); Mask = $mb.ToString() }
}
$script:CredentialLineBreakEval = { param($m) "`n" }
# r2 pass 6 A1 (defect class: over-decoding can REMOVE a hit): a reader decodes ONCE ('password\u0020suffix' is the key 'password suffix'); the fixed
# point decodes on to 'password suffix', which no candidate matches. Every decode LEVEL is therefore kept (.Stages, one per pass of the loop, each with its mask) and the
# decoded pass judges each one: the first level a reader may stop at, every deeper level a nested reader may reach.
# r4 (sol r3 A3, defect class: unbounded input; nested entities decode one layer per pass, so '&' + 'amp;' x 1e6 (4 MB, below the scan cap) needed a million passes and
# kept every level's full text and mask: terabytes before a verdict). Two hard bounds, both REFUSING typed (CREDENTIAL_DECODE_LIMIT, deny by default), never truncating:
#   - at most $script:CredentialMaxDecodeStages decode levels; a text that still changes after them is refused (a reader may decode it further than this judge did);
#   - no level is RETAINED: each one is handed to the judge (-OnStage) as it is produced and dropped, so memory is the current text and mask only (two copies of the input).
# A regex match timeout (RegexMatchTimeoutException) in a credential rule is the same typed refusal (Test-CredentialDecodeLimitError).
$script:CredentialMaxDecodeStages = 16
$script:CredentialDecodeLimitTag = 'CREDENTIAL_DECODE_LIMIT'
function New-CredentialDecodeLimitError([string]$Why) { return [System.InvalidOperationException]::new("$($script:CredentialDecodeLimitTag) $Why (refused, deny by default)") }
function Test-CredentialDecodeLimitError($ErrorRecord) {
    $e = $(if ($ErrorRecord -is [System.Management.Automation.ErrorRecord]) { $ErrorRecord.Exception } else { $ErrorRecord })
    while ($e) {
        if ($e -is [System.Text.RegularExpressions.RegexMatchTimeoutException] -or "$($e.Message)".StartsWith($script:CredentialDecodeLimitTag)) { return $true }
        $e = $e.InnerException
    }
    return $false
}
# -OnStage { param($LevelText, $LevelMask) <index or -1> }: called on every decode level, shallowest first; the first level it returns an index >= 0 for stops the loop
# (.Hit is that index, .Text and .Mask that level). Without a hit, .Text and .Mask are the fixed point and .Levels the number of levels (0 when nothing decodes).
# r6 (adversary pass 13 A2, defect class: a residual escape whose framing a decode destroys on the SAME level that exposes or keeps it; '{"ab\\U0011FFFF cd":"x"}' decodes
# '\\' and ' ' together, so the level text holds the key 'ab\U0011FFFF cd' whose blank ends the residual key rule's name run, and the raw text was never judged for residuals):
# the RESIDUAL VIEW of a text: the escapes whose decoded value is '\', '&', '%' or a backtick (the only characters an escape INTRODUCER can start with: '\\' '&amp;' '&#92;' '%5C',
# a decoded '\' that exposes '\U0011FFFF') are decoded, to a fixed point (nested forms included); every OTHER escape that would decode, and every doubled quote that would collapse, is
# replaced by the same number of 'z' characters, a plain name character no decode can turn into a framing character. So a residual escape that a decode exposes is visible, and no
# decode that happens on the same level can destroy its framing (a blank, a quote, a colon, a bracket). An escape that cannot be decoded is kept as written. The view is not the
# same length as the text (the exposing decodes shorten it): it is judged without the decoded-character mask, and a hit index counts lines in the VIEW.
# Get-CredentialNormalForm hands the view of EACH level's text, the raw text included, to -OnView BEFORE that level is decoded.
# The extra judging (the residual view and the outer / inner partial decodes) rescans the text; a nested text (4 MB of '&amp;amp;...') would rescan it on every level. The characters they may
# scan in one walk are bounded ($script:CredentialViewBudget, set by Get-CredentialNormalForm): past it the walk is refused typed (CREDENTIAL_DECODE_LIMIT, deny by default), as past the level bound.
$script:CredentialViewBudgetChars = 80000000
function Use-CredentialViewBudget([long]$Chars) {
    $script:CredentialViewBudget -= $Chars
    if ($script:CredentialViewBudget -lt 0) { throw (New-CredentialDecodeLimitError 'the residual view and the partial decodes of this text need more work than the bound') }
}
function Get-CredentialResidualView([string]$Text) {
    $t = $Text
    for ($pass = 0; $pass -le $script:CredentialMaxDecodeStages; $pass++) {
        Use-CredentialViewBudget $t.Length
        $sb = [System.Text.StringBuilder]::new(); $last = 0; $changed = $false
        foreach ($m in $script:CredentialEscapeRegex.Matches($t)) {
            $r = [string](& $script:CredentialEscapeEval $m)
            if ($r -ceq $m.Value) { continue }
            [void]$sb.Append($t, $last, $m.Index - $last)
            if ($r.Length -eq 1 -and '\&%`'.Contains($r)) { [void]$sb.Append($r) } else { [void]$sb.Append('z', $m.Length) }
            $last = $m.Index + $m.Length; $changed = $true
        }
        if (-not $changed) { break }
        [void]$sb.Append($t, $last, $t.Length - $last)
        $t = $sb.ToString()
    }
    if ($t.Contains("''") -or $t.Contains('""')) {
        $t = $script:CredentialQuoteRunRegex.Replace($t, { param($m) $v = $m.Value; $q = [string]$v[0]; if ($v.Length -lt 4) { return $v }; return $q + $v.Substring(1, $v.Length - 2).Replace($q + $q, 'zz') + $q })
        $t = $script:CredentialQuoteNearNameRegex.Replace($t, 'zz')
    }
    return $t
}
# r7 (sol r6 A2 + adversary pass 15 A2, defect class: a shared mutable allowance that a nested call replenishes): Get-CredentialNormalForm is re-entered from the rules it hands
# each level to (a benign XML naming value is normalised again, Get-CredentialXmlAttrPairHitIndex), and every entry used to reset the allowance. The allowance and the branch-node
# count are now set by the OUTERMOST entry only ($script:CredentialNormalDepth), so a nested call spends the enclosing walk's allowance and can never raise it.
$script:CredentialNormalDepth = 0
$script:CredentialBranchNodes = 0
$script:CredentialMaxBranchNodes = 2000
# r7 (sol r6 A1 + adversary pass 15 A1, defect class: an alternative reading judged ONE step and then discarded): a text read by two nested readers can be decoded in more than one
# order (the outer reader first, the inner one first, both on one level). '{"payload":"{\"xml\":\"<add key=\\\"p a s s w o r d\\\" value=\\\"hunt&#34;er2\\\" />\"}"}' shows the
# XML pair only after TWO outer reads; the combined decode turns '&#34;' into a quote before the outer reader has finished, and the pair is lost. Every alternative (outer-only,
# inner-only) is now walked to ITS OWN fixed point, each level judged, branching again wherever both kinds of escape stand (Find-CredentialBranchHit). The orders are deduplicated by
# text and mask (a SHA-256 key, no text retained), bounded by the shared allowance and by $script:CredentialMaxBranchNodes; past either the text is REFUSED typed, as past the level bound.
function Get-CredentialTextKey([string]$S, [string]$Mask) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $b = [byte[]]::new(2 * $S.Length)
        [Buffer]::BlockCopy($S.ToCharArray(), 0, $b, 0, $b.Length)   # the UTF-16 units as they are (a lone surrogate is kept; an encoder would replace it)
        [void]$sha.TransformBlock($b, 0, $b.Length, $null, 0)
        $mb = [System.Text.Encoding]::ASCII.GetBytes($Mask)
        [void]$sha.TransformFinalBlock($mb, 0, $mb.Length)
        return [Convert]::ToBase64String($sha.Hash)
    } finally { $sha.Dispose() }
}
# The texts one decode step from ($S, $Mask) leads to, the LAST being the combined step the walk follows; empty when nothing changes. A doubled quote is collapsed on a level of its own
# (a single child). With -Alternatives and BOTH kinds of escape in the text, the outer-only and inner-only partial decodes come first (and charge the shared allowance).
function Get-CredentialDecodeChildren([string]$S, [string]$Mask, [bool]$Alternatives) {
    $q1 = $null; $q2 = $null
    if ($S.Contains("''") -or $S.Contains('""')) {
        $q1 = Invoke-CredentialMaskedReplace -S $S -Mask $Mask -Regex $script:CredentialQuoteRunRegex -Eval $script:CredentialQuoteRunEval
        if ($q1) { $S = $q1.Text; $Mask = $q1.Mask }
        $q2 = Invoke-CredentialMaskedReplace -S $S -Mask $Mask -Regex $script:CredentialQuoteNearNameRegex -Eval $script:CredentialQuoteNearNameEval
        if ($q2) { $S = $q2.Text; $Mask = $q2.Mask }
    }
    if ($q1 -or $q2) { return [pscustomobject]@{ Text = $S; Mask = $Mask } }
    $kids = [System.Collections.Generic.List[object]]::new()
    if ($Alternatives) {
        Use-CredentialViewBudget ($script:CredentialEscapeFamilyEvals.Count * $S.Length)
        $parts = [System.Collections.Generic.List[object]]::new()
        foreach ($famEval in $script:CredentialEscapeFamilyEvals) {
            $pf = Invoke-CredentialMaskedReplace -S $S -Mask $Mask -Regex $script:CredentialEscapeRegex -Eval $famEval
            if ($pf) { $parts.Add($pf) }
        }
        if ($parts.Count -gt 1) {
            foreach ($part in $parts) {
                $pb = Invoke-CredentialMaskedReplace -S $part.Text -Mask $part.Mask -Regex $script:CredentialLineBreakRegex -Eval $script:CredentialLineBreakEval
                $kids.Add($(if ($pb) { $pb } else { $part }))
            }
        }
    }
    $r = Invoke-CredentialMaskedReplace -S $S -Mask $Mask -Regex $script:CredentialEscapeRegex -Eval $script:CredentialEscapeEval
    if ($r) { $S = $r.Text; $Mask = $r.Mask }
    $b = Invoke-CredentialMaskedReplace -S $S -Mask $Mask -Regex $script:CredentialLineBreakRegex -Eval $script:CredentialLineBreakEval
    if ($b) { $S = $b.Text; $Mask = $b.Mask }
    if (-not $r -and -not $b) { return @() }
    $kids.Add([pscustomobject]@{ Text = $S; Mask = $Mask })
    return $kids.ToArray()
}
# r10 (adversary pass 18 A1, defect class: an alternative decode reading judged WITHOUT the residual-view check): the residual view of a text (Get-CredentialResidualView) is judged
# before that text is decoded, on the walk's own levels AND on every node of an alternative reading. A markup-only reading ('{"ab\\U0011FFFF\ncd"&#58;"x"}' with only '&#58;' decoded)
# exposes an undecodable escape that its NEXT decode pairs with a line break, so its view must be judged too. One helper, used by both: $null when the view holds no undecodable escape
# or no hit, else the hit (.Text is the VIEW, as the walk's own hit has always been).
function Find-CredentialViewHit([string]$S, [string]$Mask, [int]$Level, [scriptblock]$OnView) {
    if (-not $OnView -or $S.IndexOfAny($script:CredentialEscapeStarts) -lt 0) { return $null }
    $vw = Get-CredentialResidualView $S
    if (-not $script:CredentialResidualIntroRegex.IsMatch($vw)) { return $null }
    $got = @(& $OnView $vw $Mask)
    if ($got.Count -gt 0 -and [int]$got[-1] -ge 0) { return [pscustomobject]@{ Text = $vw; Mask = $Mask; Levels = $Level; Hit = [int]$got[-1] } }
    return $null
}
function Find-CredentialBranchHit([string]$S, [string]$Mask, [int]$Level, [scriptblock]$OnStage, $Seen, [scriptblock]$OnView = $null) {
    if (-not $Seen.Add((Get-CredentialTextKey $S $Mask))) { return $null }
    $script:CredentialBranchNodes++
    if ($script:CredentialBranchNodes -gt $script:CredentialMaxBranchNodes) { throw (New-CredentialDecodeLimitError "the text can be decoded in more than $($script:CredentialMaxBranchNodes) different orders") }
    Use-CredentialViewBudget (3 * $S.Length)
    $got = @(& $OnStage $S $Mask)
    if ($got.Count -gt 0 -and [int]$got[-1] -ge 0) { return [pscustomobject]@{ Text = $S; Mask = $Mask; Levels = $Level; Hit = [int]$got[-1] } }
    $viewHit = Find-CredentialViewHit $S $Mask $Level $OnView
    if ($viewHit) { return $viewHit }
    $kids = @(Get-CredentialDecodeChildren $S $Mask $true)
    if ($kids.Count -eq 0) { return $null }
    if ($Level + 1 -gt $script:CredentialMaxDecodeStages) { throw (New-CredentialDecodeLimitError "the text still decodes after $($script:CredentialMaxDecodeStages) levels") }
    foreach ($kid in $kids) {
        $found = Find-CredentialBranchHit $kid.Text $kid.Mask ($Level + 1) $OnStage $Seen $OnView
        if ($found) { return $found }
    }
    return $null
}
function Get-CredentialNormalForm([string]$Text, [scriptblock]$OnStage = $null, [scriptblock]$OnView = $null) {
    $outermost = ($script:CredentialNormalDepth -le 0)
    if ($outermost) { $script:CredentialViewBudget = $script:CredentialViewBudgetChars; $script:CredentialBranchNodes = 0 }
    $script:CredentialNormalDepth++
    try { return (Get-CredentialNormalFormWalk $Text $OnStage $OnView) } finally { $script:CredentialNormalDepth-- }
}
function Get-CredentialNormalFormWalk([string]$Text, [scriptblock]$OnStage = $null, [scriptblock]$OnView = $null) {
    $s = "$Text"; $mask = [string]::new([char]'0', $s.Length)
    $levels = 0; $hit = -1; $seen = $null
    while ($true) {
        # r6 (adversary pass 13 A2): the residual view of the text about to be decoded (see Get-CredentialResidualView); a hit ends the walk on the view (same length as the level text)
        # r6 (adversary pass 14 A1): the view is built whenever the text holds a character an escape starts with ('\', '&', '%', a backtick), NOT only when an introducer already stands in it:
        # '{"ab\\U0011FFFF\ncd":"x"}' has no introducer until its '\\' is decoded. It is judged only when the VIEW holds an undecodable escape.
        # r10 (adversary pass 18 A1): the same check on every node of an alternative reading (Find-CredentialViewHit, called by Find-CredentialBranchHit too)
        $viewHit = Find-CredentialViewHit $s $mask $levels $OnView
        if ($viewHit) { return $viewHit }
        # r6 (adversary pass 13 A1, defect class: decode order): a doubled quote belongs to the OUTER reader (PowerShell, YAML, CSV), so it is collapsed on a level of its own, BEFORE
        # the escapes and character references that the string holds are decoded and judged ('$x = ''<add key=''''k'''' value=''''hunt&#39;er2'''' />''' must reach the XML rule with
        # its quoting intact: collapsing it on the same level as '&#39;' leaves 'value=''hunt''er2''' and no start tag). Only when the text holds a doubled quote at all.
        # r6 (adversary pass 14 A2) / r7: the step is Get-CredentialDecodeChildren: the combined decode is the one the walk follows, and when BOTH kinds of escape stand on this level
        # (the outer reader's JSON / YAML / TOML / PowerShell forms, the inner reader's XML references and entities) every alternative order is walked as well.
        # r7 (sol r6 A1 + adversary pass 15 A1, defect class: an alternative reading judged ONE step and then discarded): each alternative is walked to its OWN fixed point, every level
        # judged (Find-CredentialBranchHit), because the outer reader may need several steps before the inner reader's reference is safe to decode.
        $kids = @(Get-CredentialDecodeChildren $s $mask ([bool]$OnStage))
        if ($kids.Count -eq 0) { break }
        $levels++
        if ($levels -gt $script:CredentialMaxDecodeStages) { throw (New-CredentialDecodeLimitError "the text still decodes after $($script:CredentialMaxDecodeStages) levels") }
        $next = $kids[$kids.Count - 1]
        if ($OnStage -and $kids.Count -gt 1) {
            if (-not $seen) { $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal) }
            [void]$seen.Add((Get-CredentialTextKey $next.Text $next.Mask))   # the combined step is judged below, by the walk itself
            for ($ki = 0; $ki -lt $kids.Count - 1; $ki++) {
                $found = Find-CredentialBranchHit $kids[$ki].Text $kids[$ki].Mask $levels $OnStage $seen $OnView
                if ($found) { return $found }
            }
        }
        $s = $next.Text; $mask = $next.Mask
        if ($OnStage) {
            $got = @(& $OnStage $s $mask)
            if ($got.Count -gt 0 -and [int]$got[-1] -ge 0) { $hit = [int]$got[-1]; break }
        }
    }
    return [pscustomobject]@{ Text = $s; Mask = $mask; Levels = $levels; Hit = $hit }
}

# True when the text carries a credential: a known token shape, or a secret-named key with a value (the Export scan's own patterns). The text is
# judged as written AND with its JSON \uXXXX escapes decoded (p5 A1: '{"api_key":"x"}' says api_key). The Export scan and the Import host-side
# test both call this one function.
function Test-CredentialText {
    param([string]$Text)
    return ((Get-CredentialHitLine $Text) -gt 0)
}

# r11 F-B1: the 1-based line of the first credential match in the text (judged as written, then with JSON \uXXXX escapes decoded), 0 when there is none.
# Test-CredentialText is exactly "this is greater than 0", so the Export report and every guard always agree. Never returns the matched text.
function Get-CredentialHitLine {
    param([string]$Text)
    if (-not $Text) { return 0 }
    $Text = $Text.Replace([string][char]0, '')   # r19 pass 22 A4: a NUL is never part of a credential file's text; a BOM-less UTF-16 file decodes with one between every letter
    if (-not $Text) { return 0 }
    # r15 pass 13 A1: every line separator is ONE '\n' before any rule runs ('\r\n', a lone '\r' as in '{"password":\r"hunter2"}', NEL U+0085, LS U+2028, PS U+2029).
    # The rules below (block form, indented lines, next value line, the hit line) all walk '\n'; a CR-only file used to look like one line and its block value was
    # never found. This rewrites separators only, never a value's characters, so the raw-value rule still judges the text as written.
    $Text = $script:CredentialLineBreakRegex.Replace($Text, "`n")
    $script:CredentialDecodeLimitHit = $false
    $hitMask = $null
    try {
        # r14: the one shape-agnostic rule (Get-CredentialHitIndex: known token shapes, the key/value rule in its line, block and flow forms, netrc records).
        $idx = Get-CredentialHitIndex $Text
        if ($idx -lt 0) {
            # r2: the decoded pass reads the ONE normal form (Get-CredentialNormalForm: the whole text decoded to a fixed point). It runs whenever the normal form differs from
            # the text or an undecodable escape is left in it, so no trigger list can skip it (pass 3 A3). Every rule reads the decoded text; the mask keeps a decoded value
            # off the exemption list (r1 pass 2 A1: '"password": \156ull'); a key still holding an undecodable escape is secret-named (-Residual, deny by default).
            # r2 pass 6 A1: every decode level, shallowest first. r4 (sol r3 A3): each level is judged as it is produced and then dropped (-OnStage), never kept.
            # r6 (adversary pass 13 A2): -OnView judges the residual view of every text BEFORE it is decoded (the same rules, with -Residual), so a decode that destroys a residual key's framing cannot hide it
            $nf = Get-CredentialNormalForm $Text -OnStage { param($lvText, $lvMask) $script:CredentialDecodedMask = $lvMask; try { Get-CredentialHitIndex -Text $lvText -Residual $true } finally { $script:CredentialDecodedMask = $null } } -OnView { param($vwText, $vwMask) $script:CredentialDecodedMask = $null; Get-CredentialHitIndex -Text $vwText -Residual $true }
            if ($nf.Hit -ge 0) { $idx = $nf.Hit; $Text = $nf.Text; $hitMask = $nf.Mask }
            elseif ($nf.Levels -eq 0 -and $script:CredentialResidualIntroRegex.IsMatch($Text)) {
                # a text with only undecodable escapes has no level: it is judged as its own normal form
                $script:CredentialDecodedMask = $nf.Mask
                try { $idx = Get-CredentialHitIndex -Text $nf.Text -Residual $true } finally { $script:CredentialDecodedMask = $null }
            }
        }
    } catch {
        # r4 (sol r3 A3): past the decode bound (or a rule's match timeout) the text is REFUSED, typed, on line 1: deny by default, never a partial verdict
        if (Test-CredentialDecodeLimitError $_) { $script:CredentialDecodeLimitHit = $true; return 1 }
        throw
    }
    if ($idx -lt 0) { return 0 }
    # the line of the KEY (a block-form value sits on a later line; the report names where the secret-named key stands)
    # r8 (adversary pass 17 A2, defect class: the reported line counted a line break that a DECODE produced): '{"note":"\n","password":"x"}' is ONE source line, and the decoded text holds
    # two. A line break counts only where the mask says it stands as written ('0'); one a decode produced ('1': '\n', 'U+2028', '&#10;') is not a source line. The mask maps the
    # decoded text one to one, so it is used when it has the same length (a hit in the residual view, which is shorter, falls back to counting every line break).
    $hm = $(if ($hitMask -and $hitMask.Length -eq $Text.Length) { $hitMask } else { $null })
    $lineNo = 1; $nl = $Text.IndexOf("`n")
    while ($nl -ge 0 -and $nl -lt $idx) { if (-not $hm -or $hm[$nl] -eq '0') { $lineNo++ }; $nl = $Text.IndexOf("`n", $nl + 1) }
    return $lineNo
}
$ExcludeFiles = @('*.log', '*.err', '*.bak*', '*.tmp', '*.lock', '*.pid', '*.sqlite*', '*.jsonl', '.credentials.json', '.claude.json',
    'auth.json', '*.pem', '*.pfx', '*.p12', '*.key', '*.ppk', 'id_rsa*', 'id_ed25519*', '*_id', '*_id.pub', '*.kdbx', '.env', '*.env',
    '*token*', '*secret*', '*credential*', '*.sbp-*', 'context-window-pct.tmp',
    '*.dll', '*.exe', '*.zip', '*.7z', '*.tar', '*.dng', '*.mp4', '*.mov')
$ExcludeDirs = @('.git', 'node_modules', '__pycache__', 'worktrees', 'ssh', 'openssh', '.ssh', 'sessions', 'archived_sessions',
    'identity', 'shell-snapshots', 'session-env', 'file-history', 'telemetry', 'usage', 'cache', 'logs', 'log', 'retired', 'diag',
    'archive', 'handoff-archive', 'quarantine', 'preservation')

# Secret scan of the staged bundle (adversary A2, A3). Every staged file up to the copy limit (-MaxScanBytes, equal to the robocopy /MAX
# above) is read and matched; a file that matches, that is larger than the limit, or that cannot be read is removed (fail closed: an
# unreadable file used to be scanned as empty text and then archived). A file that cannot be removed is reported as Uncleared, and the
# caller refuses to write the bundle.
# p5 A9: the verdict on ONE staged file, shared by the scan and by the post-archive re-check: '' = clean, else the reason it must not ship.
# r12 A4: the path of $Full below $Root. Both are normalised first (GetFullPath: '..' and '.' parts, doubled separators): Get-ChildItem returns normalised FullName values,
# so a Substring by the length of an un-normalised root (-StateRoot C:\x\..\x) cut the wrong number of characters and mapped a file to a different folder.
function Get-RelativeUnder {
    param([string]$Root, [string]$Full)
    $r = [IO.Path]::GetFullPath($Root).TrimEnd('\')
    $f = [IO.Path]::GetFullPath($Full)
    if (-not $f.StartsWith($r + '\', [StringComparison]::OrdinalIgnoreCase)) { throw "path $Full is not below $Root" }
    return $f.Substring($r.Length).TrimStart('\')
}

function Get-StagedFileVerdict {
    param([System.IO.FileInfo]$File, [long]$MaxScanBytes = 26214400)
    return (Get-StagedFileVerdictDetail -File $File -MaxScanBytes $MaxScanBytes).Why
}

# r11 F-B1: the same verdict plus the line of the first credential match (0 when the reason is not a credential match). Never carries the matched text.
function Get-StagedFileVerdictDetail {
    param([System.IO.FileInfo]$File, [long]$MaxScanBytes = 26214400)
    if ($File.Length -gt $MaxScanBytes) { return @{ Why = 'larger than the scan limit'; Line = 0 } }
    $t = $null
    # r19 pass 21 A5: the size is judged on the BYTES actually read (never the cached FileInfo.Length, never the decoded character count: 15 MB of a two-byte character is 30 MB).
    # The read stops one byte past the limit, so a file that grew or was swapped after the length check is still oversized and is never decoded.
    $ms = [IO.MemoryStream]::new()
    try {
        $rs = [IO.File]::OpenRead($File.FullName)
        try {
            $chunk = [byte[]]::new(65536)
            # r20 (sol r19 advisory): each read asks for no more than the bytes still allowed plus one, so at most limit+1 bytes are ever read (no 65536-byte chunk past a small limit)
            while ($ms.Length -le $MaxScanBytes -and (($got = $rs.Read($chunk, 0, [int][Math]::Min([long]$chunk.Length, $MaxScanBytes + 1 - $ms.Length))) -gt 0)) { $ms.Write($chunk, 0, $got) }
        } finally { $rs.Dispose() }
    } catch { return @{ Why = 'unreadable'; Line = 0 } }
    if ($ms.Length -gt $MaxScanBytes) { return @{ Why = 'larger than the scan limit'; Line = 0 } }
    try { $t = ConvertFrom-ImportBytes $ms.ToArray() } catch { return @{ Why = 'unreadable'; Line = 0 } }
    $line = Get-CredentialHitLine $t
    # r4 (sol r3 A3): the typed decode-limit refusal is named as such (it is still a credential-pattern refusal: the file is removed and listed)
    if ($line -gt 0 -and $script:CredentialDecodeLimitHit) { return @{ Why = "credential pattern ($($script:CredentialDecodeLimitTag): more than $($script:CredentialMaxDecodeStages) decode levels or a rule's match timeout, deny by default)"; Line = $line } }
    if ($line -gt 0) { return @{ Why = 'credential pattern'; Line = $line } }
    return @{ Why = ''; Line = 0 }
}

# Read-only: the relative paths of staged files that are NOT clean right now (the archive step runs this again after tar, because a file can change
# between the scan and the moment tar reads it; adversary pass 5, A9).
function Get-StagedCredentialHits {
    param([string]$Stage, [long]$MaxScanBytes = 26214400)
    $hits = [System.Collections.Generic.List[string]]::new()
    foreach ($f in @(Get-ChildItem -LiteralPath $Stage -Recurse -File -Force)) {
        $why = Get-StagedFileVerdict -File $f -MaxScanBytes $MaxScanBytes
        if ($why) { $hits.Add("$(Get-RelativeUnder $Stage $f.FullName) ($why)") }
    }
    return $hits.ToArray()
}

# r10 A3: the verdict on what the ARCHIVE holds (read from the zip itself, nothing extracted to disk). The stage can change between the scan, the moment
# tar reads a file and a re-scan of the stage, so only the archive's own entries say what would be offered. Unreadable or oversized counts as a hit.
function Get-ArchiveCredentialHits {
    param([string]$Zip, [long]$MaxScanBytes = 26214400)
    $hits = [System.Collections.Generic.List[string]]::new()
    $arc = $null
    try {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $arc = [System.IO.Compression.ZipFile]::OpenRead($Zip)
        foreach ($e in $arc.Entries) {
            if ($e.FullName.EndsWith('/') -or $e.FullName.EndsWith('\')) { continue }
            if ($e.Length -gt $MaxScanBytes) { $hits.Add("$($e.FullName) (larger than the scan limit)"); continue }
            $t = $null
            try {
                $sr = [IO.StreamReader]::new($e.Open(), [Text.Encoding]::UTF8, $true)
                try { $t = $sr.ReadToEnd() } finally { $sr.Dispose() }
            } catch { $hits.Add("$($e.FullName) (unreadable)"); continue }
            if ($t -and (Test-CredentialText $t)) { $hits.Add("$($e.FullName) (credential pattern in the archive)") }
        }
    } catch { $hits.Add("$Zip (archive unreadable: $($_.Exception.Message))") }
    finally { if ($arc) { $arc.Dispose() } }
    return $hits.ToArray()
}

# IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1 r7 (sol r6 blocker): the name of a staging folder (the bundle expansion, the import snapshot) that NO earlier attempt of this run has touched. The stamp
# is shared by every phase of one run, so a second phase (or a retry after a failure) used to reuse the first attempt's folder, and tar / robocopy /E ADD to a folder: a file a failed attempt had
# left there (a partly written CLAUDE.md) stayed and was copied over the host. The name carries a random suffix (adversary pass 1 A3: a "pick the next free name" scheme is a check followed by a
# create, and a folder can appear or come back between the two), so no earlier attempt, and no other process, has a folder of that name; the folder is never deleted to make room (the removal can
# itself be denied). The folder is still created only if it does not exist (the callers throw otherwise).
function Get-FreshImportStagingPath {
    param([string]$Base)
    return ("{0}-{1}" -f $Base, [guid]::NewGuid().ToString('N').Substring(0, 12))
}

# r7 (adversary pass 2 A1): a folder created ATOMICALLY: the call fails when the name already exists. [IO.Directory]::CreateDirectory succeeds on an existing folder, so 'it did not exist a moment
# ago, then create it' is a window in which another process can publish files under the name and have them read as this attempt's. CreateDirectoryW reports ERROR_ALREADY_EXISTS (183) instead.
function New-ExclusiveDirectory {
    param([string]$Path)
    if (-not ('MlvImport.NativeDir' -as [type])) {
        Add-Type -Namespace MlvImport -Name NativeDir -MemberDefinition '[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)] public static extern bool CreateDirectoryW(string lpPathName, System.IntPtr lpSecurityAttributes);'
    }
    $full = [IO.Path]::GetFullPath($Path)
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($full))
    if (-not [MlvImport.NativeDir]::CreateDirectoryW($full, [IntPtr]::Zero)) {
        $err = [System.Runtime.InteropServices.Marshal]::GetLastWin32Error()
        throw "the folder $full could not be created exclusively (Win32 error $err$(if ($err -eq 183) { ': it already exists and may hold files of an earlier attempt or of another process' }))"
    }
}

# p5 A9: a private copy of a bundle FOLDER. Import scans and then copies; between the two a writer could swap the file, so both work from this
# snapshot, which only this run can write to. Returns the snapshot path.
function New-ImportSnapshot {
    param([string]$From, [string]$To)
    # r7 (adversary pass 1 A4): a bundle folder that is gone is a failed snapshot. The robocopy wrapper only warns about a missing source and returns, which used to end this step as 'done'.
    if (-not (Test-Path -LiteralPath $From -PathType Container)) { throw "the bundle folder $From does not exist, so no snapshot of it can be made" }
    # r7: the snapshot is built in a folder this call creates itself (exclusively): one that already exists holds files of an earlier attempt or of another process, which /E would keep
    New-ExclusiveDirectory $To
    $script:ImportSnapshotOwned = $To   # r7 (adversary pass 1 A2): from here this call owns the folder; only an owned folder is removed when the snapshot fails
    Invoke-Robocopy $From $To @() @('/E', '/COPY:DAT')
    return $To
}

function Invoke-StagedSecretScan {
    param([string]$Stage, [long]$MaxScanBytes = 26214400)
    $removed = [System.Collections.Generic.List[string]]::new()
    $uncleared = [System.Collections.Generic.List[string]]::new()
    # r11 F-B1: one typed line per file the scan took out of the stage. A credential match is EXPORT_CREDENTIAL_HIT <relative path>:<line> (the line of the
    # first match, never the matched text); a file that was too large or unreadable is EXPORT_SCAN_DROPPED <relative path> (<why>).
    $typed = [System.Collections.Generic.List[string]]::new()
    # -Force: robocopy copies Hidden and System files, and Get-ChildItem hides them by default (adversary pass 2, A3).
    foreach ($f in @(Get-ChildItem -LiteralPath $Stage -Recurse -File -Force)) {
        $rel = Get-RelativeUnder $Stage $f.FullName
        $v = Get-StagedFileVerdictDetail -File $f -MaxScanBytes $MaxScanBytes
        $why = $v.Why
        if (-not $why) { continue }
        try {
            Remove-Item -LiteralPath $f.FullName -Force -ErrorAction Stop
            $removed.Add("$rel ($why)")
            $typed.Add($(if ($v.Line -gt 0) { "EXPORT_CREDENTIAL_HIT ${rel}:$($v.Line)" } else { "EXPORT_SCAN_DROPPED $rel ($why)" }))
        }
        catch { $uncleared.Add("$rel ($why; could not be removed)") }
    }
    return @{ Removed = $removed.ToArray(); Uncleared = $uncleared.ToArray(); Typed = $typed.ToArray() }
}

# Scan + report, returning $true only when every staged file is clean or was removed. Fail closed (adversary pass 2, A4): any throw, an uncleared file,
# or a report that cannot be written reads as NOT clean, so the caller never goes on to zip a stage that still holds a credential.
function Test-StagedBundleClean {
    param([string]$Stage)
    try {
        $res = Invoke-StagedSecretScan -Stage $Stage
        $clean = ($res.Uncleared.Count -eq 0)
        # r11 F-B1: SECRET-SCAN.txt carries the same typed lines the run prints (path and line, never the matched value).
        $lacks = $(if ($res.Typed.Count) { ' (this bundle LACKS them and Export ends non-zero)' } else { '' })
        try { Write-AsciiFile (Join-Path $Stage 'SECRET-SCAN.txt') ("removed $($res.Removed.Count) file(s) that matched a credential pattern or could not be scanned${lacks}:`r`n" + ($res.Typed -join "`r`n") + "`r`n") }
        # r3 A3: a bundle whose scan report cannot be written is NOT clean, even when every file scanned clean: the report is what the owner reviews before transfer.
        catch { $clean = $false; Write-Log "could not write SECRET-SCAN.txt (the bundle is NOT clean and will not be archived): $($_.Exception.Message)" 'ERROR' }
        Write-Log "secret scan removed $($res.Removed.Count) file(s) (see SECRET-SCAN.txt; review before transfer)" $(if ($res.Removed.Count) { 'WARN' } else { 'OK' })
        # r11 F-B1: a file the scan took out of the stage is a file the bundle lacks, so the run fails (exit 1) with one typed line per file. The bundle itself
        # is still written WITHOUT those files; nothing narrows the detector to make a match go away.
        foreach ($t in $res.Typed) { Write-Log $t 'ERROR'; $script:Failures.Add($t) }
        if (-not $clean) { Write-Log "secret scan could not clear $($res.Uncleared.Count) file(s): $($res.Uncleared -join '; ')" 'ERROR' }
        return $clean
    } catch {
        Write-Log "secret scan failed: $($_.Exception.Message)" 'ERROR'
        return $false
    }
}

# r15 (pass 12 A6): delete a file and PROVE it is gone. Remove-Item runs with -ErrorAction Stop. When the delete is refused (another process holds the file open),
# the file is renamed aside to '<name>.undeleted-<id>' so it no longer stands at its usable name (the transfer name of a bundle, the name of a backup), and the
# result says where it is. It is never reported as deleted unless Test-Path is false afterwards. Returns @{ Deleted; Path (where it is now, '' when deleted); Why }.
function Remove-FileVerified {
    param([string]$Path)
    $why = ''
    try { Remove-Item -LiteralPath $Path -Force -ErrorAction Stop } catch { $why = $_.Exception.Message }
    if (-not (Test-Path -LiteralPath $Path)) { return @{ Deleted = $true; Path = ''; Why = '' } }
    if (-not $why) { $why = 'the file is still present after Remove-Item' }
    $aside = $Path + '.undeleted-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
    try {
        [IO.File]::Move($Path, $aside)
        if (-not (Test-Path -LiteralPath $Path) -and (Test-Path -LiteralPath $aside)) { return @{ Deleted = $false; Path = $aside; Why = "$why (renamed aside)" } }
    } catch { $why = "$why; the rename aside failed too: $($_.Exception.Message)" }
    return @{ Deleted = $false; Path = $Path; Why = $why }
}

# r16 (adversary pass 15 A4): a file this run CREATES and may have to take back is opened through a handle that also holds DELETE access (New-OwnedFileStream), and a
# failed write removes it THROUGH THAT HANDLE (Remove-OwnedFileByHandle: SetFileInformationByHandle FileDispositionInfo, deleted when the handle closes). The old
# cleanup released the handle and then deleted by PATHNAME, so a file another process saved at that path in the gap (an owner's credential-bearing save) was deleted
# instead and reported Deleted=true. The handle is never released before the delete is marked, and the share mode is None, so the deleted file is always ours.
function New-OwnedFileStream {
    param([string]$Path, [IO.FileMode]$Mode)
    $rights = [Security.AccessControl.FileSystemRights]::Write -bor [Security.AccessControl.FileSystemRights]::Delete -bor [Security.AccessControl.FileSystemRights]::Synchronize
    return [System.IO.FileSystemAclExtensions]::Create([IO.FileInfo]::new($Path), $Mode, $rights, [IO.FileShare]::None, 4096, [IO.FileOptions]::None, $null)
}

# Marks the file behind $Stream for deletion and closes the handle. Returns '' when the delete is marked (the OS removes the file as the handle closes; no other handle
# can exist under share mode None), else the reason it could not be marked (the file then stays, and the caller fails typed with its path).
function Remove-OwnedFileByHandle {
    param([IO.FileStream]$Stream)
    $why = ''
    try {
        if (-not ('MlvOwnedFileDisposition' -as [type])) {
            Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class MlvOwnedFileDisposition {
    [StructLayout(LayoutKind.Sequential)]
    private struct FILE_DISPOSITION_INFO { [MarshalAs(UnmanagedType.U1)] public bool DeleteFile; }
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetFileInformationByHandle(SafeFileHandle hFile, int fileInformationClass, ref FILE_DISPOSITION_INFO info, int bufferSize);
    public static void MarkForDelete(SafeFileHandle handle) {
        FILE_DISPOSITION_INFO info = new FILE_DISPOSITION_INFO();
        info.DeleteFile = true;
        if (!SetFileInformationByHandle(handle, 4, ref info, Marshal.SizeOf(typeof(FILE_DISPOSITION_INFO)))) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
    }
}
'@
        }
        [MlvOwnedFileDisposition]::MarkForDelete($Stream.SafeFileHandle)
    } catch { $why = $_.Exception.Message }
    finally { $Stream.Dispose() }
    return $why
}

# r15 (pass 12 A6): an archive that fails the post-archive secret scan is deleted, and the delete is proven (Remove-FileVerified). Always throws: the plain
# message when the archive is gone, or the typed EXPORT_CREDENTIAL_ZIP_NOT_DELETED <path> (recorded in the run's failures too) when it still exists anywhere.
function Remove-RejectedArchive {
    param([string]$Zip, [string[]]$Late)
    $r = Remove-FileVerified $Zip
    if ($r.Deleted) { throw "the archive (or a staged file it was made from) fails the secret scan, so the archive was deleted: $($Late -join '; ')" }
    $script:Failures.Add("EXPORT_CREDENTIAL_ZIP_NOT_DELETED $($r.Path)")
    throw "EXPORT_CREDENTIAL_ZIP_NOT_DELETED $($r.Path) (the archive fails the secret scan and could NOT be deleted: $($r.Why); delete it by hand and never transfer it): $($Late -join '; ')"
}

function Invoke-PhaseExport {
    $stage = Join-Path $ExportDir "bundle-$stamp"
    $ref = Join-Path $stage 'reference'
    $common = @('/XF') + $ExcludeFiles + @('/XD') + $ExcludeDirs + @('/MAX:26214400')
    # Hooks: code only. Their dot-files (.foo.log, .foo.state, .foo.json) are per-host receipts and state.
    $hookCommon = @('/XF') + $ExcludeFiles + @('.*') + @('/XD') + $ExcludeDirs + @('/MAX:26214400')
    $h = $env:USERPROFILE
    $cs = Join-Path $Repo '.claude-state'
    Invoke-Step "Stage sanitized copies under $stage" {
        [void][IO.Directory]::CreateDirectory($ref)
        # ~/.claude: instructions, settings, rotation docs, hooks (code, not their state dot-files), skills, machine runbooks.
        Invoke-Robocopy "$h\.claude" "$stage\home-claude" @('CLAUDE.md', 'settings.json', 'ROTATION.md', 'ROTATION-install-prompt.md', 'machine-authority-precedence.json', 'known-projects.json') (@('/LEV:1') + $common)
        Invoke-Robocopy "$h\.claude\hooks" "$stage\home-claude\hooks" @() (@('/E') + $hookCommon)
        Invoke-Robocopy "$h\.claude\skills" "$stage\home-claude\skills" @() (@('/E') + $common)
        Invoke-Robocopy "$h\.claude\machine" "$stage\home-claude\machine" @() (@('/E') + $common)
        Invoke-Robocopy "$h\.claude\workflows" "$stage\home-claude\workflows" @() (@('/E') + $common)
        Invoke-Robocopy "$h\.claude\projects\C---Layi-Wkspc-MLV-App\memory" "$stage\home-claude\projects\C---Layi-Wkspc-MLV-App\memory" @() (@('/E') + $common)
        Invoke-Robocopy "$h\bin" "$stage\home-bin" @('*.ps1', '*.py', '*.vbs', '*.cmd') (@('/LEV:1') + $common)
        Invoke-Robocopy "$h\.codex" "$stage\home-codex" @('AGENTS.md') (@('/LEV:1') + $common)
        Invoke-Robocopy "$h\.codex\rules" "$stage\home-codex\rules" @() (@('/E') + $common)
        Invoke-Robocopy 'C:\ProgramData\FleetDefender' "$stage\programdata-fleetdefender" @('*.ps1', 'policy.json') (@('/LEV:1') + $common)
        # Project .claude-state: tooling, memory, checkpoints. Run dirs, evidence and worktrees stay behind. The secret scan below judges every staged file; one it
        # takes out (a script with `$Token = '<literal>'`, a ledger line that quotes a synthetic password) is a file the bundle LACKS, so Export ends non-zero with an
        # EXPORT_CREDENTIAL_HIT <path>:<line> line per file (r11 F-B1) rather than shipping the gap with exit 0.
        Invoke-Robocopy $cs "$stage\project-claude-state" @('*.md') (@('/LEV:1') + $common)
        # disk-hygiene: its scripts only; its retire-* subfolders are archives of old worktrees (~0.9 GB).
        Invoke-Robocopy "$cs\disk-hygiene" "$stage\project-claude-state\disk-hygiene" @('*.ps1', '*.json', '*.md', '*.vbs') (@('/LEV:1') + $common)
        foreach ($d in 'heartbeat', 'hub-autopilot', 'project-memory', 'coordination', 'continuity', 'kernel', 'doctrine',
            'doctrine-outbox', 'scripts', 'tools', 'bin', 'machine-notes', 'planning') {
            Invoke-Robocopy "$cs\$d" "$stage\project-claude-state\$d" @() (@('/E') + $common)
        }
        Invoke-Robocopy "$cs\fleet-runs\hub-tools" "$stage\project-claude-state\fleet-runs\hub-tools" @('*.ps1', '*.py', '*.json', '*.md', '*.vbs') (@('/LEV:1') + $common)
        # MINI3-CUTOVER-STATE-GAPS-1 (b): the doctrine fold marker (.codex-state\doctrine\last-seen.json). Without it the new host's fold
        # meter reads reason=last-seen-missing. Only that folder: the rest of .codex-state is per-host session state.
        Invoke-Robocopy "$Repo\.codex-state\doctrine" "$stage\project-codex-state\doctrine" @() (@('/E') + $common)
        # Reference only (never installed blindly): ssh client config, codex config, task XML, inventory.
        Invoke-Robocopy "$h\.ssh" $ref @('config') @('/LEV:1')
        Invoke-Robocopy "$h\.codex" $ref @('config.toml') @('/LEV:1')
        Invoke-Robocopy "$h\.claude" $ref @('machine-inventory.yaml') @('/LEV:1')
    }
    Invoke-Step 'Export scheduled-task XML (reference) and toolchain versions' {
        $tx = Join-Path $ref 'task-xml'; [void][IO.Directory]::CreateDirectory($tx)
        Get-ScheduledTask | Where-Object { $_.TaskPath -eq '\' -and $_.TaskName -match '^(MLV-|Claude-|Fleet-|fleet-|Codex)' } | ForEach-Object {
            Export-ScheduledTask -TaskName $_.TaskName -TaskPath '\' | Set-Content -LiteralPath (Join-Path $tx "$($_.TaskName).xml") -Encoding utf8
        }
        $v = [System.Collections.Generic.List[string]]::new()
        $v.Add("host=$env:COMPUTERNAME exported=$stamp")
        foreach ($c in @(@('git', '--version'), @('gh', '--version'), @('node', '--version'), @('npm', '--version'), @('py', '-3', '--version'), @('claude', '--version'), @('codex', '--version'))) {
            try { $o = (Invoke-GitTraceScrubbed { & $c[0] $c[1..($c.Count - 1)] 2>&1 } | Select-Object -First 1); $v.Add("$($c[0]): $o") } catch { $v.Add("$($c[0]): (missing)") }   # r17 F3
        }
        $v.Add("pwsh: $($PSVersionTable.PSVersion)")
        Write-AsciiFile (Join-Path $ref 'toolchain-versions.txt') (($v -join "`r`n") + "`r`n")
    }
    Invoke-Step 'Census: worktree branches whose tip is not on the fork (push these before cut-over)' {
        $forkRefs = @{}
        foreach ($l in @(Invoke-GitTraceScrubbed { & git -C $Repo ls-remote $LeaseRemote 'refs/heads/*' 2>$null })) {   # r17 F3: Export never lets git append to a trace file
            $p = "$l" -split '\s+'; if ($p.Count -ge 2) { $forkRefs[$p[1] -replace '^refs/heads/', ''] = $p[0] }
        }
        $rows = [System.Collections.Generic.List[string]]::new()
        $rows.Add("status`tbranch`tlocal_sha`tworktree")
        $wt = ''; $sha = ''
        foreach ($l in @(Invoke-GitTraceScrubbed { & git -C $Repo worktree list --porcelain })) {
            if ($l -like 'worktree *') { $wt = $l.Substring(9) }
            elseif ($l -like 'HEAD *') { $sha = $l.Substring(5) }
            elseif ($l -like 'branch *') {
                $b = $l.Substring(7) -replace '^refs/heads/', ''
                $st = if (-not $forkRefs.ContainsKey($b)) { 'NOT_ON_FORK' } elseif ($forkRefs[$b] -ne $sha) { 'FORK_DIFFERS' } else { 'pushed' }
                if ($st -ne 'pushed') { $rows.Add("$st`t$b`t$($sha.Substring(0, 10))`t$wt") }
            }
        }
        Write-AsciiFile (Join-Path $ref 'unpushed-worktree-branches.tsv') (($rows -join "`r`n") + "`r`n")
        Write-Log "unpushed or diverged worktree branches: $($rows.Count - 1) (reference\unpushed-worktree-branches.tsv)" $(if ($rows.Count -gt 1) { 'WARN' } else { 'OK' })
    }
    # Fail closed: the flag starts TRUE and only a scan that returns clean clears it, so a throw anywhere in the step can never reach the zip.
    $script:ScanFailed = $true
    Invoke-Step 'Secret scan: drop any staged file that looks like it holds a credential (or cannot be scanned)' {
        $script:ScanFailed = -not (Test-StagedBundleClean -Stage $stage)
        if ($script:ScanFailed) { throw 'secret scan could not clear every staged file, so no bundle is written' }
    }
    $zip = Join-Path $ExportDir "mlv-migrate-bundle-$stamp.zip"
    if ($script:ScanFailed -and -not $WhatIfPreference) { Write-Log 'bundle NOT written: the secret scan could not clear every staged file (fail closed)' 'ERROR'; return }
    Invoke-Step "Write MANIFEST.txt and zip to $zip" {
        $files = Get-ChildItem -LiteralPath $stage -Recurse -File -Force
        $sum = ($files | Measure-Object Length -Sum).Sum
        Write-AsciiFile (Join-Path $stage 'MANIFEST.txt') ("mlv-migrate-bundle v1`r`nsource=$env:COMPUTERNAME user=$env:USERNAME profile=$env:USERPROFILE created=$stamp`r`nfiles=$($files.Count) bytes=$sum`r`n")
        $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
        [void](Invoke-Native -Exe $tar -Arguments @('-a', '-c', '-f', $zip, '-C', $stage, '.'))
        # p5 A9: a staged file can change between the scan and the moment tar reads it. Judge the stage again now the archive exists; a hit means
        # the archive may hold it, so the archive is deleted and the run fails (the bundle is never offered).
        # r10 A3: judge the ARCHIVE'S OWN entries (what would be offered), not the stage, which can change again between tar and this check.
        $late = @(Get-ArchiveCredentialHits -Zip $zip) + @(Get-StagedCredentialHits -Stage $stage)
        # r15 (pass 12 A6): the delete is PROVEN (Remove-RejectedArchive): a refused delete renames the archive aside and fails typed EXPORT_CREDENTIAL_ZIP_NOT_DELETED
        # with its path; it is never reported as deleted while it still exists.
        if ($late.Count) { Remove-RejectedArchive -Zip $zip -Late $late }
        $hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash
        Write-AsciiFile "$zip.sha256" "$hash  $(Split-Path -Leaf $zip)`r`n"
        Write-Log "bundle $zip sha256=$hash files=$($files.Count) bytes=$sum" 'OK'
        Write-Log ("transfer: scp `"$zip`" <newbox>:C:/mlvtmp/migrate-in/mlv-migrate-bundle.zip   (or copy it by USB/share to $BundlePath)") 'MANUAL'
    }
}

# ---------------------------------------------------------------------------------------------
# Foreign hub claims (MINI3-CUTOVER-STATE-GAPS-1 gap a). A claim is a one-line JSON file {utc, runDir, ...} in
# hub-autopilot\claims. The export carries the claims but not the fleet-runs run dirs they name, so on the new host
# every claim younger than the dispatch preflight's 6 h window reads 'receipt state none' and blocks its card.
# Rule: a claim whose runDir does not exist here AND whose utc is under 24 h old moves to claims\migrated-foreign-<stamp>
# (moved, never deleted: the file is the evidence). A malformed claim, a claim older than 24 h and a claim whose
# runDir exists all stay where they are.
# ---------------------------------------------------------------------------------------------
function Move-ForeignClaims {
    param([string]$ClaimsDir, [string]$Stamp, [int]$MaxAgeHours = 24)
    $moved = [System.Collections.Generic.List[string]]::new()
    if (-not (Test-Path -LiteralPath $ClaimsDir -PathType Container)) { Write-LogSafe "no claims folder at $ClaimsDir (nothing to quarantine)"; return }
    $dest = Join-Path $ClaimsDir "migrated-foreign-$Stamp"
    $keptMalformed = 0
    foreach ($f in @(Get-ChildItem -LiteralPath $ClaimsDir -Filter '*.claim' -File -Force)) {
        $o = $null
        try { $o = [IO.File]::ReadAllText($f.FullName) | ConvertFrom-Json -ErrorAction Stop } catch { $o = $null }
        $pRun = if ($o -is [pscustomobject]) { $o.PSObject.Properties['runDir'] } else { $null }
        $pUtc = if ($o -is [pscustomobject]) { $o.PSObject.Properties['utc'] } else { $null }
        # Malformed = no runDir/utc, a runDir that is not a string (an object would stringify to a path that never exists, adversary A11) or is
        # not a FULLY QUALIFIED path (a relative one, and the drive-relative C:x and root-relative \x forms that IsPathRooted accepts, would be judged against
        # this process's working directory; adversary pass 2, A8).
        if (-not $pRun -or -not $pUtc -or $pRun.Value -isnot [string] -or -not "$($pRun.Value)".Trim() -or -not [IO.Path]::IsPathFullyQualified("$($pRun.Value)")) { $keptMalformed++; continue }
        $when = $null
        # ConvertFrom-Json turns a UTC string into a DateTime; an offset-free one comes back Kind=Unspecified, which ToUniversalTime() would shift by the host's
        # zone offset. The claim writer's utc is UTC by contract, so Unspecified is read as UTC (adversary pass 2, A9).
        if ($pUtc.Value -is [datetime]) { $dtv = [datetime]$pUtc.Value; $when = $(if ($dtv.Kind -eq [DateTimeKind]::Unspecified) { [DateTime]::SpecifyKind($dtv, [DateTimeKind]::Utc) } else { $dtv.ToUniversalTime() }) }
        else {
            $dto = [DateTimeOffset]::MinValue
            if ([DateTimeOffset]::TryParse("$($pUtc.Value)", [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$dto)) { $when = $dto.UtcDateTime }
        }
        if ($null -eq $when) { $keptMalformed++; continue }
        $ageH = ((Get-Date).ToUniversalTime() - $when).TotalHours
        if ($ageH -ge $MaxAgeHours) { continue }
        if (Test-Path -LiteralPath "$($pRun.Value)") { continue }
        [void][IO.Directory]::CreateDirectory($dest)
        Move-Item -LiteralPath $f.FullName -Destination (Join-Path $dest $f.Name)
        $moved.Add($f.Name)
    }
    Write-LogSafe "foreign claims quarantined: $($moved.Count) -> $dest ; malformed claims left in place: $keptMalformed" $(if ($moved.Count) { 'WARN' } else { 'OK' })
    return $moved.ToArray()
}

# ---------------------------------------------------------------------------------------------
# Phase: Import (NEW machine). Copies the bundle into place; never touches credentials.
# ---------------------------------------------------------------------------------------------
# r15 pass 13 A3: true when the text NAMES a secret-named key anywhere, whatever its value (an exempt '' included): any word the key classifier
# (Get-CredentialKeyClass, the same name list the detector uses: 'api.key', 'pass_word', 'auth', 'pwd', 'private.key', camelCase, any separator) calls secret-named,
# judged as written and with JSON \uXXXX escapes decoded. The credential-ROLE guard of Import (Get-ImportCredentialSkips and the locked copy) uses this together with
# $CredentialNameWords, so the role guard is never narrower than the detector's own name list.
function Test-CredentialNamePresent {
    param([string]$Text)
    if (-not $Text) { return $false }
    try {
        # r2 pass 6 A3: an XML naming attribute that names a secret ('p a s s w o r d': blanks removed first) counts with or without an escape in the text
        # (r2 pass 4 A4: a name, whatever the value; r4 sol r3 A1: its raw spelling and every decode level, Get-CredentialXmlAttrPairHitIndex)
        if ((Get-CredentialXmlAttrPairHitIndex -Text $Text -NameOnly) -ge 0) { return $true }
        if (Test-CredentialNameWordPresent $Text) { return $true }
        # r3 pass 7 A2: every decode level is searched for a secret name, not only the fixed point (a reader that decodes once sees the first). r23 (pass 27 A1 sibling):
        # the same decoder as the content guard. r4 (sol r3 A3): each level is judged as it is produced and dropped; past the bound the text names a secret (deny by default).
        # r4 (adversary pass 9 A1, defect class: a check that runs on the raw text only): EVERY name check runs at every level, the XML naming attribute included
        # (config.toml 'xml = "<add key=''p a s s w o r d'' value='''' />"' has no tag until it is decoded)
        # r5 (sol r4 A1, defect class: a check that runs on the fixed point only): the residual key and residual table header rules run at EVERY level too, as in the content
        # guard (Get-CredentialHitLine judges every level with -Residual), so a residual that a deeper decode turns into a blank ('ab\\U0011FFFF\\u0020cd') still names a secret
        $nf = Get-CredentialNormalForm $Text -OnStage { param($lvText, $lvMask) if ((Test-CredentialNameWordPresent $lvText) -or (Get-CredentialXmlAttrPairHitIndex -Text $lvText -NameOnly) -ge 0 -or (Test-CredentialResidualNamePresent $lvText)) { 0 } else { -1 } } -OnView { param($vwText, $vwMask) if (Test-CredentialResidualNamePresent $vwText) { 0 } else { -1 } }   # r6 (adversary pass 13 A2): the residual view of each text before it is decoded
        if ($nf.Hit -ge 0) { return $true }
        # the fixed point, and a text with no decode level at all (it is its own normal form)
        if (Test-CredentialResidualNamePresent $nf.Text) { return $true }
    } catch {
        if (Test-CredentialDecodeLimitError $_) { return $true }   # r4 (sol r3 A3): the typed decode-limit refusal, deny by default
        throw
    }
    return $false
}
# DENY-BY-DEFAULT-1 sibling: a key in the (decoded) text that still holds an undecodable escape names a secret, as in the content guard (deny by default), and so does a
# table header ('["pass\U0011FFFFord"]') holding one (r1 adversary A7 sibling). Called on every decode level and on the fixed point (r5, sol r4 A1).
function Test-CredentialResidualNamePresent([string]$Text) {
    if (-not $script:CredentialResidualIntroRegex.IsMatch("$Text")) { return $false }
    if ($script:CredentialResidualKeyRegex.IsMatch($Text)) { return $true }
    foreach ($hm in $script:CredentialTableHeaderRegex.Matches($Text)) { if ($script:CredentialResidualIntroRegex.IsMatch($hm.Groups[1].Value)) { return $true } }
    return $false
}
# True when a word of the text is secret-named (Get-CredentialKeyClass).
function Test-CredentialNameWordPresent([string]$Text) {
    # r16 (adversary pass 15 A2): the seen set is CASE-SENSITIVE (ordinal). The classifier splits camelCase, so 'authHeader' (auth + header: secret-named) and
    # 'authheader' (one word: not) get different answers; a case-insensitive @{} table skipped the camelCase spelling after its benign lowercase twin.
    $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($w in $script:CredentialKeyPartRegex.Matches("$Text")) {   # r19 pass 22 A1: '/' and '\' stand inside a name word, as in the key pattern (the same ASCII part run: a non-ASCII character ends a word)
        $v = $w.Value
        if (-not $seen.Add($v)) { continue }
        if (Get-CredentialKeyClass $v) { return $true }
    }
    return $false
}

# r3 A5: the full paths of bundle files an Import must NOT copy, judged by CONTENT and ROLE (the file name alone is only the first line of
# defence, $ExcludeFiles). A bundle file is skipped when
#   - it carries a credential itself (a handmade or tampered bundle), or
#   - the file it would replace on this host carries a credential (any name), or
#   - the file it would replace is a credential-ROLE file (settings.json, config.toml, ...) that names a credential-like key at all.
# Returns objects { Source; Dest; Reason }. Reads only; a file that cannot be read counts as carrying a credential (fail closed), except (r17 F1) a host file
# another process HOLDS (an IOException, a sharing or lock violation): that one record is IMPORT_DEST_CHANGED_SKIPPED <path> from the locked copy, a failure (exit 1).
function Get-ImportCredentialSkips {
    param([string]$SourceDir, [string]$DestDir, [long]$MaxScanBytes = 26214400)
    $skips = [System.Collections.Generic.List[object]]::new()
    $SourceDir = [IO.Path]::GetFullPath($SourceDir); $DestDir = [IO.Path]::GetFullPath($DestDir)   # r12 A4: '..' parts would shift every relative path
    if (-not (Test-Path -LiteralPath $SourceDir -PathType Container)) { return @() }
    $roleRx = [regex]::new('(?i)(' + $CredentialNameWords + ')')
    foreach ($f in @(Get-ChildItem -LiteralPath $SourceDir -Recurse -File -Force -ErrorAction SilentlyContinue)) {
        $rel = Get-RelativeUnder $SourceDir $f.FullName
        $dest = Join-Path $DestDir $rel
        $reason = ''
        $srcText = $null
        # A file over the scan limit is not read at all and is not copied (fail closed, the same limit the Export scan uses).
        if ($f.Length -gt $MaxScanBytes) { $reason = 'bundle file larger than the scan limit' }
        else { try { $srcText = [IO.File]::ReadAllText($f.FullName) } catch { $reason = 'bundle file unreadable' } }
        if (-not $reason -and (Test-CredentialText $srcText)) { $reason = 'bundle file carries a credential' }
        if (-not $reason -and (Test-Path -LiteralPath $dest -PathType Leaf)) {
            $dstText = $null; $dstOk = $true; $dstHeld = $false
            if ((Get-Item -LiteralPath $dest -Force).Length -gt $MaxScanBytes) { $dstOk = $false }
            else {
                # r17 F1 (opus key3 B1 = sol B4 = fable B1): an IOException here is a host file another process HOLDS with a share mode that denies readers (a sharing or
                # lock violation; FileShare.None, or a writer that denies Read). It is NOT classed as carrying a credential: it is left to Copy-ImportFileLocked, which
                # opens it exclusively and, when the copy rules would replace it, returns 'changed' (IMPORT_DEST_CHANGED_SKIPPED <path>, a recorded failure, exit 1, the
                # host file untouched); a held file the rules would keep is never opened there. Every other read failure (access denied) still fails closed below.
                try { $dstText = [IO.File]::ReadAllText($dest) }
                catch [System.IO.IOException] { $dstHeld = $true }
                catch { $dstOk = $false }
            }
            if ($dstHeld) { }
            elseif (-not $dstOk) { $reason = 'host file unreadable or larger than the scan limit' }
            elseif (Test-CredentialText $dstText) { $reason = 'host file carries a credential' }
            elseif (($CredentialRoleFiles -contains $f.Name.ToLowerInvariant()) -and ($roleRx.IsMatch($dstText) -or (Test-CredentialNamePresent $dstText))) { $reason = 'host credential-role file names a credential key' }
        }
        # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1 (r4): NeverReplaced = Import deliberately never writes this destination, whatever its backup holds: the BUNDLE file is excluded (too large,
        # unreadable, carries a credential) or the host file is one it never replaces (it carries a credential, or it is a credential-role file naming a credential key). The one skip that is
        # NOT deliberate is a host file whose bytes could not be read: it is a file the copy WOULD have replaced, so the backup gate still judges it.
        if ($reason) { $skips.Add([pscustomobject]@{ Source = $f.FullName; Dest = $dest; Reason = $reason; NeverReplaced = (-not ($reason.StartsWith('host file unreadable') -or $reason -ceq 'bundle file unreadable')) }) }   # r6 (adversary pass 2 A5): a BUNDLE file that could not be read is not a deliberate skip either: the copy reads it again and reports IMPORT_COPY_FAILED
    }
    return $skips.ToArray()
}

# Why a bundle file's bytes are not copied ('' = they are): over the scan limit, or carrying a credential. ONE judgement for Copy-ImportFileLocked and for the backup gate, so the gate
# never refuses a file the copy would skip anyway (r4: the two used to be judged at different moments).
function Get-ImportSourceBytesRefusal {
    param([byte[]]$Bytes, [long]$MaxScanBytes = 26214400, [string]$Name = '', [long]$HostLength = -1)
    if ($Bytes.Length -gt $MaxScanBytes) { return 'bundle file larger than the scan limit' }
    $sr = [IO.StreamReader]::new([IO.MemoryStream]::new($Bytes), [Text.Encoding]::UTF8, $true)
    try { $srcText = $sr.ReadToEnd() } finally { $sr.Dispose() }
    if (Test-CredentialText $srcText) { return 'bundle file carries a credential' }
    # r5 (sol r4 B3): the credential screen accepts any credential-free bytes, so a damaged settings.json (empty, a stray byte, a cut-off '{') would replace a valid live one and leave the
    # profile with settings it cannot load. A bundle settings.json that is not a JSON object is a damaged source: refused (typed IMPORT_SOURCE_DAMAGED_NOT_REPLACED), the host file untouched.
    # r6 (sol r5 B1, B2): the same judgement for the other copied files. (a) The two Claude settings files (settings.json and settings.local.json, which a tool must load as one JSON object) are judged
    # on their STRICT UTF-8 text: the lossy decode above turns a stray 0xFF into U+FFFD and the text then parses, so the raw malformed bytes used to go live. Other .json files are not judged here:
    # their content is whatever the tool that owns them writes. (b) A zero-byte file is a damaged source against a host file that holds bytes (-HostLength, known where the host file is); against an
    # absent host file it is just an empty file and is created.
    if ($Name -ieq 'settings.json' -or $Name -ieq 'settings.local.json') {
        $strictText = $null
        try {
            # no byte order mark detection (adversary pass 1 A1): FF FE would switch the reader to UTF-16 and read UTF-16 bytes as valid text; a UTF-8 BOM (EF BB BF) is the one mark accepted, stripped here
            $sr2 = [IO.StreamReader]::new([IO.MemoryStream]::new($Bytes), [Text.UTF8Encoding]::new($false, $true), $false)
            try { $strictText = $sr2.ReadToEnd() } finally { $sr2.Dispose() }
            if ($strictText.Length -gt 0 -and $strictText[0] -eq [char]0xFEFF) { $strictText = $strictText.Substring(1) }   # ONE mark at most (adversary pass 2 A3): a second one is a character before the JSON
        } catch { return "bundle file is damaged: $Name is not valid UTF-8 text" }
        if (-not (Test-ImportJsonObject $strictText)) { return "bundle file is damaged: $Name is not a valid JSON object" }
    }
    if ($Bytes.Length -eq 0 -and $HostLength -gt 0) { return "bundle file is damaged: $Name is empty and the host file it would replace is not" }
    return ''
}

# r5: $true when the text parses as ONE JSON object (comments and trailing commas tolerated, as the tools that read settings.json do).
function Test-ImportJsonObject {
    param([string]$Text)
    if ([string]::IsNullOrWhiteSpace($Text)) { return $false }
    $doc = $null
    try {
        $opt = [System.Text.Json.JsonDocumentOptions]::new()
        $opt.CommentHandling = [System.Text.Json.JsonCommentHandling]::Skip
        $opt.AllowTrailingCommas = $true
        $opt.MaxDepth = 512
        $doc = [System.Text.Json.JsonDocument]::Parse($Text, $opt)
        return ($doc.RootElement.ValueKind -eq [System.Text.Json.JsonValueKind]::Object)
    } catch { return $false } finally { if ($doc) { $doc.Dispose() } }
}

# r11 S-B2: would robocopy's rules (the /XO /XN /XC switches the caller passed) replace Dest with Source? newer = Source is newer than Dest (/XN excludes it),
# older = Source is older (/XO excludes it), changed = the same timestamp with a different size (/XC excludes it). Equal time and size is the same file.
function Test-ImportReplaces {
    param([System.IO.FileInfo]$Source, [System.IO.FileInfo]$Dest, [bool]$ExcludeNewer, [bool]$ExcludeOlder, [bool]$ExcludeChanged)
    $s = $Source.LastWriteTimeUtc; $d = $Dest.LastWriteTimeUtc
    if ($s -gt $d) { return (-not $ExcludeNewer) }
    if ($s -lt $d) { return (-not $ExcludeOlder) }
    if ($Source.Length -ne $Dest.Length) { return (-not $ExcludeChanged) }
    return $false
}

# r11 S-B2: the ONE place an Import copy writes a host file. The credential check and the replace act on the SAME bytes, because the host file is opened
# exclusively (FileShare.None) and that handle is held across the re-read, the credential check and the write:
#   - destination absent: created with FileMode.CreateNew (it cannot overwrite a file that appeared a moment ago; that falls through to the existing-file path);
#   - destination present: replaced only when the copy rules say so, and only while locked and judged clean; a destination that cannot be locked, or that now
#     carries a credential (or is a credential-role file naming a credential key), is NOT replaced (Result 'changed').
# The bundle bytes are read once and judged too. Returns @{ Result = 'created'|'replaced'|'kept'|'changed'|'source-credential'; Why }.
function Copy-ImportFileLocked {
    param([System.IO.FileInfo]$Source, [string]$Dest, [bool]$ExcludeNewer, [bool]$ExcludeOlder, [bool]$ExcludeChanged, [long]$MaxScanBytes = 26214400)
    $bytes = [IO.File]::ReadAllBytes($Source.FullName)
    # r17 pass 19 A5: the size limit is judged on the bytes actually read (a bundle file that grew past it after the inspection is skipped, as the inspection would have)
    $srcWhy = Get-ImportSourceBytesRefusal -Bytes $bytes -MaxScanBytes $MaxScanBytes -Name $Source.Name
    # r6 (adversary pass 1 A4): a size or credential refusal is final (nothing of the file is ever applied), but a DAMAGED source is judged only where the copy would WRITE: a host file the copy rules
    # keep anyway (/XO, the host copy is newer) is a failure-free keep, as it was before the damage judgement existed. $damaged is acted on below, once the rules say the file is created or replaced.
    $damaged = ''
    if ($srcWhy) {
        if (-not $srcWhy.StartsWith('bundle file is damaged')) { return @{ Result = 'source-credential'; Why = $srcWhy } }
        $damaged = $srcWhy
    }
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $Dest))
    $fs = $null
    try {
        $created = $false
        # r16 A4: created through a handle that can also delete it (New-OwnedFileStream), so a failed write takes back exactly this file
        try { $fs = New-OwnedFileStream -Path $Dest -Mode ([IO.FileMode]::CreateNew); $created = $true }
        catch [System.IO.IOException] { if (-not [IO.File]::Exists($Dest)) { throw } }
        if ($created -and $damaged) {
            # a damaged source is not created either: the empty file just made (it did not exist a moment ago) is taken back through its own handle
            $held = $fs; $fs = $null
            $rmWhy = Remove-OwnedFileByHandle $held
            if ($rmWhy) { throw "IMPORT_PARTIAL_NOT_DELETED $Dest ($rmWhy) after: $damaged" }
            return @{ Result = 'source-damaged'; Why = $damaged }
        }
        if ($created) {
            # r12 A5: the timestamps are set THROUGH the handle that is still held (nothing can save into the file between the write and its timestamp, and a later
            # import's /XO rule reads the file's real time). The old order released the lock first and set the time by path, which backdated an editor's save.
            try {
                $fs.Write($bytes, 0, $bytes.Length); $fs.Flush()
                [IO.File]::SetCreationTimeUtc($fs.SafeFileHandle, $Source.CreationTimeUtc)
                [IO.File]::SetLastWriteTimeUtc($fs.SafeFileHandle, $Source.LastWriteTimeUtc)
                if ($script:ImportAfterWriteHook) { & $script:ImportAfterWriteHook $Dest }
            }
            catch {
                $orig = $_
                # r15 (pass 12 A6 sibling): the half-written new file's removal is proven; one that cannot be removed fails typed with its path.
                # r16 (adversary pass 15 A4): removed THROUGH the held handle (Remove-OwnedFileByHandle), never by pathname after the handle is released, so a file another
                # process saves at $Dest can never be the one deleted.
                $held = $fs; $fs = $null
                $rmWhy = Remove-OwnedFileByHandle $held
                if ($rmWhy) { throw "IMPORT_PARTIAL_NOT_DELETED $Dest ($rmWhy) after: $($orig.Exception.Message)" }
                throw $orig
            }
            $fs.Dispose(); $fs = $null
            $keepAttr = $Source.Attributes -band ([IO.FileAttributes]::Hidden -bor [IO.FileAttributes]::System)
            if ($keepAttr) { [IO.File]::SetAttributes($Dest, ([IO.File]::GetAttributes($Dest) -bor $keepAttr)) }
            Register-ImportAppliedIdentity -Path $Dest -Bytes $bytes -WriteTimeUtc $Source.LastWriteTimeUtc   # r14 A4: what the copy wrote, for the settings rewrite
            return @{ Result = 'created' }
        }
        # Cheap pre-check without a lock: a destination the rules would not replace is never opened (a running hook may hold it).
        if (-not (Test-ImportReplaces -Source $Source -Dest ([IO.FileInfo]::new($Dest)) -ExcludeNewer $ExcludeNewer -ExcludeOlder $ExcludeOlder -ExcludeChanged $ExcludeChanged)) { return @{ Result = 'kept' } }
        # r6 (adversary pass 1 A2, A4): the rules say this file WOULD be replaced, so a damaged source, or a zero-byte one over a host file that holds bytes (its LENGTH is metadata: known even when the host
        # file's data cannot be read), is the typed source failure here, before the lock is tried (a host file that cannot be locked or read must not hide it)
        if ($damaged) { return @{ Result = 'source-damaged'; Why = $damaged } }
        $emptyEarly = Get-ImportSourceBytesRefusal -Bytes $bytes -MaxScanBytes $MaxScanBytes -Name $Source.Name -HostLength ([IO.FileInfo]::new($Dest)).Length
        if ($emptyEarly) { return @{ Result = 'source-damaged'; Why = $emptyEarly } }
        try { $fs = [IO.File]::Open($Dest, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None) }
        catch { return @{ Result = 'changed'; Why = "host file cannot be locked for the replace ($($_.Exception.Message))" } }
        # From here the host file is ours alone: the timestamps, the content and the write below are one atomic view of it.
        if (-not (Test-ImportReplaces -Source $Source -Dest ([IO.FileInfo]::new($Dest)) -ExcludeNewer $ExcludeNewer -ExcludeOlder $ExcludeOlder -ExcludeChanged $ExcludeChanged)) { return @{ Result = 'kept' } }
        if ($fs.Length -gt $MaxScanBytes) { return @{ Result = 'changed'; Why = 'host file larger than the scan limit' } }
        $orig = Read-ImportHeldBytes $fs
        $dstText = ConvertFrom-ImportBytes $orig
        if (Test-CredentialText $dstText) { return @{ Result = 'changed'; Why = 'host file carries a credential' } }
        if (($CredentialRoleFiles -contains $Source.Name.ToLowerInvariant()) -and (([regex]::new('(?i)(' + $CredentialNameWords + ')')).IsMatch($dstText) -or (Test-CredentialNamePresent $dstText))) { return @{ Result = 'changed'; Why = 'host credential-role file names a credential key' } }
        # r6 (sol r5 B2): a zero-byte bundle file (an interrupted transfer) never replaces a host file that holds bytes; judged HERE, on the host bytes held under the lock (the source judgement at the top
        # of this function does not know the host file), before the backup question so the typed record is the source failure
        $emptyWhy = Get-ImportSourceBytesRefusal -Bytes $bytes -MaxScanBytes $MaxScanBytes -Name $Source.Name -HostLength $orig.Length
        if ($emptyWhy) { return @{ Result = 'source-damaged'; Why = $emptyWhy } }
        # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1 (r3): a backed-up host file is replaced only when the bytes held here are the bytes that were backed up (a file saved since the backup
        # would otherwise be replaced with only the older bytes in the backup), and one that has no backup at all (not made, or the file only came back after the backup step looked) is not.
        $gap = Get-ImportBackupGap -Dest $Dest -HeldBytes $orig
        if ($gap) { return @{ Result = 'backup-unavailable'; Why = $gap } }
        # r14 A5: never truncate first. The bundle bytes go to a sibling temp file carrying the bundle timestamp (r12 A5: the timestamp is set before the file takes the host
        # name, so no editor save can be backdated), and File.Replace swaps it in; a write that fails leaves the host file's bytes and timestamp as they were.
        $swap = Set-ImportFileContentAtomic -Dest $Dest -Bytes $bytes -WriteTimeUtc $Source.LastWriteTimeUtc -Held $fs -JudgedBytes $orig
        $fs = $null
        if ($swap -ceq 'changed') { return @{ Result = 'changed'; Why = 'host file was saved while the replace ran (that save was put back)' } }
        Register-ImportAppliedIdentity -Path $Dest -Bytes $bytes -WriteTimeUtc $Source.LastWriteTimeUtc   # r14 A4
        return @{ Result = 'replaced' }
    } finally { if ($fs) { $fs.Dispose() } }
}

# r14 A5: all bytes of a host file this run holds open (from the start), without closing the handle.
function Read-ImportHeldBytes {
    param([IO.FileStream]$Stream)
    [void]$Stream.Seek(0, [IO.SeekOrigin]::Begin)
    $ms = [IO.MemoryStream]::new()
    $Stream.CopyTo($ms)
    return , $ms.ToArray()
}

# The text of a file's bytes as Import judges it (UTF-8, a byte order mark honoured).
function ConvertFrom-ImportBytes {
    param([byte[]]$Bytes)
    $sr = [IO.StreamReader]::new([IO.MemoryStream]::new($Bytes), [Text.Encoding]::UTF8, $true)
    # r19 pass 22 A4: a UTF-16 file WITHOUT a byte order mark decodes as NUL-separated text ('p<NUL>a<NUL>s...') that no rule matches; the NULs are removed so the same text is judged
    # (a NUL never stands in a real credential file, so removing them only ever widens what is refused).
    try { return $sr.ReadToEnd().Replace([string][char]0, '') } finally { $sr.Dispose() }
}

function Get-ImportBytesHash {
    param([byte[]]$Bytes)
    return [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($Bytes))
}

# r14 A4: the identity (SHA-256 and last-write time) of what an Import copy wrote to a host file, keyed by its normalised path. The settings.json rewrite only touches a
# file whose identity still matches (an editor's newer save is kept). Without -Bytes the file is read as it stands now.
$script:ImportAppliedIdentity = @{}
function Register-ImportAppliedIdentity {
    param([string]$Path, [byte[]]$Bytes = $null, [Nullable[DateTime]]$WriteTimeUtc = $null)
    $full = [IO.Path]::GetFullPath($Path)
    if ($null -eq $Bytes) { $Bytes = [IO.File]::ReadAllBytes($full); $WriteTimeUtc = [IO.File]::GetLastWriteTimeUtc($full) }
    $script:ImportAppliedIdentity[$full.ToLowerInvariant()] = @{ Hash = (Get-ImportBytesHash $Bytes); WriteTimeUtc = $WriteTimeUtc }
}

# MINI3-CUTOVER-IMPORT-ROLLBACK-HANDLE-RENAME-1 r1 (adversary A4): remove an Import backup file and PROVE it. The backup is opened (read + delete, FileShare.None) and its
# final path must lie in $ExpectDir, the folder of the host file this run held; only then is it deleted THROUGH that handle (Remove-OwnedFileByHandle). A path-based
# delete resolved the name at delete time, so a junction retargeted meanwhile sent it to another folder where an absent file read as 'deleted'. Returns
# @{ Deleted; Path (where it still is, '' when deleted); Why }. A backup that cannot be opened (held by another process, missing) or that resolves elsewhere is NOT deleted.
function Remove-ImportBackupByHandle {
    param([string]$Path, [string]$ExpectDir, [string]$ExpectHash, [datetime]$ExpectTime)
    $s = $null
    try {
        $rights = [Security.AccessControl.FileSystemRights]::Read -bor [Security.AccessControl.FileSystemRights]::Delete -bor [Security.AccessControl.FileSystemRights]::Synchronize
        $s = [System.IO.FileSystemAclExtensions]::Create([IO.FileInfo]::new($Path), [IO.FileMode]::Open, $rights, [IO.FileShare]::None, 4096, [IO.FileOptions]::None, $null)
    } catch { return @{ Deleted = $false; Path = $Path; Why = "it could not be opened to remove it: $($_.Exception.Message)" } }
    $final = Get-HandleFinalPath $s.SafeFileHandle
    # r1 adversary pass 2 A5: compared without the native '\\?\' prefix (a long backup name keeps it while a shorter host path does not; the folder is the same)
    if (-not $final -or -not (Test-ImportSameFolder ([IO.Path]::GetDirectoryName($final)) $ExpectDir)) {
        $s.Dispose()
        return @{ Deleted = $false; Path = $Path; Why = "its name resolves to '$final', not to the host file's folder '$ExpectDir'" }
    }
    # r1 adversary pass 2 A6: only the backup this run made is deleted: the bytes and the last-write time read through THIS handle (FileShare.None: what is judged is what
    # is deleted) must be the expected ones. A different file put under the backup's name is kept and named.
    try { $got = Read-ImportHeldBytes $s; $gotTime = [IO.File]::GetLastWriteTimeUtc($s.SafeFileHandle) } catch { $s.Dispose(); return @{ Deleted = $false; Path = $final; Why = "it could not be read back to prove it is the backup: $($_.Exception.Message)" } }
    if ((Get-ImportBytesHash $got) -cne $ExpectHash -or $gotTime -ne $ExpectTime) {
        $s.Dispose()
        return @{ Deleted = $false; Path = $final; Why = 'the file under the backup''s name is no longer the backup this run made (bytes or time differ); it was kept' }
    }
    $why = Remove-OwnedFileByHandle $s
    if ($why) { return @{ Deleted = $false; Path = $final; Why = $why } }
    return @{ Deleted = $true; Path = ''; Why = '' }
}

# r1 adversary pass 2 A5: two folder paths as the file system reported them name the same folder (the native '\\?\' / '\\?\UNC\' prefix is not part of the comparison)
function ConvertTo-ImportPathKey([string]$Path) {
    if (-not $Path) { return '' }
    if ($Path.StartsWith('\\?\UNC\', [StringComparison]::OrdinalIgnoreCase)) { return '\\' + $Path.Substring(8) }
    if ($Path.StartsWith('\\?\')) { return $Path.Substring(4) }
    return $Path
}
function Test-ImportSameFolder([string]$A, [string]$B) {
    $ka = ConvertTo-ImportPathKey $A; $kb = ConvertTo-ImportPathKey $B
    return ([bool]$ka -and [bool]$kb -and [string]::Equals($ka, $kb, [StringComparison]::OrdinalIgnoreCase))
}

# r1 adversary pass 2 A3: writes through this handle stop moving the file's last-write time (SetFileTime with 0xFFFFFFFF in the last-write member), so a time read back
# later through the handle that differs from the one read before the writes was set by ANOTHER handle (an attributes-only open, which no share mode refuses). '' or why not.
function Stop-ImportHandleWriteTimeUpdates {
    param($Handle)
    try {
        if (-not ('MlvImportFileTime' -as [type])) {
            Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class MlvImportFileTime {
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetFileTime(SafeFileHandle hFile, IntPtr creation, IntPtr lastAccess, ref long lastWrite);
    public static void FreezeLastWrite(SafeFileHandle handle) {
        long freeze = -1;
        if (!SetFileTime(handle, IntPtr.Zero, IntPtr.Zero, ref freeze)) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
    }
}
'@
        }
        [MlvImportFileTime]::FreezeLastWrite($Handle)
        return ''
    } catch { return $_.Exception.Message }
}

# r14 A5: replace the content of a host file this run holds locked (FileShare.None) WITHOUT truncating it first:
#   1. the new bytes are written in full to a sibling temp file (CreateNew) and flushed; its last-write time is set when one is given. A failure here (a full disk)
#      removes the temp file and throws; the host file was never written, so its bytes and timestamp are as they were (the next /XO import still repairs it).
#   2. the lock is released and File.Replace swaps the temp file in, keeping the old host file as a backup (one step; a failure throws with the host file intact).
#   3. the backup must be the bytes judged under the lock; when it is, the backup is removed ('replaced'). When it is not, someone saved in the instant between 2's
#      release and the swap, and their file (the interleaved save, now in the backup) is put back ('changed') through ONE handle on the host file opened FileShare.None
#      and held until the restore is verified (MINI3-CUTOVER-IMPORT-ROLLBACK-HANDLE-RENAME-1): under that handle the host file must still be this run's file (else a
#      later save is the newest, stays live, and the refusal is IMPORT_ROLLBACK_DEST_CHANGED); the interleaved save's bytes and last-write time are written through the
#      handle and read back through it; only then is the handle released and the backup removed. No File.Replace or Move touches the host path in the restore, and while
#      it runs an editor's save to the host file fails (the editor must save again). A restore that fails throws IMPORT_REPLACE_UNVERIFIED naming the backup, which is kept.
# Test seams (always $null in a real run): ImportWriteFaultHook runs halfway through writing the temp file (a throw stands for the disk failing);
# ImportAfterWriteHook runs once the bytes and the timestamp are written, while the host file is still locked (it stands for an editor saving);
# ImportRestoreWriteFaultHook runs halfway through the restore write (a throw stands for the disk failing during the restore).
function Set-ImportFileContentAtomic {
    param([string]$Dest, [byte[]]$Bytes, [Nullable[DateTime]]$WriteTimeUtc, [IO.FileStream]$Held, [byte[]]$JudgedBytes)
    $dir = Split-Path -Parent $Dest
    $base = Join-Path $dir ('.' + (Split-Path -Leaf $Dest) + '.mlvimport-' + $PID + '-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
    $tmp = "$base.tmp"; $bak = "$base.bak"
    $ts = $null
    try {
        $ts = [IO.File]::Open($tmp, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
        $half = [int][Math]::Floor($Bytes.Length / 2)
        $ts.Write($Bytes, 0, $half)
        if ($script:ImportWriteFaultHook) { & $script:ImportWriteFaultHook $Dest }
        $ts.Write($Bytes, $half, $Bytes.Length - $half)
        $ts.Flush($true)
        # r15 (pass 12 A4): this run's file is identified by its SHA-256 AND its last-write time, so the time is always set explicitly through the handle (the bundle
        # time when one is given, else now) and recorded; the rollback below compares both.
        $ourTime = $(if ($null -ne $WriteTimeUtc) { [datetime]$WriteTimeUtc } else { [DateTime]::UtcNow })   # (PowerShell unwraps the Nullable: no .Value)
        [IO.File]::SetLastWriteTimeUtc($ts.SafeFileHandle, $ourTime)
        $ourHash = Get-ImportBytesHash $Bytes
        $ts.Dispose(); $ts = $null
        if ($script:ImportAfterWriteHook) { & $script:ImportAfterWriteHook $Dest }
        # r14 pass 11 A4: the judged identity is the bytes AND the last-write time, read under the lock (an identical save with a newer time is a newer file)
        $judgedTime = [IO.File]::GetLastWriteTimeUtc($Held.SafeFileHandle)
        $swapFinal = Get-HandleFinalPath $Held.SafeFileHandle   # r1 adversary A4 sibling: the folder the backup must be removed from (read only; the swap below is unchanged)
        $swapDir = $(if ($swapFinal) { [IO.Path]::GetDirectoryName($swapFinal) } else { '' })
        $Held.Dispose()   # File.Replace cannot swap a file this run still holds open
        if ($script:ImportBeforeSwapHook) { & $script:ImportBeforeSwapHook $Dest }
        [IO.File]::Replace($tmp, $Dest, $bak, $true)
    } catch {
        $orig = $_
        if ($ts) { $ts.Dispose() }
        # r15 (pass 12 A6 sibling): the temp file's removal is proven; one that cannot be removed fails typed with its path
        if (Test-Path -LiteralPath $tmp) {
            $rm = Remove-FileVerified $tmp
            if (-not $rm.Deleted) { throw "IMPORT_TEMP_NOT_DELETED $($rm.Path) ($($rm.Why)) after: $($orig.Exception.Message)" }
        }
        throw $orig
    }
    if ($script:ImportAfterSwapHook) { & $script:ImportAfterSwapHook $Dest }
    # r14 pass 11 A5: every step after the swap is guarded; an error never deletes the backup (the host's previous file survives in it, named in the error).
    try {
        $was = [IO.File]::ReadAllBytes($bak)
        $wasTime = [IO.File]::GetLastWriteTimeUtc($bak)
    } catch { throw "IMPORT_REPLACE_UNVERIFIED $Dest (the previous host file is kept at $bak and could not be read back: $($_.Exception.Message))" }
    if ((Get-ImportBytesHash $was) -ceq (Get-ImportBytesHash $JudgedBytes) -and $wasTime -eq $judgedTime) {
        # r15 (pass 12 A6): the backup's removal is proven; one that cannot be removed fails typed with its path, never silently kept. r1 adversary A4 sibling: removed
        # through a handle whose final path is in the host file's folder (Remove-ImportBackupByHandle), never by a path a retargeted junction could send elsewhere.
        $rm = Remove-ImportBackupByHandle -Path $bak -ExpectDir $swapDir -ExpectHash (Get-ImportBytesHash $JudgedBytes) -ExpectTime $judgedTime
        if (-not $rm.Deleted) { throw "IMPORT_ROLLBACK_BACKUP_NOT_DELETED $($rm.Path) (the previous host file of $Dest could not be removed: $($rm.Why))" }
        return 'replaced'
    }
    # Someone saved between the release and the swap; their file is in $bak. MINI3-CUTOVER-IMPORT-ROLLBACK-HANDLE-RENAME-1: it is put back THROUGH ONE handle on the host
    # file, opened FileShare.None and held from the check below until the restore is read back and verified. While it is held no other process can write the host file,
    # rename a file over it or delete it (an editor's save at that instant fails, and the editor must save again), so the restore has no window. Nothing here calls
    # File.Replace or Move on $Dest. (The old rollback held FileShare Read|Delete and restored by PATH with File.Replace and a chain of compensating Replaces; that lock let
    # another process delete the host path and rename a new file in, and each compensating Replace was a new window.) A handle rename cannot replace a target this run holds
    # FileShare.None, and releasing that hold reopens the window, so the restore is a rewrite under the held handle. The interleaved save stays whole in $bak until the
    # restore is verified: a failed restore loses nothing, and the typed error names where it is.
    $h = $null
    try {
        try { $h = [IO.File]::Open($Dest, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None) }
        catch { throw "IMPORT_REPLACE_UNVERIFIED $Dest (an interleaved save is kept at $bak; the host file could not be locked to restore it: $($_.Exception.Message))" }
        # r1 adversary A4: where the held file really is (a junction or link in $Dest's path can be retargeted while it is held); the backup is removed only through a handle
        # whose final path lies in this same folder, and the restore counts only when $Dest still names this held file.
        $heldFinal = Get-HandleFinalPath $h.SafeFileHandle
        $heldDir = $(if ($heldFinal) { [IO.Path]::GetDirectoryName($heldFinal) } else { '' })
        $heldKey = ConvertTo-ImportPathKey $heldFinal
        # r1 adversary pass 2 A2: the held file must be the file THIS run's swap put at the host path (its final path, read while the host file was held before the swap).
        # A host path retargeted since then (a junction) can reach another file that happens to carry the same bytes and time; nothing is written to it.
        if (-not $heldKey -or -not [string]::Equals($heldKey, (ConvertTo-ImportPathKey $swapFinal), [StringComparison]::OrdinalIgnoreCase)) {
            throw "IMPORT_REPLACE_UNVERIFIED $Dest (an interleaved save is kept at $bak; the host path now reaches '$heldFinal', not the file this run swapped at '$swapFinal'; nothing was written)"
        }
        # r1 adversary pass 2 A3: from here, writes through $h never move the host file's last-write time, so any other time read through $h was set by another handle.
        $freezeWhy = Stop-ImportHandleWriteTimeUpdates $h.SafeFileHandle
        if ($freezeWhy) { throw "IMPORT_REPLACE_UNVERIFIED $Dest (an interleaved save is kept at $bak; the held host file's last-write time could not be pinned for the restore: $freezeWhy; nothing was written)" }
        $wasHash = Get-ImportBytesHash $was
        # r15 pass 13 A4: BEFORE anything is written, prove under the lock that the host path still holds this run's file (bytes AND time). When it does not, a save landed
        # after the swap: it is the newest and stays live; the interleaved save in $bak is older and superseded (removed, proven). Nothing is written.
        # r1 adversary A3: the proof is made twice, the second time right before the write (after the seams). The hold refuses every content change, but a handle opened for
        # attributes only (no share check applies to it) can still set the last-write time; such a file is a newer file by the identity rule and stays live.
        for ($chk = 0; $chk -lt 2; $chk++) {
            if ($chk -eq 1) {
                # test seams (always $null in a real run): an editor's save while the restore holds the host file. Every write shape is refused by the FileShare.None hold.
                if ($script:ImportBeforeRollbackHook) { & $script:ImportBeforeRollbackHook $Dest }
                if ($script:ImportBeforeAsideRestoreHook) { & $script:ImportBeforeAsideRestoreHook $Dest }
                if ($script:ImportBeforeUndoHook) { & $script:ImportBeforeUndoHook $Dest }
            }
            $cur = Read-ImportHeldBytes $h
            $curTime = [IO.File]::GetLastWriteTimeUtc($h.SafeFileHandle)
            if ((Get-ImportBytesHash $cur) -cne $ourHash -or $curTime -ne $ourTime) {
                $h.Dispose(); $h = $null
                $rm = Remove-ImportBackupByHandle -Path $bak -ExpectDir $heldDir -ExpectHash $wasHash -ExpectTime $wasTime
                $bakNote = $(if ($rm.Deleted) { 'the older interleaved save it superseded was removed' } else { "the older interleaved save could NOT be removed and is at $($rm.Path) ($($rm.Why))" })
                throw "IMPORT_ROLLBACK_DEST_CHANGED $Dest (a save landed after the swap and is kept live; $bakNote)"
            }
        }
        # the restore, through the held handle: the bytes, the length, a flush to disk, the interleaved save's own last-write time; then read back through the same handle
        $touchedTime = $null
        try {
            [void]$h.Seek(0, [IO.SeekOrigin]::Begin)
            $wHalf = [int][Math]::Floor($was.Length / 2)
            $h.Write($was, 0, $wHalf)
            if ($script:ImportRestoreWriteFaultHook) { & $script:ImportRestoreWriteFaultHook $Dest }
            $h.Write($was, $wHalf, $was.Length - $wHalf)
            $h.SetLength($was.Length)
            $h.Flush($true)
            # r1 adversary pass 2 A3: the time is pinned for this handle, so it is still this run's time unless another handle set it while the bytes were written
            $preSetTime = [IO.File]::GetLastWriteTimeUtc($h.SafeFileHandle)
            if ($preSetTime -ne $ourTime) { $touchedTime = $preSetTime; throw "the host file's last-write time was set to $($preSetTime.ToString('o')) by another handle while the restore held it" }
            [IO.File]::SetLastWriteTimeUtc($h.SafeFileHandle, $wasTime)
            $back = Read-ImportHeldBytes $h
            $backTime = [IO.File]::GetLastWriteTimeUtc($h.SafeFileHandle)
            $backHash = Get-ImportBytesHash $back
            if ($backHash -cne $wasHash) { throw "the host file read back as SHA-256 $backHash, not the interleaved save's SHA-256 $wasHash" }
        } catch {
            $restoreWhy = $_.Exception.Message
            # r1 adversary A1: a restore that fails part-way must not leave a partial write live (its new last-write time would make a later /XO import keep it). This run's
            # file (the bytes proven above, and its time, or the time another handle set on it) is written back through the SAME handle, still held, and read back; the
            # interleaved save stays whole in $bak.
            $undoTime = $(if ($null -ne $touchedTime) { [datetime]$touchedTime } else { $ourTime })
            $undoOk = $false; $undoNote = ''
            try {
                if ($script:ImportRestoreUndoFaultHook) { & $script:ImportRestoreUndoFaultHook $Dest }
                [void]$h.Seek(0, [IO.SeekOrigin]::Begin)
                $h.Write($cur, 0, $cur.Length)
                $h.SetLength($cur.Length)
                $h.Flush($true)
                [IO.File]::SetLastWriteTimeUtc($h.SafeFileHandle, $undoTime)
                $undoBack = Read-ImportHeldBytes $h
                if ((Get-ImportBytesHash $undoBack) -cne $ourHash -or [IO.File]::GetLastWriteTimeUtc($h.SafeFileHandle) -ne $undoTime) { throw 'it read back as a different file' }
                $undoOk = $true
                $undoNote = "; the host file holds this run's import copy again, whole"
            } catch {
                # r1 adversary pass 2 A1: both writes failed, so the host file may be partial. Its last-write time is set (a metadata call, which can still work when data
                # writes fail) to 1980-01-01T00:00:00Z, older than any bundle file, so the next /XO import replaces it instead of keeping it.
                $undoWhy = $_.Exception.Message
                $partialTime = [DateTime]::new(1980, 1, 1, 0, 0, 0, [DateTimeKind]::Utc)
                $sentNote = $(try { [IO.File]::SetLastWriteTimeUtc($h.SafeFileHandle, $partialTime); 'its last-write time was set to 1980-01-01T00:00:00Z so the next import replaces it' } catch { "its last-write time could not be set back either: $($_.Exception.Message)" })
                $undoNote = "; the host file may hold a PARTIAL write (putting this run's import copy back failed too: $undoWhy; $sentNote)"
            }
            if ($undoOk -and $null -ne $touchedTime) {
                # the file another handle re-timed is newer by the identity rule: it is live again (this run's bytes, that time), and the older interleaved save is superseded
                $h.Dispose(); $h = $null
                $rm = Remove-ImportBackupByHandle -Path $bak -ExpectDir $heldDir -ExpectHash $wasHash -ExpectTime $wasTime
                $bakNote = $(if ($rm.Deleted) { 'the older interleaved save it superseded was removed' } else { "the older interleaved save could NOT be removed and is at $($rm.Path) ($($rm.Why))" })
                throw "IMPORT_ROLLBACK_DEST_CHANGED $Dest (the host file's last-write time was changed by another handle while the restore held it; that file is kept live; $bakNote)"
            }
            throw "IMPORT_REPLACE_UNVERIFIED $Dest (the interleaved save is kept at $bak; restoring it through the held host file failed: $restoreWhy$undoNote)"
        }
        if ($backTime -ne $wasTime) {
            # r1 adversary pass 2 A3: another handle set the time after the restore set it. The live file holds the interleaved save's bytes, whole, with that newer time: it is
            # kept live as it is, and the backup (the same bytes) is removed.
            $h.Dispose(); $h = $null
            $rm = Remove-ImportBackupByHandle -Path $bak -ExpectDir $heldDir -ExpectHash $wasHash -ExpectTime $wasTime
            $bakNote = $(if ($rm.Deleted) { 'its backup was removed' } else { "its backup could NOT be removed and is at $($rm.Path) ($($rm.Why))" })
            throw "IMPORT_ROLLBACK_DEST_CHANGED $Dest (the interleaved save was restored, then another handle set its last-write time to $($backTime.ToString('o')); that file is kept live; $bakNote)"
        }
        # r1 adversary A4 / pass 2 A4: $Dest must still name the file just restored (a retargeted junction would leave the restore in a folder the host path no longer
        # reaches), proven before the backup is removed AND again after it, while the host file is still held: success is reported only from a check made after the last change.
        $nowId = Get-PathIdentity $Dest
        $nowFinal = $(if ($nowId) { "$($nowId.Final)" } else { '' })
        if (-not [string]::Equals((ConvertTo-ImportPathKey $nowFinal), $heldKey, [StringComparison]::OrdinalIgnoreCase)) {
            throw "IMPORT_REPLACE_UNVERIFIED $Dest (the interleaved save is kept at $bak; the host path no longer names the file the restore held: it was restored at '$heldFinal' and the host path resolves to '$nowFinal')"
        }
        if ($script:ImportRollbackBeforeCleanupHook) { & $script:ImportRollbackBeforeCleanupHook $Dest }
        $rm = Remove-ImportBackupByHandle -Path $bak -ExpectDir $heldDir -ExpectHash $wasHash -ExpectTime $wasTime
        $nowId2 = Get-PathIdentity $Dest
        $nowFinal2 = $(if ($nowId2) { "$($nowId2.Final)" } else { '' })
        if (-not [string]::Equals((ConvertTo-ImportPathKey $nowFinal2), $heldKey, [StringComparison]::OrdinalIgnoreCase)) {
            $where = $(if ($rm.Deleted) { "its backup was removed, so the restored file at '$heldFinal' is its only copy" } else { "it is also kept at $($rm.Path)" })
            throw "IMPORT_REPLACE_UNVERIFIED $Dest (the interleaved save was restored and verified at '$heldFinal', but the host path now resolves to '$nowFinal2'; $where)"
        }
        $h.Dispose(); $h = $null
        if (-not $rm.Deleted) { throw "IMPORT_ROLLBACK_BACKUP_NOT_DELETED $($rm.Path) (the interleaved save of $Dest was restored; its backup copy could not be removed: $($rm.Why))" }
        return 'changed'
    } catch {
        if ($_.Exception.Message -match '^IMPORT_[A-Z_]+ ') { throw }
        throw "IMPORT_REPLACE_UNVERIFIED $Dest (an interleaved save is kept at $bak; restoring it failed: $($_.Exception.Message))"
    } finally { if ($h) { $h.Dispose() } }
}

# One Import copy that refuses credential-bearing files (r3 A5) and replaces nothing it has not judged under a lock (r11 S-B2). Reads the same switches the
# robocopy calls used (/E /S /XF <names or full paths> /XD <full paths> /XO /XN /XC); robocopy itself no longer writes a host file here.
#   inspection (Get-ImportCredentialSkips): the bundle files and host files that already carry a credential are skipped up front, each logged as
#       IMPORT_SKIPPED_CREDENTIAL_FILE;
#   copy (Copy-ImportFileLocked): a host file that cannot be locked, or that gained a credential since the inspection, is skipped with
#       IMPORT_DEST_CHANGED_SKIPPED <path> and the run fails (exit 1).
function Invoke-ImportRobocopy {
    param([string]$From, [string]$To, [string[]]$Extra = @())
    # r12 A4: every path is normalised once, here: the tree walk below slices FullName values (always normalised) by the length of $From, and the /XF /XD paths are compared
    # with those same FullName values, so a '..' or '.' part in -StateRoot or the bundle path must not survive.
    $From = [IO.Path]::GetFullPath($From); $To = [IO.Path]::GetFullPath($To)
    $skips = @(Get-ImportCredentialSkips -SourceDir $From -DestDir $To)
    foreach ($s in $skips) {
        $script:ImportSkippedDest.Add($s.Dest)   # r6: registered before its line is logged (Write-LogSafe: a log that cannot be written never interrupts the copy)
        Write-LogSafe "IMPORT_SKIPPED_CREDENTIAL_FILE $($s.Dest) ($($s.Reason); the bundle copy $($s.Source) was not applied)" 'WARN'
    }
    if (-not (Test-Path -LiteralPath $From)) { Write-LogSafe "  (absent, skipped) $From" 'WARN'; return }
    $xfNames = [System.Collections.Generic.List[string]]::new(); $xfPaths = [System.Collections.Generic.List[string]]::new(); $xdPaths = [System.Collections.Generic.List[string]]::new()
    $recurse = $false; $exN = $false; $exO = $false; $exC = $false; $mode = ''
    foreach ($tok in $Extra) {
        if ($tok.StartsWith('/')) {
            $mode = ''
            switch -Regex ($tok.ToUpperInvariant()) { '^/(E|S)$' { $recurse = $true } '^/XN$' { $exN = $true } '^/XO$' { $exO = $true } '^/XC$' { $exC = $true } '^/XF$' { $mode = 'F' } '^/XD$' { $mode = 'D' } }
        }
        elseif ($mode -eq 'F') { if ($tok -match '[\\:]') { $xfPaths.Add([IO.Path]::GetFullPath($tok).TrimEnd('\')) } else { $xfNames.Add($tok) } }
        elseif ($mode -eq 'D') { $xdPaths.Add($(if ($tok -match '[\\:]') { [IO.Path]::GetFullPath($tok).TrimEnd('\') } else { $tok })) }
    }
    # Test seam: runs between the inspection above and the replace below (the window an editor can save a credential into). Null in every real run.
    if ($script:ImportBeforeReplaceHook) { & $script:ImportBeforeReplaceHook $From $To }
    $skipSet = @{}
    $neverSet = @{}   # r4: the destinations Import deliberately never writes (Get-ImportCredentialSkips NeverReplaced): the backup gate below has nothing to judge for them
    foreach ($s in $skips) { $skipSet[$s.Source.ToLowerInvariant()] = $true; if ($s.NeverReplaced) { $neverSet[$s.Source.ToLowerInvariant()] = $true } }
    $n = @{ created = 0; replaced = 0; kept = 0; skipped = 0; failed = 0 }
    $root = $From.TrimEnd('\')
    $stack = [System.Collections.Generic.Stack[string]]::new()
    $stack.Push($root)
    while ($stack.Count) {
        $dir = $stack.Pop()
        $rel = $(if ($dir -ieq $root) { '' } else { Get-RelativeUnder $root $dir })
        $destDir = $(if ($rel) { Join-Path $To $rel } else { $To })
        try { [void][IO.Directory]::CreateDirectory($destDir) }
        catch { $n.failed++; Add-TypedFailure -Failure "IMPORT_COPY_FAILED $destDir" -Line "IMPORT_COPY_FAILED $destDir :: $($_.Exception.Message)"; continue }
        foreach ($e in @(Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue)) {
            if ($e.Attributes -band [IO.FileAttributes]::ReparsePoint) { continue }   # /XJ
            if ($e.PSIsContainer) {
                $skipDir = $false
                foreach ($x in $xdPaths) { if ($x -match '[\\:]') { if ($e.FullName.TrimEnd('\') -ieq $x) { $skipDir = $true } } elseif ($e.Name -like $x) { $skipDir = $true } }
                if ($recurse -and -not $skipDir) { $stack.Push($e.FullName) }
                continue
            }
            $skipFile = $false   # excluded by /XF; the inspection's credential skips are $inSkipSet (the backup judgement below runs for those too)
            foreach ($x in $xfNames) { if ($e.Name -like $x) { $skipFile = $true } }
            foreach ($x in $xfPaths) { if ($e.FullName -ieq $x) { $skipFile = $true } }
            if ($skipFile) { continue }
            $inSkipSet = $skipSet.ContainsKey($e.FullName.ToLowerInvariant())
            $dest = Join-Path $destDir $e.Name
            # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1: an existing host file that has no pre-import backup is not replaced (it is left byte for byte as it is) and the run fails. It is
            # judged BEFORE the credential skips (a host file whose bytes cannot be read is skipped there, silently) and only when the copy rules WOULD replace it (a file /XO keeps, even a held
            # one, is not a failure). Copy-ImportFileLocked makes the same judgement again under its lock, on the bytes it is about to replace.
            # r4: a destination Import deliberately never writes (an excluded bundle file, or a host file it never replaces: $neverSet) has no backup to judge.
            $isNever = $neverSet.ContainsKey($e.FullName.ToLowerInvariant())
            $srcVerdict = $null; $hostLen = -1   # r6: the early source judgement (Get-ImportEarlySourceVerdict), made at most once per file, and the host file's length where it is known
            # the inspection skipped this file for what the HOST file held (unreadable; the one skip that is not deliberate), and that host file is gone before the gate even looks: create the bundle copy
            # r5 (sol r4 B1): ONE existence probe feeds both decisions. Two probes let a host file that was there for the first and gone for the second keep its stale "unreadable" skip while the
            # gate below was never entered, so the bundle copy was dropped with no record at all. A host file that is gone is re-probed once more right before the skip is honoured (below).
            $destThere = Test-ImportHostFileExists $dest
            if ($inSkipSet -and -not $isNever -and -not $destThere) { $inSkipSet = $false }
            if (-not $isNever -and $destThere) {
                $gap = Get-ImportBackupGap -Dest $dest
                if ($script:ImportAfterHostProbeHook) { & $script:ImportAfterHostProbeHook $dest }   # test seam (null in a real run): the host file goes away right after the existence probe
                # r4: ONE FileInfo, Exists read first: a host file that is gone by now is a CREATION (Copy-ImportFileLocked CreateNew), not a replacement; a missing file's timestamp reads
                # 1601-01-01 (older than any bundle file) and would otherwise be refused as an unavailable backup. A metadata read that throws is a replacement only while the file is still there.
                $hostGone = $false; $wouldReplace = $true
                try {
                    $di = [IO.FileInfo]::new($dest)
                    if (-not $di.Exists) { $hostGone = $true; $wouldReplace = $false }
                    elseif ($gap) { $hostLen = $di.Length; $wouldReplace = Test-ImportReplaces -Source $e -Dest $di -ExcludeNewer $exN -ExcludeOlder $exO -ExcludeChanged $exC }
                } catch { $hostGone = -not [IO.File]::Exists($dest); $wouldReplace = -not $hostGone }
                # the inspection skipped this file for what the HOST file held (unreadable); that file is gone, so there is nothing left to skip for and the bundle copy is created
                if ($hostGone) { $inSkipSet = $false }
                if ($gap -and $wouldReplace) {
                    # a bundle file the copy itself will skip (it grew past the limit, or gained a credential, after the inspection) replaces nothing either: judged on the bytes as they are now
                    # r5 (sol r4 B2): a bundle file that cannot be READ here is not a backup problem: the copy below reads it again and names the cause (IMPORT_COPY_FAILED), so it is left to the copy
                    $srcVerdict = Get-ImportEarlySourceVerdict -Source $e -HostLength $hostLen
                    # r6 (sol r5 B4): the host file is looked at AGAIN after the (slow) source read: one that went away during it is a creation (Copy-ImportFileLocked CreateNew), not a refusal.
                    # A direct existence call, not Test-ImportHostFileExists: the r5 probe count (one probe feeds both decisions) is unchanged.
                    # r6 (adversary pass 2 A4): and the copy rules are judged AGAIN on that fresh look: a host file saved newer during the read is a keep (the copy compares it afresh), not a refusal
                    $stillReplaces = $false
                    try { $di2 = [IO.FileInfo]::new($dest); $stillReplaces = ($di2.Exists -and (Test-ImportReplaces -Source $e -Dest $di2 -ExcludeNewer $exN -ExcludeOlder $exO -ExcludeChanged $exC)) } catch { $stillReplaces = [IO.File]::Exists($dest) }
                    if (-not $srcVerdict.Why -and -not $srcVerdict.ReadFailed -and $stillReplaces) {
                        $n.skipped++
                        $script:ImportSkippedDest.Add($dest)
                        Add-TypedFailure -Failure "IMPORT_BACKUP_UNAVAILABLE_NOT_REPLACED $dest" -Line "IMPORT_BACKUP_UNAVAILABLE_NOT_REPLACED $dest ($gap, so the host file was left as it is; the bundle copy $($e.FullName) was not applied)"
                        continue
                    }
                }
            }
            # r5: the skip for an UNREADABLE host file is honoured only while that host file is still there at this last look: one that went away at any point since the inspection is a creation
            if ($inSkipSet -and -not $isNever -and -not (Test-ImportHostFileExists $dest)) { $inSkipSet = $false }
            # r6 (sol r5 B3): the skip for an unreadable HOST file says nothing about the BUNDLE file. A bundle file that is damaged or cannot be read is still a failure of its own (the copy below
            # judges it first and names it: IMPORT_SOURCE_DAMAGED_NOT_REPLACED or IMPORT_COPY_FAILED, the host file untouched), so the stale host skip is not allowed to hide it.
            if ($inSkipSet -and -not $isNever) {
                if ($null -eq $srcVerdict) {
                    # the host file's length is metadata (known although its data cannot be read): a zero-byte bundle file over it is a damaged source (adversary pass 1 A2)
                    try { $hostLen = ([IO.FileInfo]::new($dest)).Length } catch { $hostLen = -1 }
                    $srcVerdict = Get-ImportEarlySourceVerdict -Source $e -HostLength $hostLen
                }
                if ($srcVerdict.ReadFailed -or ($srcVerdict.Why -and $srcVerdict.Why.StartsWith('bundle file is damaged'))) { $inSkipSet = $false }
                # r7 (adversary pass 1 A6): the source read above is a new moment: a host file that went away DURING it is a creation, not a skip (the look at the top of this block is older than the read)
                if ($inSkipSet -and -not (Test-ImportHostFileExists $dest)) { $inSkipSet = $false }
            }
            if ($inSkipSet) { continue }
            try { $r = Copy-ImportFileLocked -Source $e -Dest $dest -ExcludeNewer $exN -ExcludeOlder $exO -ExcludeChanged $exC }
            catch { $n.failed++; Add-TypedFailure -Failure "IMPORT_COPY_FAILED $dest" -Line "IMPORT_COPY_FAILED $dest :: $($_.Exception.Message)"; continue }
            switch ($r.Result) {
                'created' { $n.created++; $script:ImportAppliedDest.Add($dest) }
                'replaced' { $n.replaced++; $script:ImportAppliedDest.Add($dest) }
                'kept' { $n.kept++ }
                'source-credential' {
                    $n.skipped++
                    $script:ImportSkippedDest.Add($dest)
                    Write-LogSafe "IMPORT_SKIPPED_CREDENTIAL_FILE $dest ($($r.Why); the bundle copy $($e.FullName) was not applied)" 'WARN'
                }
                'source-damaged' {
                    # r5 (sol r4 B3): a bundle settings.json that is not a JSON object: a typed failure (exit 1), the host file untouched
                    $n.skipped++
                    $script:ImportSkippedDest.Add($dest)
                    Add-TypedFailure -Failure "IMPORT_SOURCE_DAMAGED_NOT_REPLACED $dest" -Line "IMPORT_SOURCE_DAMAGED_NOT_REPLACED $dest ($($r.Why); the host file was left as it is, the bundle copy $($e.FullName) was not applied)"
                }
                'backup-unavailable' {
                    $n.skipped++
                    $script:ImportSkippedDest.Add($dest)
                    Add-TypedFailure -Failure "IMPORT_BACKUP_UNAVAILABLE_NOT_REPLACED $dest" -Line "IMPORT_BACKUP_UNAVAILABLE_NOT_REPLACED $dest ($($r.Why), so the host file was left as it is; the bundle copy $($e.FullName) was not applied)"
                }
                'changed' {
                    $n.skipped++
                    $script:ImportSkippedDest.Add($dest)
                    Add-TypedFailure -Failure "IMPORT_DEST_CHANGED_SKIPPED $dest" -Line "IMPORT_DEST_CHANGED_SKIPPED $dest ($($r.Why); the host file was left as it is, the bundle copy $($e.FullName) was not applied)"
                }
            }
        }
    }
    Write-LogSafe "  import copy $From -> $To : created $($n.created), replaced $($n.replaced), kept $($n.kept) (older or the same), skipped $($n.skipped), failed $($n.failed)"
}

$script:ImportSkippedDest = [System.Collections.Generic.List[string]]::new()
$script:ImportSnapshotOwned = $null   # r7: the snapshot folder the current step created itself (New-ImportSnapshot); the failure cleanup removes only that
$script:NativeKillHook = $null; $script:NativeStopWaitSec = $null; $script:NativeOutputGraceSec = $null   # r7: test seams of Invoke-Native -TimeoutSec (a kill that fails; the waits after it); unset = the real behaviour
$script:ImportExpandDone = $false     # r6: set by the 'Expand' step itself, once tar ended without a failure (Invoke-PhaseImport)
$script:ImportSnapshotDone = $false   # r6: set by the 'Snapshot' step itself, once the snapshot was made completely
$script:ImportBackupLastWhy = ''      # r6: the cause Copy-CleanBackupFile recorded for its last failure (named in IMPORT_BACKUP_FAILED)
# IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1 (r3): the replace of a backed-up host file is tied to the backup that WAS made, not to a probe of whether one failed. All three are
# keyed by the full path (case-insensitive) and cleared at the start of the Import backup step:
#   ImportBackupProtected          the host files that step is about to back up (CLAUDE.md and settings.json under ~/.claude), whether or not they exist at that moment;
#   ImportBackupHash               protected path -> SHA-256 of the bytes Copy-CleanBackupFile wrote to the backup (only a backup that was written is recorded);
#   ImportBackupCredentialSkipped  protected paths deliberately not backed up because they carry a credential (Import never replaces those; they stay a WARN skip).
# A protected host file is replaced only while it is locked and its bytes still equal the backed-up bytes (Get-ImportBackupGap); with no backup, or a changed file, it is left as it is.
$script:ImportBackupProtected = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
$script:ImportBackupHash = [System.Collections.Generic.Dictionary[string, string]]::new([System.StringComparer]::OrdinalIgnoreCase)
$script:ImportBackupCredentialSkipped = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
# r4: protected path -> a read handle on the backup FILE that was written for it, opened FileShare.Read (nothing else can delete, rename or write it) and held from the moment the backup
# was written until the copy step ends (Close-ImportBackupHandles). A stored hash alone does not prove the copy still exists: a backup removed after it was made would leave the swap, and
# the cleanup of its own rollback copy, with no copy of the old bytes anywhere. The replace reads the bytes back through this handle under the host lock.
$script:ImportBackupHandle = [System.Collections.Generic.Dictionary[string, IO.FileStream]]::new([System.StringComparer]::OrdinalIgnoreCase)
$script:ImportAfterHostProbeHook = $null   # r4 test seam, called with the host path right after the backup gate's existence probe (always $null in a real run)
# r5 test seam: called with (path, result) right after EVERY host-file existence probe of the Import copy loop (always $null in a real run): a host file that goes away between two probes
$script:ImportExistsProbeHook = $null
function Test-ImportHostFileExists {
    param([string]$Path)
    $r = [IO.File]::Exists($Path)
    if ($script:ImportExistsProbeHook) { & $script:ImportExistsProbeHook $Path $r }
    return $r
}

# r6 test seam: called with the bundle file's path right after the backup gate's (early) read of that file (always $null in a real run): the host file goes away while the gate reads a bundle file
$script:ImportAfterEarlySourceReadHook = $null
# r6: the ONE early judgement of a bundle file (the gate and the stale host skip both use it): @{ Why; ReadFailed }. Why = the reason the copy will not apply it ('' = it will), as
# Get-ImportSourceBytesRefusal judges it; ReadFailed = the file could not be read at all (the copy reads it again and names the cause, IMPORT_COPY_FAILED).
function Get-ImportEarlySourceVerdict {
    param([IO.FileInfo]$Source, [long]$HostLength = -1)
    $why = ''; $readFailed = $false
    try { $why = $(if ($Source.Length -gt 26214400) { 'bundle file larger than the scan limit' } else { Get-ImportSourceBytesRefusal -Bytes ([IO.File]::ReadAllBytes($Source.FullName)) -Name $Source.Name -HostLength $HostLength }) } catch { $readFailed = $true }
    if ($script:ImportAfterEarlySourceReadHook) { & $script:ImportAfterEarlySourceReadHook $Source.FullName }
    return @{ Why = $why; ReadFailed = $readFailed }
}

function Close-ImportBackupHandles {
    foreach ($k in @($script:ImportBackupHandle.Keys)) { try { $script:ImportBackupHandle[$k].Dispose() } catch { } }
    $script:ImportBackupHandle.Clear()
}

# r6: the folder a drive letter was SUBSTituted for ('X:\' -> 'C:\Fixture'), or $null (an ordinary drive, a network drive, anything that cannot be asked). QueryDosDevice answers '\??\C:\Fixture'.
function Get-ImportSubstTarget {
    param([string]$Root)
    try {
        if ($Root -notmatch '^[A-Za-z]:\\$') { return $null }
        if (-not ('MlvDosDevice' -as [type])) {
            Add-Type -TypeDefinition @'
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class MlvDosDevice {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern uint QueryDosDevice(string lpDeviceName, StringBuilder lpTargetPath, uint ucchMax);
    public static string Query(string drive) {
        StringBuilder sb = new StringBuilder(1024);
        if (QueryDosDevice(drive, sb, (uint)sb.Capacity) == 0) { return null; }
        string s = sb.ToString();
        int i = s.IndexOf('\0');
        return i >= 0 ? s.Substring(0, i) : s;
    }
}
'@
        }
        $t = [MlvDosDevice]::Query($Root.Substring(0, 2))
        if ($t -and $t.StartsWith('\??\') -and $t.Length -gt 7 -and $t.Substring(4) -match '^[A-Za-z]:\\') { return $t.Substring(4) }
    } catch { }
    return $null
}

# r4: the path a file REALLY is: every part that is a junction or symbolic link is resolved (GetFullPath only tidies the text), so the backup registries are keyed by the physical host file
# and a destination reached through a link (a junction under the state root onto ~/.claude) is still the protected file. A part that cannot be resolved stays as written.
function Get-ImportRealPath {
    param([string]$Path, [int]$Depth = 0)
    $full = [IO.Path]::GetFullPath($Path)
    if ($Depth -gt 8) { return $full }
    try {
        $root = [IO.Path]::GetPathRoot($full)
        # r6 (adversary pass 2 A2): a SUBST drive is an alias of a folder, and nothing below the drive root shows it (no reparse point): the drive's target is substituted for the root, so a protected file
        # reached through the alias drive is keyed by its physical path, as one reached through a junction is.
        $sub = Get-ImportSubstTarget $root
        if ($sub) { return (Get-ImportRealPath (Join-Path $sub $full.Substring($root.Length)) ($Depth + 1)) }
        # r7 (adversary pass 1 A5): a share of THIS machine is an alias of a local folder too (\\localhost\Fixture\a is D:\Fixture\a): the share's local path is substituted, so a protected file reached
        # through a loopback share is keyed by its physical path. A share of another machine is not this host's file and stays as it is.
        $um = [regex]::Match($full, '^\\\\([^\\?]+)\\([^\\]+)(\\.*)?$')
        if ($um.Success -and (@('localhost', '127.0.0.1', '::1', '.', "$env:COMPUTERNAME") -contains $um.Groups[1].Value)) {
            $shareName = $um.Groups[2].Value.Replace("'", "''")
            $share = @(Get-CimInstance -ClassName Win32_Share -Filter "Name='$shareName'" -ErrorAction Stop)
            if ($share.Count -eq 1 -and $share[0].Path) { return (Get-ImportRealPath ([IO.Path]::Combine($share[0].Path, $um.Groups[3].Value.TrimStart('\'))) ($Depth + 1)) }
        }
        $cur = $root
        foreach ($part in @($full.Substring($root.Length).Split([char[]]@('\', '/'), [StringSplitOptions]::RemoveEmptyEntries))) {
            $next = Join-Path $cur $part
            $attr = $null
            try { $attr = [IO.File]::GetAttributes($next) } catch { $attr = $null }
            if ($null -ne $attr -and ($attr -band [IO.FileAttributes]::ReparsePoint)) {
                $t = $null
                try { $t = $(if ($attr -band [IO.FileAttributes]::Directory) { [IO.DirectoryInfo]::new($next).ResolveLinkTarget($true) } else { [IO.FileInfo]::new($next).ResolveLinkTarget($true) }) } catch { $t = $null }
                if ($t) { $next = Get-ImportRealPath $t.FullName ($Depth + 1) }
            }
            $cur = $next
        }
        return $cur
    } catch { return $full }
}

# Why a protected host file may not be replaced, or '' when nothing stands in the way (an unprotected path is always ''). Without -HeldBytes (the early check, no lock yet): a protected
# file with neither a recorded backup nor a credential skip has no backup. With -HeldBytes (the bytes read under the replace's lock): the recorded backup must be of exactly those bytes.
function Get-ImportBackupGap {
    param([string]$Dest, [byte[]]$HeldBytes = $null)
    if ($script:ImportBackupProtected.Count -eq 0) { return '' }
    # r4 (pass 2 A1): protected by its PHYSICAL path or by the path as it was registered (both are registered): a directory renamed away and a link put in its place after the backup
    # step does not make the destination an unprotected one, and the backup recorded for the registered file no longer matches the file now found there.
    $full = $null
    foreach ($k in @((Get-ImportRealPath $Dest), [IO.Path]::GetFullPath($Dest))) { if ($script:ImportBackupProtected.Contains($k)) { $full = $k; break } }
    if (-not $full) { return '' }
    $has = $script:ImportBackupHash.ContainsKey($full)
    if ($null -eq $HeldBytes) {
        if ($has -or $script:ImportBackupCredentialSkipped.Contains($full)) { return '' }
        return 'no pre-import backup of this host file was made'
    }
    if (-not $has) { return 'no pre-import backup of this host file was made' }
    if ($script:ImportBackupHash[$full] -cne (Get-ImportBytesHash $HeldBytes)) { return 'the host file changed after its pre-import backup was made (the backup holds older bytes)' }
    # r4: the backup file itself must still be there and still hold those bytes: it is read now, under the lock, through the handle that has kept it from being deleted since it was written
    # (any read failure fails closed)
    if (-not $script:ImportBackupHandle.ContainsKey($full)) { return 'the pre-import backup file of this host file is not held' }
    try { $bb = Read-ImportHeldBytes $script:ImportBackupHandle[$full] } catch { return "the pre-import backup file of this host file can no longer be read ($($_.Exception.Message))" }
    if ($script:ImportBackupHash[$full] -cne (Get-ImportBytesHash $bb)) { return 'the pre-import backup file of this host file no longer holds the bytes that were backed up' }
    return ''
}
# r12 pass 9 B3: every destination a copy actually wrote ('created' or 'replaced' by Copy-ImportFileLocked), normalised paths. The settings.json profile rewrite reads this, not a
# timestamp sampled before the copy: a file the copy KEPT (a newer or an identical host file) is the host's own and is never rewritten.
$script:ImportAppliedDest = [System.Collections.Generic.List[string]]::new()
$script:ImportSettingsApplied = $false
# Test seam for r11 S-B2 (see Invoke-ImportRobocopy): a scriptblock called with (From, To) between the inspection and the replace. Always $null in a real run.
$script:ImportBeforeReplaceHook = $null
# Test seams for r12 A3 / A5: a scriptblock called with the destination path (a) after Copy-ImportFileLocked wrote the bytes and set the timestamps, while the host file is still
# locked; (b) after the settings.json profile rewrite read the file, before it writes. Both stand for an editor saving into the host file; always $null in a real run.
$script:ImportAfterWriteHook = $null
$script:ImportSettingsRewriteHook = $null
# Test seam for r14 A5 (Set-ImportFileContentAtomic): a scriptblock called with the destination path halfway through writing the replacement; a throw stands for the write
# failing (a full disk). Always $null in a real run.
$script:ImportWriteFaultHook = $null
# Test seams for r14 pass 11 A4 / A5: called with the destination path (a) after the host file's lock is released and before File.Replace, (b) right after File.Replace.
# Both stand for an editor saving in that instant. Always $null in a real run.
$script:ImportBeforeSwapHook = $null
$script:ImportAfterSwapHook = $null
# Test seams for the rollback (MINI3-CUTOVER-IMPORT-ROLLBACK-HANDLE-RENAME-1): ImportBeforeRollbackHook, ImportBeforeAsideRestoreHook and ImportBeforeUndoHook are called in
# that order with the destination path while the restore holds the host file (FileShare.None), right before it writes the interleaved save back. Each stands for an editor's
# save while the restore holds the host file (an in-place write, a rename-over, or a delete-then-rename): every shape is refused by the hold. ImportRestoreWriteFaultHook is
# called halfway through the restore write; a throw stands for the disk failing. They MUST be initialised here (r19 pass 22 A6): the script runs under strict mode, and an
# unset script variable read in the rollback throws. Always $null in a real run.
$script:ImportBeforeRollbackHook = $null
$script:ImportBeforeAsideRestoreHook = $null
$script:ImportBeforeUndoHook = $null
$script:ImportRestoreWriteFaultHook = $null
# r1 adversary pass 2 test seams (always $null in a real run): ImportRestoreUndoFaultHook runs before the write that puts this run's file back after a failed restore (a throw
# stands for that write failing too); ImportRollbackBeforeCleanupHook runs after the host path is proven to name the restored file and before the backup is removed.
$script:ImportRestoreUndoFaultHook = $null
$script:ImportRollbackBeforeCleanupHook = $null

# r12 A3: the settings.json profile rewrite (VIRTUAL-TEN profile -> this profile) as ONE locked read-judge-write on the host file, the same discipline as
# Copy-ImportFileLocked: the file is opened exclusively (FileShare.None), read, judged by Test-CredentialText, and written back through the SAME handle. It used to be
# ReadAllText then WriteAllText, so an editor saving a credential between the two had it overwritten with the older clean text.
# Returns @{ Result = 'rewritten'|'changed'; Why }. 'changed' (cannot be locked, larger than the scan limit, carries a credential) leaves the file as it is and records the
# typed IMPORT_DEST_CHANGED_SKIPPED <path> failure.
function Update-ImportedSettingsLocked {
    param([string]$Path, [string]$FromProfile, [string]$ToProfile, [long]$MaxScanBytes = 26214400)
    $fs = $null
    $why = ''
    # r14 A4: the identity of what the Import copy wrote to this file (Register-ImportAppliedIdentity); none = the copy did not write it, so it is not rewritten.
    $expect = $script:ImportAppliedIdentity[([IO.Path]::GetFullPath($Path)).ToLowerInvariant()]
    try {
        try { $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None) }
        catch { $why = "host file cannot be locked for the rewrite ($($_.Exception.Message))" }
        if (-not $why) {
            if ($fs.Length -gt $MaxScanBytes) { $why = 'host file larger than the scan limit' }
            else {
                $orig = Read-ImportHeldBytes $fs
                $text = ConvertFrom-ImportBytes $orig
                if (Test-CredentialText $text) { $why = 'host file carries a credential' }
                # r14 A4: re-read under the lock, right before the rewrite: the bytes and the last-write time must still be what the copy wrote. An editor's save after
                # the copy released its lock (a newer host file) is kept, and the refusal is typed.
                elseif (-not $expect) { $why = 'no record of the Import copy writing this file' }
                elseif ((Get-ImportBytesHash $orig) -cne $expect.Hash -or [IO.File]::GetLastWriteTimeUtc($fs.SafeFileHandle) -ne $expect.WriteTimeUtc) { $why = 'host file changed after the Import copy wrote it (the newer save is kept)' }
            }
        }
        if (-not $why) {
            if ($script:ImportSettingsRewriteHook) { & $script:ImportSettingsRewriteHook $Path }
            $new = $text.Replace(($FromProfile -replace '\\', '/'), ($ToProfile -replace '\\', '/')).Replace(($FromProfile -replace '\\', '\\'), ($ToProfile -replace '\\', '\\'))
            $bytes = [Text.UTF8Encoding]::new($false).GetBytes($new)
            # r14 A5: never truncate first (Set-ImportFileContentAtomic): a write that fails leaves the bytes and the timestamp as they were, and throws.
            $swap = Set-ImportFileContentAtomic -Dest ([IO.Path]::GetFullPath($Path)) -Bytes $bytes -WriteTimeUtc $null -Held $fs -JudgedBytes $orig
            $fs = $null
            if ($swap -ceq 'replaced') { return @{ Result = 'rewritten' } }
            $why = 'host file was saved while the rewrite ran (that save was put back)'
        }
    } finally { if ($fs) { $fs.Dispose() } }
    Add-TypedFailure -Failure "IMPORT_DEST_CHANGED_SKIPPED $Path" -Line "IMPORT_DEST_CHANGED_SKIPPED $Path ($why; the settings.json profile rewrite was not applied, the host file was left as it is)"
    return @{ Result = 'changed'; Why = $why }
}

# r10 pass 7 A2: read the file ONCE, judge those bytes, and write those same bytes (a host editor saving a credential between a check and a Copy-Item
# can no longer put it into the backup). $true = written; $false = carries a credential, unreadable, or could not be written (nothing is left behind).
function Copy-CleanBackupFile {
    param([string]$Path, [string]$DestinationDir)
    $dest = Join-Path $DestinationDir (Split-Path -Leaf $Path)
    $ws = $null
    try {
        $bytes = [IO.File]::ReadAllBytes($Path)
        $sr = [IO.StreamReader]::new([IO.MemoryStream]::new($bytes), [Text.Encoding]::UTF8, $true)
        try { $text = $sr.ReadToEnd() } finally { $sr.Dispose() }
        if (Test-CredentialText $text) { [void]$script:ImportBackupCredentialSkipped.Add((Get-ImportRealPath $Path)); return $false }
        [void][IO.Directory]::CreateDirectory($DestinationDir)
        # r16 (adversary pass 15 A4 sibling): written through a handle that can also delete it (New-OwnedFileStream), so a failed write takes back exactly this file
        # r6 (sol r5 B7): a backup is NEVER overwritten (CreateNew). The phases of one run share the stamp, so a second Import phase finds the first phase's backup of the same file at this name (the only
        # copy of the original host bytes, as the file it backs up now holds the first phase's bytes); it is written beside it as <name>.2, .3, ... A directory (or anything else that is not a file) at the name
        # is not a collision: CreateNew throws and the backup fails, as before.
        $backupName = $dest; $ws = $null
        for ($k = 1; $k -le 99 -and -not $ws; $k++) {
            $cand = $(if ($k -eq 1) { $backupName } else { "$backupName.$k" })
            if ([IO.File]::Exists($cand)) { continue }
            try { $ws = New-OwnedFileStream -Path $cand -Mode ([IO.FileMode]::CreateNew); $dest = $cand }
            catch [System.IO.IOException] { if (-not [IO.File]::Exists($cand)) { throw } }   # a file that appeared since the look is a collision: the next name
        }
        if (-not $ws) { throw "no unused backup file name beside $backupName (an earlier backup of it was kept, never overwritten)" }
        $ws.Write($bytes, 0, $bytes.Length); $ws.Flush()
        $ws.Dispose(); $ws = $null
        # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1 (r3): what was backed up is recorded by its bytes; Import replaces this host file only while it still holds exactly these bytes.
        # r4: the backup file is held open (FileShare.Read: no delete, rename or write by anyone else) from here until the copy step ends, and what it holds is proven to be the bytes just written.
        # (A reader-compatible hold needs a second handle opened after the writer closes: a writer handle with write or delete access forces every other opener to share write or delete. When another
        # process takes the file in that instant the open below fails and the backup is NOT registered: the host file is kept and the typed backup failure stands; adversary pass 2 A7, DISTINGUISHed.)
        $keep = [IO.File]::Open($dest, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
        try {
            if ((Get-ImportBytesHash (Read-ImportHeldBytes $keep)) -cne (Get-ImportBytesHash $bytes)) { throw 'the backup file changed as it was written' }
        } catch { $keep.Dispose(); throw }
        $realKey = Get-ImportRealPath $Path
        $script:ImportBackupHash[$realKey] = (Get-ImportBytesHash $bytes)
        $script:ImportBackupHandle[$realKey] = $keep
        return $true
    } catch {
        $backupWhy = $_.Exception.Message
        $script:ImportBackupLastWhy = $backupWhy   # r6 (adversary pass 2 A14): named in the IMPORT_BACKUP_FAILED line the caller logs
        # r15 (pass 12 A6 sibling): a partly written backup copy is removed and the removal is proven; one that cannot be removed is a typed failure of the run.
        # r16 (adversary pass 15 A4 sibling): removed THROUGH the held handle, never by pathname: a failure before this run opened $dest (an unreadable source) deletes
        # nothing, and a file another process saved at $dest after a release can never be the one deleted.
        if ($ws) {
            $held = $ws; $ws = $null
            $rmWhy = Remove-OwnedFileByHandle $held
            if ($rmWhy) {
                Add-TypedFailure -Failure "IMPORT_BACKUP_NOT_DELETED $dest" -Line "IMPORT_BACKUP_NOT_DELETED $dest ($rmWhy)"
            }
        }
        # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1: a failed backup records NOTHING here (r3: no probe of the path, which a file coming back or going away could fool). The absence of a
        # recorded backup hash is what keeps Import from replacing the file (Get-ImportBackupGap).
        # r4: the cause is named in the log (a read that failed, a folder at the backup name, a sharing violation), AFTER the cleanup above and guarded: the log itself can fail (a full disk),
        # and that must never skip the removal of a half-written backup or turn this typed false into a throw.
        try { Write-Log "  (backup of $Path failed: $backupWhy)" 'WARN' } catch { }
        return $false
    }
}

function Invoke-PhaseImport {
    if (-not (Test-Path -LiteralPath $BundlePath)) {
        Write-LogSafe "no bundle at ${BundlePath}: run -Phase Export on VIRTUAL-TEN and copy the zip here (README step 4), then re-run -Phase Import" 'MANUAL'   # r6: a log that cannot be written never hides the registered failure below
        # r16 (adversary pass 15 A3): nothing was imported, so the run FAILS (exit 1, typed IMPORT_BUNDLE_MISSING), like the r15 IMPORT_BUNDLE_INVALID refusal below; it
        # used to return quietly and end 'done' with exit 0. A -WhatIf preview imports nothing in any case and stays a plain notice.
        if (-not $WhatIfPreference) { Add-TypedFailure -Failure "IMPORT_BUNDLE_MISSING $BundlePath" -Line "IMPORT_BUNDLE_MISSING $BundlePath" }
        return
    }
    $src = $BundlePath
    if ((Get-Item -LiteralPath $BundlePath).PSIsContainer -eq $false) {
        # r7 (sol r6 blocker): a folder no earlier attempt of this run touched (the stamp is shared by every phase, and tar ADDS to a folder: a partly written file of a failed first expansion stayed
        # and was copied over the host after a second, valid expansion that does not contain it).
        $src = Get-FreshImportStagingPath (Join-Path $MlvTmp "migrate-in\bundle-$stamp")
        # r6 (adversary pass 2 A1): the expansion counts as done only when THIS step ran it to its end (a flag the step itself sets). A failure count (a step that failed) and a folder that exists
        # (left by an earlier, failed phase of the same run, which shares the stamp) are not proof: a declined step adds no failure and leaves that folder to be read as this run's expansion.
        $script:ImportExpandDone = $false
        Invoke-Step "Expand $BundlePath to $src" {
            # r7: this step creates the folder itself, exclusively; one that appeared since the name was chosen is not entered
            New-ExclusiveDirectory $src
            # r6 (sol r5, hardening): bounded (15 min): a read that stalls inside tar fails the step, and the typed IMPORT_BUNDLE_EXPAND_FAILED below follows, instead of waiting for ever
            [void](Invoke-Native -Exe (Join-Path $env:SystemRoot 'System32\tar.exe') -Arguments @('-x', '-f', $BundlePath, '-C', $src) -TimeoutSec 900)
            $script:ImportExpandDone = $true
        }
        # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1: tar exits non-zero on a truncated or damaged zip AFTER leaving partly written files in the expanded folder; nothing of such a
        # bundle is snapshotted or copied (the run fails, exit 1). A -WhatIf preview expands nothing and never records a failure.
        if (-not $WhatIfPreference -and -not $script:ImportExpandDone) {
            Add-TypedFailure -Failure "IMPORT_BUNDLE_EXPAND_FAILED $BundlePath" -Line "IMPORT_BUNDLE_EXPAND_FAILED $BundlePath (the bundle could not be expanded completely; nothing was imported)"
            return
        }
    }
    # r15 pass 14 A5: a refused Import is a FAILURE of the run (exit 1), never a quiet return that ends 'done' with exit 0
    if (-not $WhatIfPreference -and -not (Test-Path -LiteralPath (Join-Path $src 'MANIFEST.txt'))) { Add-TypedFailure -Failure "IMPORT_BUNDLE_INVALID $src" -Line "IMPORT_BUNDLE_INVALID not a migrate bundle (no MANIFEST.txt): $src"; return }
    # p5 A9: from here on the bundle is read from a private snapshot (only this run writes it): the credential scan and the copy then see the same bytes,
    # whatever happens to the bundle folder in between. Removed again after the copy.
    $importSnapshot = $null
    if (-not $WhatIfPreference) {
        # r7 (sol r6 blocker): a fresh folder too, for the same reason (robocopy /E never removes a file an earlier snapshot attempt left, and its removal can have been denied)
        $importSnapshot = Get-FreshImportStagingPath (Join-Path $StateRoot "import-snapshot-$stamp")
        # r6 (sol r5 B5): a snapshot is COMPLETE only when its step ended without a failure. Robocopy exits 8 after leaving part of the tree in the folder, and the folder's presence used to be the
        # whole test, so a partial snapshot fed every copy below. A failed step is the typed IMPORT_SNAPSHOT_FAILED, the partial folder is removed, and nothing is imported.
        # r6 (adversary pass 2 A1): complete means THIS step ran New-ImportSnapshot to its end (a flag the step sets): a declined step adds no failure, and a folder of the snapshot's name left by an
        # earlier phase of the same run (the stamp is shared) is not this run's snapshot.
        $script:ImportSnapshotDone = $false; $script:ImportSnapshotOwned = $null
        Invoke-Step "Snapshot the bundle to $importSnapshot (the scan and the copy read the same bytes)" { [void](New-ImportSnapshot -From $src -To $importSnapshot); $script:ImportSnapshotDone = $true }
        # r7 (adversary pass 1 A4): the snapshot must hold the manifest the source was accepted by (a source that vanished leaves an empty folder that a bare 'done' flag would pass)
        if (-not $script:ImportSnapshotDone -or -not (Test-Path -LiteralPath $importSnapshot -PathType Container) -or -not (Test-Path -LiteralPath (Join-Path $importSnapshot 'MANIFEST.txt') -PathType Leaf)) {
            Add-TypedFailure -Failure 'IMPORT_SNAPSHOT_FAILED' -Line 'IMPORT_SNAPSHOT_FAILED the bundle snapshot could not be made completely; nothing was imported'
            # r7 (adversary pass 1 A2): only a folder THIS step created is removed (a declined step, or a folder that was already there, owns nothing)
            if ($script:ImportSnapshotOwned -ceq $importSnapshot -and (Test-Path -LiteralPath $importSnapshot)) { try { Remove-Item -LiteralPath $importSnapshot -Recurse -Force -ErrorAction Stop } catch { Write-LogSafe "could not remove the partial import snapshot $importSnapshot : $($_.Exception.Message)" 'WARN' } }
            return
        }
        $src = $importSnapshot
    }
    $h = $env:USERPROFILE
    # IMPORT-BACKUP-UNREADABLE-MUST-NOT-REPLACE-1: no backup, no replace. Both host files are PROTECTED from here (whether or not they exist at this instant); one is replaced only when a
    # backup of exactly its bytes was written (Copy-CleanBackupFile records it), so a failed backup, a file that comes back later or a save after the backup all leave it alone.
    # r4: registered BEFORE the backup step, not inside it: a step the owner declines (-Confirm answered No) must leave the files protected, with no backup recorded, so the copy that follows
    # refuses to replace them instead of finding them unprotected.
    Close-ImportBackupHandles
    $script:ImportBackupProtected.Clear(); $script:ImportBackupHash.Clear(); $script:ImportBackupCredentialSkipped.Clear()
    foreach ($f in 'CLAUDE.md', 'settings.json') {
        [void]$script:ImportBackupProtected.Add((Get-ImportRealPath (Join-Path "$h\.claude" $f)))
        [void]$script:ImportBackupProtected.Add([IO.Path]::GetFullPath((Join-Path "$h\.claude" $f)))
    }
    Invoke-Step 'Back up existing ~/.claude CLAUDE.md and settings.json' {
        $b = Join-Path $StateRoot "backups\home-claude-$stamp"
        try { [void][IO.Directory]::CreateDirectory($b) }
        catch {
            # no backup can be made at all: nothing is recorded, so every host file of this step stays protected; the failure is recorded (Invoke-Step) as before
            Write-LogSafe "IMPORT_BACKUP_FAILED $b (the backup folder cannot be made; the host files in $h\.claude are not replaced)" 'ERROR'
            throw
        }
        foreach ($f in 'CLAUDE.md', 'settings.json') {
            $p = Join-Path "$h\.claude" $f
            if (-not (Test-Path -LiteralPath $p)) { continue }
            # r10 A2: a host file that carries a credential is never copied (the backup would be a second, durable copy of it, and Import
            # never replaces such a file anyway, so there is nothing to roll back). One read: the bytes judged are the bytes written.
            if (-not (Copy-CleanBackupFile -Path $p -DestinationDir $b)) {
                if ($script:ImportBackupCredentialSkipped.Contains((Get-ImportRealPath $p))) { Write-LogSafe "IMPORT_BACKUP_SKIPPED_CREDENTIAL_FILE $p (it carries a credential; no copy was made)" 'WARN' }
                else { Write-LogSafe "IMPORT_BACKUP_FAILED $p (the backup copy could not be written: $($script:ImportBackupLastWhy); the host file is not replaced)" 'ERROR' }
            }
        }
    }
    try {   # r4: the backup handles (Copy-CleanBackupFile) stay open exactly as long as the copy can replace a protected file
    Invoke-Step 'Copy bundle into ~/.claude, ~/bin, ~/.codex, ProgramData\FleetDefender, MLV-App\.claude-state' {
        # Import never touches credentials (adversary A4): the export never stages the credential-shaped names, but a bundle is only a folder, so
        # the same exclusion list is applied on the way IN. A hand-made or tampered bundle cannot overwrite this host's auth.json or
        # .credentials.json, and its sign-in stays the owner's (README step 3).
        $inX = @('/XF') + $ExcludeFiles
        # r3 A5: the file name is only the first line of defence; these copies also refuse, by CONTENT and ROLE, any file that carries a credential
        # or would replace a host file that does (Invoke-ImportRobocopy). The claims and doctrine copies keep their own /XC /XN /XO rules.
        $script:ImportSkippedDest.Clear()
        # p5 A3: every Import copy carries /XO (README: an Import never replaces a NEWER file this host already has with an older bundle copy).
        # p5 A4 / r12 pass 9 B3: remember whether the bundle's settings.json was APPLIED, from what the copy actually did (it wrote the file: 'created' or 'replaced'), not from a
        # timestamp sampled before the copy (a newer or an identical host file the copy KEPT would then have been rewritten).
        $script:ImportAppliedDest.Clear()
        $script:ImportAppliedIdentity.Clear()   # r14 A4
        $hostSettings = [IO.Path]::GetFullPath("$h\.claude\settings.json")
        Invoke-ImportRobocopy "$src\home-claude" "$h\.claude" (@('/E', '/XO') + $inX)
        $script:ImportSettingsApplied = @($script:ImportAppliedDest | Where-Object { $_ -ieq $hostSettings }).Count -gt 0
        Invoke-ImportRobocopy "$src\home-bin" "$h\bin" (@('/E', '/XO') + $inX)
        Invoke-ImportRobocopy "$src\home-codex" "$h\.codex" (@('/E', '/XO') + $inX)
        Invoke-ImportRobocopy "$src\programdata-fleetdefender" 'C:\ProgramData\FleetDefender' (@('/E', '/XO') + $inX)
        # The claims folder is copied on its own below, never overwriting a claim this host already has (adversary pass 2, A10): a live local claim
        # replaced by a foreign one of the same name would be quarantined for its absent run dir and the running card would lose its claim.
        $claimsSrc = "$src\project-claude-state\hub-autopilot\claims"
        Invoke-ImportRobocopy "$src\project-claude-state" "$Repo\.claude-state" (@('/E', '/XO', '/XD', $claimsSrc) + $inX)
        # p5 A2: the claims and doctrine copies go through the same content guard as every other Import copy.
        Invoke-ImportRobocopy $claimsSrc "$Repo\.claude-state\hub-autopilot\claims" (@('/E', '/XC', '/XN', '/XO') + $inX)
        # MINI3-CUTOVER-STATE-GAPS-1 (b): /XO so a fold marker this host already advanced is never overwritten by the older bundle copy.
        Invoke-ImportRobocopy "$src\project-codex-state\doctrine" "$Repo\.codex-state\doctrine" (@('/E', '/XO') + $inX)
        Invoke-ImportRobocopy "$src\reference" "$StateRoot\reference" (@('/E', '/XO') + $inX)
    }
    } finally { Close-ImportBackupHandles }
    if ($importSnapshot -and (Test-Path -LiteralPath $importSnapshot)) {
        try { Remove-Item -LiteralPath $importSnapshot -Recurse -Force -ErrorAction Stop } catch { Write-LogSafe "could not remove the import snapshot $importSnapshot : $($_.Exception.Message)" 'WARN' }
    }
    # MINI3-CUTOVER-STATE-GAPS-1 (a): claims came across without their fleet-runs run dirs. A claim younger than 6 h with no run dir
    # reads 'receipt state none' and blocks its card, so those claims are quarantined, not carried.
    Invoke-Step 'Quarantine foreign hub claims (run dir absent on this host, under 24 h old)' {
        [void](Move-ForeignClaims -ClaimsDir (Join-Path $Repo '.claude-state\hub-autopilot\claims') -Stamp $stamp)
    }
    if ($h -ine $SourceUserProfile) {
        # r3 A5: when the bundle's settings.json was NOT applied (the host's own credential-bearing one stayed), there is nothing of the bundle to
        # rewrite, and rewriting the host's file would touch a credential-bearing file the Import just refused to replace.
        if (-not $script:ImportSettingsApplied) {
            Write-LogSafe "skipped the settings.json profile rewrite: the bundle's settings.json was not applied (absent from the bundle, older than the host's, or IMPORT_SKIPPED_CREDENTIAL_FILE), the host's file stays as it is"
        } else {
        Invoke-Step "Rewrite $SourceUserProfile -> $h in ~/.claude/settings.json" {
            # r12 A3: one locked read-judge-write (Update-ImportedSettingsLocked); a file it cannot lock, or that gained a credential, stays as it is with a typed failure.
            [void](Update-ImportedSettingsLocked -Path "$h\.claude\settings.json" -FromProfile $SourceUserProfile -ToProfile $h)
        }
        }
        Write-LogSafe "profile differs from VIRTUAL-TEN ($SourceUserProfile). The TRACKED $Repo\.claude\settings.json hard-codes C:/Users/obabalola/AppData/Local/Python/bin/python.exe, so project hooks will fail here. Prefer an OS user named obabalola; else fix the project file in a PR." 'MANUAL'
    }
    Write-LogSafe 'imported hub state is a SNAPSHOT: re-export and re-import at cut-over (README phase C) before this host takes the lease' 'WARN'
}

# ---------------------------------------------------------------------------------------------
# Phase: Tasks (registered DISABLED; board-driving ones are lease-gated even once enabled)
# ---------------------------------------------------------------------------------------------
# The command line a scheduled task runs. -StateRoot, -Workspace and -MlvTmp are passed on when THIS run was given them (adversary A7): the gate
# copy starts with the defaults otherwise, and would read PAUSED, the lease and the board scripts from the wrong place.
function Get-GateTaskArgument {
    param([string]$Pwsh, [string]$Self, [hashtable]$Spec)
    $arg = "--headless `"$Pwsh`" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$Self`" -Phase Gate -GateMode $($Spec.Mode) -GateScript `"$($Spec.Script)`""
    # 'LockRoot' is deliberately NOT carried (p5 A6): the gate lock is the one machine-wide default for every task and every release.
    foreach ($k in 'StateRoot', 'Workspace', 'MlvTmp') {
        if ($script:SetupBound.ContainsKey($k)) { $arg += " -$k `"$(Get-Variable -Name $k -ValueOnly)`"" }
    }
    if ($Spec.ArgLine) { $arg += " -GateArgLine `"$($Spec.ArgLine)`"" }
    return $arg
}

function Invoke-PhaseTasks {
    $pwsh = Get-PwshPath
    if (-not $pwsh) { Write-Log 'TASKS_PREREQ_MISSING pwsh missing: run -Phase Packages first' 'ERROR'; $script:Failures.Add('TASKS_PREREQ_MISSING pwsh'); return }   # r15 pass 14 A5 sibling: a failure (exit 1)
    $self = Join-Path $StateRoot 'Setup-MlvWorkstation.ps1'
    if ($PSCommandPath -and ($PSCommandPath -ine $self)) {
        Invoke-Step "Install gate runner copy at $self" { [void][IO.Directory]::CreateDirectory($StateRoot); Copy-Item -LiteralPath $PSCommandPath -Destination $self -Force }
    }
    $principal = New-ScheduledTaskPrincipal -UserId "$env:USERDOMAIN\$env:USERNAME" -LogonType Interactive -RunLevel Limited
    foreach ($t in $TaskSpecs) {
        # r10 pass 7 A3: "no such task" and "could not read the task" are different answers; an unreadable task may be an enabled one, and
        # registering over it would leave it Disabled with no failure recorded, so it is skipped and the run fails.
        $existing = $null
        $unreadable = $false
        try { $existing = Get-ScheduledTask -TaskName $t.Name -TaskPath '\' -ErrorAction Stop }
        catch { $existing = $null; if (-not (Test-ScheduledTaskNotFound $_)) { $unreadable = $true } }
        if ($unreadable) {
            Write-Log "TASK_STATE_UNREADABLE $($t.Name) (could not read the task, so it was not registered or replaced)" 'ERROR'
            $script:Failures.Add("TASK_STATE_UNREADABLE $($t.Name)")
            continue
        }
        if ($existing -and -not $ReplaceTasks) { Write-Log "task exists, left as is: $($t.Name) state=$($existing.State) (pass -ReplaceTasks to rewrite; its enabled state is kept)" 'OK'; continue }
        $wasEnabled = [bool]($existing -and $existing.State -ne 'Disabled')
        $arg = Get-GateTaskArgument -Pwsh $pwsh -Self $self -Spec $t
        # Named $taskAction, not $action: Invoke-Step's own -Action parameter would shadow it inside the step.
        $taskAction = New-ScheduledTaskAction -Execute (Join-Path $env:SystemRoot 'System32\conhost.exe') -Argument $arg -WorkingDirectory $Repo
        $trigger = if ($t.ContainsKey('Every')) { New-ScheduledTaskTrigger -Once -At (Get-Date).Date.AddMinutes(1) -RepetitionInterval (New-TimeSpan -Minutes $t.Every) }
        elseif ($t.ContainsKey('Daily')) { New-ScheduledTaskTrigger -Daily -At $t.Daily }
        else { New-ScheduledTaskTrigger -Weekly -DaysOfWeek Sunday -At $t.Weekly }
        $settings = New-ScheduledTaskSettingsSet -Disable -MultipleInstances IgnoreNew -StartWhenAvailable -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes $t.Limit)
        Invoke-Step "Register task $($t.Name) [$($t.Mode)] DISABLED -> $($t.Script)" {
            Register-ScheduledTask -TaskName $t.Name -TaskPath '\' -Action $taskAction -Trigger $trigger -Settings $settings -Principal $principal -Description "MLV workstation ($($t.Mode)-gated). Registered by Setup-MlvWorkstation.ps1 $stamp. Enable per tools\workstation\README.md." -Force | Out-Null
            if ($wasEnabled) { Enable-ScheduledTask -TaskName $t.Name -TaskPath '\' | Out-Null; Write-Log "  kept enabled: $($t.Name)" }
        }
    }
    Write-Log "kill switch for every gated task on this host: create $StateRoot\PAUSED (delete it to resume)"
}

# ---------------------------------------------------------------------------------------------
# Phase: Gate (what the scheduled tasks run)
# ---------------------------------------------------------------------------------------------
# p5 A6: the lock a Lease-gated run holds and the one a release takes must be the same file. A -LockRoot that differs from the machine-wide default
# is allowed only with the explicit -AllowScratchLockRoot seam (tests); anything else would let a release run under a gate holding another lock.
function Test-LockRootIsMachineWide {
    $default = 'C:\ProgramData\MlvWorkstation-locks'
    if ($LockRoot.TrimEnd('\') -ieq $default) { return $true }
    return [bool]$AllowScratchLockRoot
}

function Invoke-PhaseGate {
    $tag = "gate[$GateMode] $(Split-Path -Leaf $GateScript)"
    if ($GateMode -eq 'Lease' -and -not (Test-LockRootIsMachineWide)) { Write-Log "$tag refused: LOCKROOT_NOT_MACHINE_WIDE ($LockRoot is not the machine-wide gate lock folder)" 'ERROR'; exit 4 }
    if (Test-Path -LiteralPath (Join-Path $StateRoot 'PAUSED')) { Write-Log "$tag skipped: PAUSED file present"; exit 0 }
    if (-not $GateScript -or -not (Test-Path -LiteralPath $GateScript)) { Write-Log "$tag skipped: target missing ($GateScript)" 'WARN'; exit 0 }
    # -WhatIf is a dry run: the target is never invoked (adversary A9).
    if ($WhatIfPreference) { Write-Log "SKIP (WhatIf) $tag would run $GateScript"; exit 0 }
    # One-host-active (adversary A8, pass 2 A1/A2): a Lease-gated run holds the gate lock SHARED for its whole life; -Phase LeaseRelease on the holder
    # takes it EXCLUSIVE around its check AND its push. File sharing makes the two mutually exclusive with nothing in between: a release cannot slip in
    # between a gate's lease read and its launch, and a gate cannot start while a release is in flight (it skips). The lock lives under -LockRoot, a fixed
    # machine-wide folder that does not follow -StateRoot. A crashed run leaves nothing: the OS drops the handle.
    $lock = $null
    try {
        if ($GateMode -eq 'Lease') {
            try { $lock = Open-GateLock -Root $LockRoot -Mode Shared }
            catch { Write-Log "$tag failed: $($_.Exception.Message) (the target was not run)" 'ERROR'; exit 5 }   # r22: an I/O failure is not contention, and never a successful skip
            if (-not $lock) { Write-Log "$tag skipped: a lease release is in progress on this host (gate lock busy)" 'WARN'; exit 0 }
            $l = Get-HubLease
            if ($l.Error) { Write-Log "$tag skipped: lease unreadable, failing closed ($($l.Error))" 'WARN'; exit 0 }
            if ($l.Holder -ine $env:COMPUTERNAME) { Write-Log "$tag skipped: lease holder is '$($l.Holder)', not $env:COMPUTERNAME"; exit 0 }
        }
        $splat = @{}
        foreach ($kv in @($GateArgLine -split ';' | Where-Object { $_ })) {
            $p = $kv -split '=', 2
            if ($p.Count -eq 2) { $splat[$p[0]] = $p[1] } else { $splat[$p[0]] = $true }
        }
        Write-Log "$tag running"
        # Reset first: under StrictMode reading an unset $LASTEXITCODE throws, which made a target with no native call (and no exit) end the gate with
        # exit 1; and a stale code left by the lease's git calls must not be taken for the target's.
        $global:LASTEXITCODE = 0
        Invoke-GitTraceScrubbed { & $GateScript @splat }   # r17 pass 18 A3 sibling: the gate target's git calls inherit no GIT_TRACE* destination
        $rc = [int]$global:LASTEXITCODE
        Write-Log "$tag exit=$rc"
    } finally { if ($lock) { $lock.Dispose() } }
    exit $rc
}

# The gate lock (see Invoke-PhaseGate). Shared = a Lease-gated run is inside its target; Exclusive = a lease release is in flight. Returns the open
# FileStream (the caller disposes it) or $null when the other kind holds it. Any error other than a sharing violation is thrown, not read as "free".
# r22 (sol r21 B2 = opus r21 H3; HUB RULING 20261117T1152Z rule 4): $null ONLY for a sharing or lock violation (HResult 0x80070020 / 0x80070021). FileNotFoundException and
# DirectoryNotFoundException derive from IOException and used to read as "busy" too (a gate skipped its target with exit 0, a release refused as if a gate ran): a lock file
# that vanished is now created again and the open retried ONCE; a second failure, or any other error, throws the typed GATE_LOCK_IO_FAILED (both callers exit 5).
function Open-GateLockStream {
    # the raw open, a seam of its own (the suite replaces it to make the lock file vanish between the create and the open)
    param([string]$Path, [string]$Mode)
    if ($Mode -eq 'Shared') { return [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) }
    return [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
}

function Open-GateLock {
    param([string]$Root, [ValidateSet('Shared', 'Exclusive')][string]$Mode)
    $p = Join-Path $Root 'gate.lock'
    for ($attempt = 1; ; $attempt++) {
        try {
            [void][IO.Directory]::CreateDirectory($Root)
            if (-not (Test-Path -LiteralPath $p)) { try { [IO.File]::WriteAllText($p, '') } catch { } }   # a failed create shows up as the open's own error below
            return (Open-GateLockStream -Path $p -Mode $Mode)
        } catch {
            $e = $_.Exception
            while ($e -is [System.Management.Automation.MethodInvocationException] -and $e.InnerException) { $e = $e.InnerException }
            if ($e -is [System.IO.IOException] -and (('0x{0:X8}' -f $e.HResult) -in @('0x80070020', '0x80070021'))) { return $null }   # sharing / lock violation: the other kind holds it
            if ($attempt -eq 1 -and ($e -is [System.IO.FileNotFoundException] -or $e -is [System.IO.DirectoryNotFoundException])) { continue }   # vanished: create it again, open once more
            throw "GATE_LOCK_IO_FAILED $p could not be opened $Mode ($($e.GetType().Name): $($e.Message))"
        }
    }
}

# ---------------------------------------------------------------------------------------------
# Share preflight (MINI3-CUTOVER-STATE-GAPS-1). Every venue job, staged build and Bachelor heartbeat read goes through two SMB
# shares, and a host with no stored credential reads both as 'not there' (System error 5). Verify therefore fails closed unless
# both heartbeat files can be read. Inline Test-Path on purpose: this script is copied to C:\MlvSetup and run before the repo is
# cloned, so it cannot import a repo module. It names each heartbeat file by path and never lists a share.
# ---------------------------------------------------------------------------------------------
function Test-ShareHeartbeatPreflight {
    param([string]$UltraMagnusPath, [string]$BachelorPath)
    $failed = [System.Collections.Generic.List[string]]::new()
    foreach ($row in @(@{ Path = $UltraMagnusPath; HostName = 'Ultra-Magnus' }, @{ Path = $BachelorPath; HostName = 'bachelor' })) {
        $ok = $false
        # Test-Path only proves the name exists; a heartbeat this host may not read (a deny on FILE_READ_DATA, a stale credential) must fail too
        # (adversary A1), so the file is opened for reading. A folder, a missing file and an access-denied open all throw.
        try {
            $fs = [IO.File]::Open($row.Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
            $fs.Dispose()
            $ok = $true
        } catch { $ok = $false }
        if ($ok) { Write-Log "share preflight OK: $($row.Path)" 'OK'; continue }
        Write-Log "SHARE_PREFLIGHT_FAILED $($row.Path) ($($row.HostName) share; tools\workstation\README.md step 6b)" 'ERROR'
        $failed.Add($row.Path)
    }
    return $failed.ToArray()
}

# ---------------------------------------------------------------------------------------------
# Meter installs (MINI3-CUTOVER-STATE-GAPS-1 gap c). The import copies the meter scripts but not the scheduled-task registration
# or the pins their -Install writes, so on the new host disk-auto-reclaim reads 'no sweep pin' and pwsh-pin reads 'registered none'.
# Only these two meters: the board-driving tasks are registered by -Phase Tasks, lease-gated.
# Both scripts live in the board-root .claude-state (gitignored, not part of this repo). On a host without the approved SBP
# windowless launcher their -Install throws before writing anything; that is reported as METER_INSTALL_UNSUPPORTED_HOST and
# Verify goes on. Making -Install work without the launcher is a board-root edit and is OPEN, not part of this change.
# ---------------------------------------------------------------------------------------------
function Get-MeterInstallSpecs {
    return @(
        @{ Name = 'MLV-DiskAutoReclaim'; Script = (Join-Path $Repo '.claude-state\disk-hygiene\disk-reclaim-task.ps1') }
        @{ Name = 'MLV-PwshAutoRepin'; Script = (Join-Path $Repo '.claude-state\hub-autopilot\pwsh-autorepin.ps1') }
    )
}

# True for the error Get-ScheduledTask raises when the named task does not exist (and only that one).
function Test-ScheduledTaskNotFound {
    param($ErrorRecord)
    if (-not $ErrorRecord) { return $false }
    $id = "$($ErrorRecord.FullyQualifiedErrorId)"
    return ($ErrorRecord.CategoryInfo.Category -eq 'ObjectNotFound') -or ($id -match 'CmdletizationQuery_NotFound|ObjectNotFound|No MSFT_ScheduledTask objects found')
}

# r3 A7: what a meter task looked like before its -Install. Existed / WasEnabled (existed and not Disabled) / Xml (kept only for a task that
# existed Disabled, so its own gated action can be put back). A read that fails counts as "task absent" for Existed but leaves WasEnabled false,
# so the after-step still disables whatever the install created.
function Get-MeterTaskSnapshot {
    param([string]$Name)
    $t = $null
    # p5 A5: "no such task" and "could not read the task" are different answers. An unreadable task is NOT taken for an absent one (it may be one the
    # owner had enabled): Unreadable = $true, and the install is not run for it (Invoke-MeterInstalls).
    $unreadable = $false
    try { $t = Get-ScheduledTask -TaskName $Name -TaskPath '\' -ErrorAction Stop }
    catch {
        $t = $null
        if (-not (Test-ScheduledTaskNotFound $_)) { $unreadable = $true }
    }
    $snap = @{ Existed = [bool]$t; WasEnabled = $false; Xml = $null; Unreadable = $unreadable }
    if ($t) {
        $snap.WasEnabled = ("$($t.State)" -ne 'Disabled')
        # r10 A4: the definition is saved for EVERY existing task, enabled or not. The install re-registers the task with its own action, outside the
        # gate; without the saved XML an enabled task's gated action would be gone for good. A definition that cannot be saved makes the task
        # unreadable (the install is not run over it).
        try { $snap.Xml = [string](Export-ScheduledTask -TaskName $Name -TaskPath '\' -ErrorAction Stop) } catch { $snap.Xml = $null }
        if (-not $snap.Xml) { $snap.Unreadable = $true }
    }
    return $snap
}

# After the child -Install (any exit code): a task that was not enabled before and is enabled now goes back to Disabled, the rule Invoke-PhaseTasks
# applies (registered Disabled, enabled only when it was enabled before). A task the owner had enabled is left alone; an unchanged one is a no-op.
function Restore-MeterTaskState {
    param([string]$Name, [hashtable]$Before)
    if ($Before.WasEnabled) {
        # r10 A4: the owner had it enabled and it stays enabled, but the install may have replaced its definition (its own action, outside the gate):
        # when the definition differs from the one saved before, the saved one is registered again (it carries its own Enabled setting).
        $curXml = $null
        try { $curXml = [string](Export-ScheduledTask -TaskName $Name -TaskPath '\' -ErrorAction Stop) } catch { $curXml = $null }
        if ($curXml -and ($curXml -ceq $Before.Xml)) { return }
        try {
            [void](Register-ScheduledTask -TaskName $Name -TaskPath '\' -Xml $Before.Xml -Force -ErrorAction Stop)
            Write-Log "METER_TASK_DEFINITION_RESTORED $Name (the install had replaced its definition; the saved one is back)" 'WARN'
        } catch {
            Write-Log "METER_TASK_DEFINITION_REPLACED $Name (could not put its saved definition back: $($_.Exception.Message)); re-register it by hand from the gated XML" 'ERROR'
            $script:Failures.Add("METER_TASK_DEFINITION_REPLACED $Name")
        }
        return
    }
    $now = $null
    $readFailed = $false
    try { $now = Get-ScheduledTask -TaskName $Name -TaskPath '\' -ErrorAction Stop }
    catch { $now = $null; if (-not (Test-ScheduledTaskNotFound $_)) { $readFailed = $true } }
    if ($readFailed) {
        # p5 A5: the state after the install cannot be read, so it is not assumed absent: disable it (idempotent, and it was not enabled before) and
        # report; a disable that also fails is a failure of this run (exit 1).
        try {
            [void](Disable-ScheduledTask -TaskName $Name -TaskPath '\' -ErrorAction Stop)
            Write-Log "METER_TASK_STATE_UNREADABLE $Name (could not read it after -Install; it was Disabled to be safe)" 'WARN'
        } catch {
            Write-Log "METER_TASK_LEFT_ENABLED $Name (state unreadable after -Install and Disable failed: $($_.Exception.Message)); disable it by hand: Disable-ScheduledTask -TaskName $Name" 'ERROR'
            $script:Failures.Add("METER_TASK_LEFT_ENABLED $Name")
        }
        return
    }
    if (-not $now -or "$($now.State)" -eq 'Disabled') { return }
    try {
        if ($Before.Xml) { [void](Register-ScheduledTask -TaskName $Name -TaskPath '\' -Xml $Before.Xml -Force -ErrorAction Stop) }
        # r10 A5: Disable runs whatever a re-read says (idempotent; a read that fails is not "already Disabled"), and the result is then READ with
        # -ErrorAction Stop: a task that cannot be read back, or is not Disabled, is a failure of the run, not a success line.
        [void](Disable-ScheduledTask -TaskName $Name -TaskPath '\' -ErrorAction Stop)
        $again = Get-ScheduledTask -TaskName $Name -TaskPath '\' -ErrorAction Stop
        if ("$($again.State)" -ne 'Disabled') { throw "state is $($again.State) after Disable" }
        Write-Log "METER_TASK_RESTORED_DISABLED $Name (it was $(if ($Before.Existed) { 'Disabled' } else { 'absent' }) before -Install; the install had enabled it outside the gate)" 'WARN'
    } catch {
        Write-Log "METER_TASK_LEFT_ENABLED $Name (could not put it back Disabled: $($_.Exception.Message)); disable it by hand: Disable-ScheduledTask -TaskName $Name" 'ERROR'
        $script:Failures.Add("METER_TASK_LEFT_ENABLED $Name")
    }
}

function Invoke-MeterInstalls {
    if ($env:COMPUTERNAME -ieq $SourceHost -and -not $Force) { Write-Log "meter -Install skipped: $SourceHost is the source host (its tasks are live; pass -Force to run it there)"; return }
    # Those -Install scripts register their task ENABLED and not behind this script's gate (they are board-root scripts, outside this PR), so the PAUSED kill
    # switch is the only control: while it is present nothing is installed (adversary pass 2, A11).
    if (Test-Path -LiteralPath (Join-Path $StateRoot 'PAUSED')) { Write-Log "METER_INSTALL_SKIPPED_PAUSED the PAUSED kill switch is present in $StateRoot; delete it and re-run -Phase Verify to install the meters" 'WARN'; return }
    $pwsh = Get-PwshPath
    foreach ($m in (Get-MeterInstallSpecs)) {
        if (-not (Test-Path -LiteralPath $m.Script -PathType Leaf)) { Write-Log "meter -Install skipped: $($m.Name) script absent ($($m.Script)); run -Phase Import first" 'WARN'; continue }
        if ($WhatIfPreference) { Write-Log "SKIP (WhatIf) meter -Install $($m.Name)"; continue }
        if (-not $pwsh) { Write-Log "meter -Install skipped: pwsh missing ($($m.Name))" 'WARN'; continue }
        # r3 A7: snapshot the task BEFORE the child -Install (which registers it ENABLED, outside this script's gate); afterwards a task that was not
        # enabled before is put back Disabled (see Restore-MeterTaskState).
        $before = Get-MeterTaskSnapshot -Name $m.Name
        if ($before.Unreadable) {
            # p5 A5: the install registers its task ENABLED outside the gate; without a readable "before" its effect could not be undone correctly.
            Write-Log "METER_INSTALL_SKIPPED_STATE_UNREADABLE $($m.Name) (the task state could not be read before -Install, so nothing was installed)" 'ERROR'
            $script:Failures.Add("METER_INSTALL_SKIPPED_STATE_UNREADABLE $($m.Name)")
            continue
        }
        Write-Log "DO   meter -Install $($m.Name) ($($m.Script))"
        $out = @(); $code = 1
        # p5 A5: the restore runs in finally, so a failing log write (or any throw) between the install and here still puts the task back.
        try {
            $out = @(Invoke-GitTraceScrubbed { & $pwsh -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $m.Script -Install 2>&1 } | ForEach-Object { "$_" })   # r17 F3: the child inherits no GIT_TRACE*
            $code = $LASTEXITCODE
            foreach ($o in $out) { if ($o.Trim()) { Write-Log "    $($o.TrimEnd())" } }
        } finally { Restore-MeterTaskState -Name $m.Name -Before $before }
        if ($code -eq 0) { Write-Log "meter -Install ok: $($m.Name)" 'OK'; continue }
        if (($out -join "`n") -match 'SBP windowless launcher is absent') {
            Write-Log "METER_INSTALL_UNSUPPORTED_HOST $($m.Name) (its -Install needs the approved SBP windowless launcher, absent on $env:COMPUTERNAME; nothing was written; OPEN: make the board-root -Install work without it)" 'WARN'
            continue
        }
        Write-Log "METER_INSTALL_FAILED $($m.Name) exit=$code" 'ERROR'
        $script:Failures.Add("METER_INSTALL_FAILED $($m.Name)")
    }
}

# ---------------------------------------------------------------------------------------------
# Phase: Verify (read-only report, plus the share preflight and the two meter installs)
# ---------------------------------------------------------------------------------------------
# What Verify finds wrong with the text of this codex.cmd, '' when nothing: it must name one native program that is there and gets the
# arguments. The launcher reads the file again with its own rules, for each lane.
$CodexNpmShimPattern = '\A@ECHO off\nGOTO start\n:find_dp0\nSET dp0=%~dp0\nEXIT /b\n:start\nSETLOCAL\nCALL :find_dp0\n\nIF EXIST "%dp0%\\node\.exe" \(\n  SET "_prog=%dp0%\\node\.exe"\n\) ELSE \(\n  SET "_prog=node"\n  SET PATHEXT=%PATHEXT:;\.JS;=;%\n\)\n\nendLocal & goto #_undefined_# 2>NUL \|\| title %COMSPEC% & "%_prog%"  "%dp0%\\[^"%!^&|<>\n]+" %\*\n?\z'
function Get-CodexShimRefusal {
    param([Parameter(Mandatory = $true)][string]$Exe)
    $text = [Text.Encoding]::Latin1.GetString([IO.File]::ReadAllBytes($Exe)) -replace '\r\n', "`n"
    if ($text.Length -gt 32768 -or $text -match '[^\t\n\r\x20-\x7E]') { return 'is too large or not plain ASCII' }
    if ([regex]::IsMatch($text, $CodexNpmShimPattern)) {
        $js = "$(Split-Path -Parent $Exe)\" + [regex]::Match($text, '"%dp0%\\([^"%]+)" %\*\n?\z').Groups[1].Value
        if ($js.LastIndexOf(':') -gt 1 -or -not [IO.File]::Exists($js)) { return "names the script $js, which does not exist" }
        if ([IO.File]::Exists("$(Split-Path -Parent $Exe)\node.exe")) { return '' }
        $names = @($(if ($env:PATHEXT) { $env:PATHEXT } else { '.COM;.EXE;.BAT;.CMD' }) -split ';' | Where-Object { $_ -and $_ -notmatch '[\\/:]|\.\.|\s\z|\.\z' } | ForEach-Object { "node$_" })
    } else {
        $word = '"[^"%!^&|<>()\n]*[^"%!^&|<>()\n\\]"|[^\s"%!^&|<>(),;=]+'
        $line = [regex]::Match($text, "(?i)\A(?:\s*@echo[ \t]+off[ \t\r]*\n)?\s*(?:(?<w>$word)[ \t\r]+)+%\*\s*\z")
        $words = @($line.Groups['w'].Captures | ForEach-Object { $_.Value.Trim('"') })
        if (($words -join "`n") -notmatch '(?s)\A([^\n]*[\\/:])?(codex\.exe(\n.*)?|node\.exe\n[^-\n][^\n]*|(pwsh|powershell)\.exe\n(-(NoProfile|NonInteractive|NoLogo)\n)*-File\n[^-\n][^\n]*)\z') {
            return "is neither npm's shim nor one line '<codex.exe, node.exe or pwsh.exe> <arguments> %*'"
        }
        if ($words[0] -match '[\\/:]') { return $(if ([IO.Path]::IsPathFullyQualified($words[0]) -and [IO.File]::Exists($words[0])) { '' } else { "runs $($words[0]), which is not the full path of a program" }) }
        $names = @($words[0])
    }
    foreach ($dir in ("$env:PATH" -split ';' | ForEach-Object { $_.Trim().Trim('"') } | Where-Object { [IO.Path]::IsPathFullyQualified($_) })) {
        foreach ($n in $names) { if ([IO.File]::Exists([IO.Path]::Combine($dir, $n))) { return $(if ($n -match '\.(exe|com)\z') { '' } else { "needs a native node.exe, but $dir has $n first" }) } }
    }
    return "needs a program that is not on PATH ($($names -join ', '))"
}

# The reader of resolve-codex-tier.py's answer, copied from Invoke-Lane.ps1; a test compares the two texts.
function ConvertFrom-CodexTierResult {
    param(
        [Parameter(Mandatory = $true)][AllowEmptyString()][string]$Text,
        [Parameter(Mandatory = $true)][string]$Tier
    )
    $kinds = @{}
    $strings = @{}
    $doc = [System.Text.Json.JsonDocument]::Parse($Text)
    try {
        if ([string]$doc.RootElement.ValueKind -cne 'Object') { throw 'resolver result is not a JSON object' }
        foreach ($property in $doc.RootElement.EnumerateObject()) {
            # @{} compares names without case, so this refuses a second spelling of a key as well as a repeated one.
            if ($kinds.ContainsKey($property.Name)) { throw "resolver result names '$($property.Name)' more than once" }
            $kinds[$property.Name] = [string]$property.Value.ValueKind
            $strings[$property.Name] = if ($kinds[$property.Name] -ceq 'String') { $property.Value.GetString() } else { $null }
        }
    } finally {
        $doc.Dispose()
    }
    if ($kinds['ok'] -cne 'True') {
        return [pscustomobject]@{ Ok = $false; Error = $strings['error']; Model = $null; FetchedAt = $null; ClientVersion = $null }
    }
    if ($kinds.ContainsKey('error') -and $kinds['error'] -cne 'Null') { throw "resolver result says ok and also an error: $($strings['error'])" }
    if ([string]$strings['tier'] -cne $Tier) { throw "resolver answered for tier '$($strings['tier'])', not '$Tier'" }
    if ([string]$strings['resolvedModel'] -cnotmatch ('\Agpt-[0-9]+(\.[0-9]+)*-' + [regex]::Escape($Tier) + '\z')) {
        throw "resolvedModel '$($strings['resolvedModel'])' is not a '$Tier' model slug"
    }
    foreach ($name in 'fetchedAt', 'clientVersion') {
        if ($kinds.ContainsKey($name) -and @('String', 'Null') -cnotcontains $kinds[$name]) { throw "$name is a JSON $($kinds[$name]), not text" }
    }
    # The resolver's own rule for a stamp (_parse_fetched_at): every field in range, a day that exists. The text is kept as it stands.
    if ($null -ne $strings['fetchedAt']) {
        $stamp = [regex]::Match($strings['fetchedAt'], '\A[\s\x1c-\x1f]*(?<day>[0-9]{4}-[0-9]{2}-[0-9]{2})T([01][0-9]|2[0-3])(:[0-5][0-9]){2}(\.[0-9]+)?([Zz]|[+-]([01][0-9]|2[0-3]):[0-5][0-9])[\s\x1c-\x1f]*\z')
        if (-not $stamp.Success) { throw "fetchedAt '$($strings['fetchedAt'])' is not a time stamp in range" }
        [void][datetime]::ParseExact($stamp.Groups['day'].Value, 'yyyy-MM-dd', [cultureinfo]::InvariantCulture)
    }
    return [pscustomobject]@{ Ok = $true; Error = $null; Model = $strings['resolvedModel']; FetchedAt = $strings['fetchedAt']; ClientVersion = $strings['clientVersion'] }
}

# The model that resolve-codex-tier.py names now for each Codex lane tier.
function Get-CodexLaneModels {
    param([Parameter(Mandatory = $true)][string]$Python, [Parameter(Mandatory = $true)][string]$Resolver)
    $cache = @(if ($env:MLV_CODEX_MODELS_CACHE) { '--cache', $env:MLV_CODEX_MODELS_CACHE }); $models = [ordered]@{}
    foreach ($tier in 'sol', 'luna', 'terra', 'astra') {
        $models[$tier] = $r = Get-CodexCmdVersion -Exe $Python -Arguments (@($Resolver, '--tier', $tier) + $cache) -Pattern '(?s)\A(.+)\z' -NoStderr
        $text = $r.Version; $r.Version = ''
        if (-not $text) { if (-not $r.Unverified) { $r.Unverified = "$Python is not there" }; continue }
        try { $answer = ConvertFrom-CodexTierResult -Text $text -Tier $tier; if ($answer.Ok) { $r.Version = $answer.Model } else { $r.Unverified = "the resolver did not say ok (exit code 0): $(if ($answer.Error) { $answer.Error } else { 'no error text' })" } }
        catch { $r.Unverified = "the resolver's answer does not count (exit code 0): $($_.Exception.GetBaseException().Message)" }
    }
    return $models
}

# The lanes' own pin: the version the tracked file names, at the folder lanes look in (Invoke-Lane.ps1's
# -CodexPinRoot default). -CodexPinVersion and -MlvTmp only say what Packages installs. Installed means: the pinned codex.cmd reported that
# version, and the pin lists the model of every tier in $Models. It is no promise for a lane: the launcher decides again for each one.
function Get-CodexLanePinReport {
    param(
        [Parameter(Mandatory = $true)][string]$PinFile,
        [string]$LanePinRoot = 'C:\mlvtmp\codex-pin',
        [Parameter(Mandatory = $true)][System.Collections.IDictionary]$Models
    )
    $version = ''; $sandbox = ''; $probed = @()
    try {
        $pin = Get-Content -LiteralPath $PinFile -Raw -ErrorAction Stop | ConvertFrom-Json
        if ($pin -is [System.Management.Automation.PSCustomObject]) { $version = [string]$pin.version; $sandbox = [string]$pin.windowsSandbox; $probed = @($pin.probedModels | Where-Object { $_ -is [string] -and $_ }) }
    } catch { }
    if ($version -notmatch '\A[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?\z') {
        return [pscustomobject]@{ Installed = $false; Line = "tracked codex lane pin: unreadable ($PinFile)" }
    }
    if (@('elevated', 'unelevated') -cnotcontains $sandbox) {
        return [pscustomobject]@{ Installed = $false; Line = "tracked codex lane pin $version : INVALID  [windowsSandbox is '$sandbox', not elevated or unelevated, in $PinFile]" }
    }
    $exe = [System.IO.Path]::Combine($LanePinRoot, $version, 'node_modules\.bin\codex.cmd')
    $found = Get-CodexCmdVersion -Exe $exe -TimeoutSec 10   # Verify's own limit
    if ($found.Unverified) { return [pscustomobject]@{ Installed = $false; Line = "tracked codex lane pin $version : NOT VERIFIED  [${exe}: $($found.Unverified)]" } }
    $refusal = if ($found.Version -cne $version) { "reports '$($found.Version)'" } else { try { Get-CodexShimRefusal -Exe $exe } catch { "could not be read: $($_.Exception.GetBaseException().Message)" } }
    if ($refusal) { return [pscustomobject]@{ Installed = $false; Line = "tracked codex lane pin $version : False  [$exe $refusal]" } }
    $lists = @($Models.Keys | Where-Object { $probed -ccontains $Models[$_].Version })
    $not = @($Models.Keys | Where-Object { $lists -cnotcontains $_ } | ForEach-Object {
        if ($Models[$_].Version) { "$_ ($($Models[$_].Version))" } else { "$_ (current model not resolved) $($Models[$_].Unverified)".Trim() } })
    $gap = if ($not) { "the pin lists the current model of [$($lists -join ', ')], not of [$($not -join ', ')]; " } else { '' }
    return [pscustomobject]@{ Installed = $lists.Count -gt 0 -and $not.Count -eq 0; Line = "tracked codex lane pin $version : codex.cmd reported $($found.Version) in $($found.Seconds) s$($found.Note); ${gap}the launcher decides again for each lane  [$exe]" }
}

function Invoke-PhaseVerify {
    Update-SessionPath
    Write-Log '--- toolchain (VIRTUAL-TEN reference in brackets)'
    foreach ($c in @(@('git', '--version', 'git'), @('gh', '--version', 'gh'), @('node', '--version', 'node'), @('npm', '--version', 'npm'),
            @('py', '-3 --version', 'python'), @('claude', '--version', 'claude'), @('codex', '--version', 'codex'))) {
        $cmd = Get-Command $c[0] -ErrorAction SilentlyContinue
        $o = if ($cmd) { try { (Invoke-GitTraceScrubbed { & $c[0] ($c[1] -split ' ') 2>&1 } | Select-Object -First 1) } catch { 'error' } } else { 'MISSING' }   # r17 pass 18 A3: no GIT_TRACE* either
        Write-Log ("{0,-7} {1}   [{2}]" -f $c[0], $o, $ReferenceVersions[$c[2]]) $(if ($o -eq 'MISSING') { 'WARN' } else { 'INFO' })
    }
    Write-Log ("pwsh    {0}   [{1}]" -f $(if (Get-PwshPath) { ((Get-Item (Get-PwshPath)).VersionInfo.ProductVersion -split ' ')[0] } else { 'MISSING' }), $ReferenceVersions.pwsh)
    $hookPy = Join-Path $env:LOCALAPPDATA 'Python\bin\python.exe'
    Write-Log "hook python $hookPy : $(if (Test-Path -LiteralPath $hookPy) { 'present' } else { 'MISSING (user + project hooks call this exact path)' })" $(if (Test-Path -LiteralPath $hookPy) { 'OK' } else { 'WARN' })
    Write-Log "qmake  $(Test-Path (Join-Path $QtRoot "$QtVersion\mingw_64\bin\qmake.exe"))   mingw32-make $(Test-Path (Join-Path $MingwDir 'bin\mingw32-make.exe'))"
    Write-Log "codex lane pin $CodexPinVersion : $(Get-CodexCmdVersion -Exe (Join-Path $MlvTmp "codex-pin\$CodexPinVersion\node_modules\.bin\codex.cmd") | ForEach-Object { if ($_.Unverified) { "NOT VERIFIED ($($_.Unverified))" } else { "$($_.Version -ceq $CodexPinVersion)$($_.Note)" } })"
    $laneModels = Get-CodexLaneModels -Python $hookPy -Resolver (Join-Path $Repo 'tools\coordination\resolve-codex-tier.py')
    $lanePin = Get-CodexLanePinReport -PinFile (Join-Path $Repo 'tools\coordination\codex-pin.json') -Models $laneModels
    Write-Log $lanePin.Line $(if ($lanePin.Installed) { 'OK' } else { 'WARN' })
    Write-Log '--- host'
    $sshd = Get-Service sshd -ErrorAction SilentlyContinue
    Write-Log "sshd: $(if ($sshd) { "$($sshd.Status)/$($sshd.StartType)" } else { 'not installed' })  DefaultShell: $((Get-ItemProperty 'HKLM:\SOFTWARE\OpenSSH' -ErrorAction SilentlyContinue).DefaultShell)"
    $ak = 'C:\ProgramData\ssh\administrators_authorized_keys'
    $keys = try { if (Test-Path -LiteralPath $ak) { @(Get-Content -LiteralPath $ak -ErrorAction Stop | Where-Object { $_ -match '^\s*ssh-' }).Count } else { 0 } } catch { 'unreadable (not elevated)' }
    Write-Log "administrators_authorized_keys: $keys real key(s)" $(if ($keys -is [int] -and $keys -gt 0) { 'OK' } else { 'WARN' })
    Write-Log "LongPathsEnabled=$((Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\FileSystem').LongPathsEnabled)  git core.longpaths=$(Invoke-GitTraceScrubbed { & git config --get core.longpaths 2>$null })"
    $os = Get-CimInstance Win32_OperatingSystem
    $ram = [double](Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB
    $pfMax = [double](@(Get-CimInstance Win32_PageFileSetting -ErrorAction SilentlyContinue | Measure-Object -Property MaximumSize -Sum).Sum) / 1024
    $limit = [Math]::Max([double]$os.TotalVirtualMemorySize / 1MB, $ram + $pfMax)
    Write-Log ("memory: RAM {0:N1} GiB, pagefile max {1:N1} GiB -> commit limit {2:N1} GiB; host-commit-gate ceiling = limit - 12 = {3:N1} GiB (VIRTUAL-TEN: 64 + 32 - 12 = 84). Also avail-phys >= 8 GiB, build-guard 6/8 floors." -f $ram, $pfMax, $limit, ($limit - 12))
    Write-Log ("cpus: {0} logical [{1}]; producer cap lives in .claude-state\hub-autopilot\producer-cap.json (1..4; the hub clamps to 2 under pressure)" -f [Environment]::ProcessorCount, $ReferenceVersions.cpus)
    Write-Log '--- tasks'
    foreach ($t in $TaskSpecs) {
        $x = Get-ScheduledTask -TaskName $t.Name -TaskPath '\' -ErrorAction SilentlyContinue
        Write-Log ("{0,-26} {1,-9} {2}" -f $t.Name, $(if ($x) { $x.State } else { 'ABSENT' }), $t.Mode)
    }
    Write-Log "PAUSED kill switch: $(Test-Path (Join-Path $StateRoot 'PAUSED'))"
    [void](Show-HubLease)
    if (Get-Command gh -ErrorAction SilentlyContinue) { Invoke-GitTraceScrubbed { & gh auth status *> $null }; Write-Log "gh auth: $(if ($LASTEXITCODE -eq 0) { 'signed in' } else { 'NOT signed in' })" }
    Write-Log '--- fork push url (SSH when the GitHub key authenticates; read-only here)'
    if (Test-Path -LiteralPath (Join-Path $Repo '.git')) {
        try { Invoke-SshPushUrl -VerifyOnly }
        catch { Write-Log "SSH_PUSHURL_CHECK_FAILED $($_.Exception.Message)" 'ERROR'; $script:Failures.Add('SSH_PUSHURL_CHECK_FAILED remote=fork') }
    } else { Write-Log "SSH_PUSHURL skipped: no clone at $Repo yet" }
    Write-Log '--- venue shares (fail closed: README step 6b)'
    foreach ($bad in @(Test-ShareHeartbeatPreflight -UltraMagnusPath $UltraMagnusHeartbeatPath -BachelorPath $BachelorHeartbeatPath)) { $script:Failures.Add("SHARE_PREFLIGHT_FAILED $bad") }
    Write-Log '--- meter installs (disk-auto-reclaim pin, pwsh auto-repin)'
    Invoke-MeterInstalls
}

# ---------------------------------------------------------------------------------------------
# Phase: Checklist (owner-only steps; printed, never scripted)
# ---------------------------------------------------------------------------------------------
function Invoke-PhaseChecklist {
    $readme = Join-Path $Repo 'tools\workstation\README.md'
    $lines = @(
        '', '================ OWNER-ONLY CHECKLIST (never scripted) ================',
        ' 1. gh auth login                      (GitHub.com, HTTPS, browser) - then re-run -Phase Clone if the doctrine bus failed',
        ' 2. Upload the GitHub key:             gh ssh-key add "$env:USERPROFILE\.ssh\id_ed25519_github.pub" --title "<NEWBOX> mlv"',
        ' 3. claude auth login --claudeai       (this host''s own account; it need NOT match VIRTUAL-TEN - owner 2026-11-13: PC-MINI hosts get their own accounts)',
        '    verify: claude auth status --json -> loggedIn, firstParty, a plan that can run lanes, and orgId equal to THIS host''s Claude Desktop org.',
        '    Sign in to Claude Desktop with the SAME account as this host''s CLI (the account-drift hook compares the two on this host).',
        ' 4. codex login                        (and sign in to Codex desktop / ChatGPT desktop)',
        '    then: pwsh -NoProfile -File "C:\!Layi Wkspc\MLV-App\tools\coordination\Promote-CodexPin.ps1" -Version 0.168.0   (lane codex pin probe)',
        ' 5. Tailscale: sign in, confirm  tailscale ping bachelor.tail47abfa.ts.net',
        ' 6. BACHELOR: append  %USERPROFILE%\.ssh\id_ed25519_bachelor.pub  to BACHELOR (user layib) authorized keys, then  ssh bachelor hostname',
        '    SMB share \\bachelor\mlv-agent: if it asks for credentials, store them yourself (cmdkey or the Explorer prompt). Never list processed\ or outbox\ unbounded.',
        ' 7. Paste the VIRTUAL-TEN public key into C:\ProgramData\ssh\administrators_authorized_keys (README step 3), then from VIRTUAL-TEN: ssh <newbox> hostname',
        ' 8. Windows: stay signed in (tasks are Interactive logon), Windows Update active hours, BitLocker recovery key saved, reboot once after -PagefileMaxGB',
        " 9. Enable tasks only per the cut-over plan in $readme  (host-local ones first; lease-gated ones after LeaseAcquire)",
        '======================================================================='
    )
    foreach ($l in $lines) { Write-Host $l -ForegroundColor Cyan; [IO.File]::AppendAllText($script:LogFile, $l + [Environment]::NewLine) }
    if ($script:Manual.Count) {
        Write-Host 'Manual follow-ups raised during this run:' -ForegroundColor Cyan
        $script:Manual | ForEach-Object { Write-Host "  - $_" -ForegroundColor Cyan }
    }
}

# Dot-sourcing (". Setup-MlvWorkstation.ps1 -StateRoot <scratch>") loads the functions and stops here, so tests can call them.
if ($MyInvocation.InvocationName -eq '.') { return }

# ---------------------------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------------------------
$order = @('Host', 'Layout', 'Packages', 'Ssh', 'Clone', 'Qt', 'Import', 'Tasks', 'Verify', 'Checklist')
$run = if ($Phase -contains 'All') { $order } else { $Phase }
$needAdmin = @('Host', 'Packages', 'Ssh', 'Tasks', 'Layout')
if (-not $isGate) {
    Write-Log "Setup-MlvWorkstation phases=$($run -join ',') host=$env:COMPUTERNAME user=$env:USERNAME whatif=$([bool]$WhatIfPreference) log=$script:LogFile"
    if ($run -contains 'Export' -and $run.Count -gt 1) { Write-Log 'Export runs on the SOURCE machine; run it on its own.' 'ERROR'; exit 1 }
    $mutating = @('Host', 'Layout', 'Packages', 'Ssh', 'Clone', 'Qt', 'Import', 'Tasks')
    if ($env:COMPUTERNAME -ieq $SourceHost -and @($run | Where-Object { $mutating -contains $_ }).Count -and -not $Force -and -not $WhatIfPreference) {
        Write-Log "This is the source host $SourceHost. New-machine phases would change its live setup; refusing. (Export, Verify, Checklist and Lease* are fine here.)" 'ERROR'
        exit 1
    }
    if (@($run | Where-Object { $needAdmin -contains $_ }).Count -and -not (Test-IsAdmin) -and -not $WhatIfPreference) {
        Write-Log 'These phases need an elevated PowerShell. Re-open as Administrator and re-run.' 'ERROR'
        exit 1
    }
}

foreach ($p in $run) {
    switch ($p) {
        'Host' { Invoke-PhaseHost }
        'Layout' { Invoke-PhaseLayout }
        'Packages' { Invoke-PhasePackages }
        'Ssh' { Invoke-PhaseSsh }
        'Clone' { Invoke-PhaseClone }
        'Qt' { Invoke-PhaseQt }
        'Import' { Invoke-PhaseImport }
        'Tasks' { Invoke-PhaseTasks }
        'Verify' { Invoke-PhaseVerify }
        'Checklist' { Invoke-PhaseChecklist }
        'Export' { Invoke-PhaseExport }
        'Gate' { Invoke-PhaseGate }
        'LeaseShow' { [void](Show-HubLease) }
        'LeaseAcquire' {
            # r15 pass 14 A4: a dry run reads no lease (a lease read is a git fetch, which changes the local lease ref and the object store) and writes none
            if ($WhatIfPreference) { Write-Log 'SKIP (WhatIf) LeaseAcquire: the lease is neither read (that is a git fetch) nor written'; break }
            $cur = Show-HubLease
            if ($cur.Error) { Write-Log 'cannot read the lease; refusing to acquire blind' 'ERROR'; exit 2 }
            if ($cur.Holder -ieq $env:COMPUTERNAME) { Write-Log "already held by $env:COMPUTERNAME" 'OK'; break }
            if ($cur.Holder -and -not $Force) {
                Write-Log "held by $($cur.Holder). Release it there first (-Phase LeaseRelease on $($cur.Holder)), or pass -Force -LeaseReason '<why>' if that host is gone." 'ERROR'; exit 3
            }
            if ($cur.Holder -and -not "$LeaseReason".Trim()) { Write-Log '-Force needs a non-blank -LeaseReason' 'ERROR'; exit 3 }
            Invoke-Step "Acquire hub lease for $env:COMPUTERNAME" { Set-HubLease -Holder $env:COMPUTERNAME -Current $cur -Reason $(if ($LeaseReason) { $LeaseReason } else { 'acquire' }) }
        }
        'LeaseRelease' {
            # The gate lock is held EXCLUSIVE across the holder check and the push (adversary pass 2, A1/A2): no Lease-gated run can be mid-flight, or
            # start, until the lease has moved. Busy = a Lease-gated task is inside its target on this host.
            if (-not (Test-LockRootIsMachineWide)) { Write-Log "LOCKROOT_NOT_MACHINE_WIDE: $LockRoot is not the machine-wide gate lock folder, so this release could not exclude a running gate" 'ERROR'; exit 4 }
            # r10 pass 7 A4: a dry run takes no gate lock (it would make a scheduled Lease-gated task skip as busy) and reads no lease (that is a git fetch).
            if ($WhatIfPreference) { Write-Log 'SKIP (WhatIf) LeaseRelease: no gate lock was taken and no lease was read'; break }
            $xlock = $null
            try { $xlock = Open-GateLock -Root $LockRoot -Mode Exclusive }
            catch { Write-Log "$($_.Exception.Message) (nothing was released; this is not a running gate: fix the lock folder and re-run)" 'ERROR'; exit 5 }   # r22: typed, not 'a Lease-gated task is running'
            if (-not $xlock) { Write-Log 'a Lease-gated task is running on this host (gate lock busy); releasing now would hand the lease over under it. Wait for it to end, then re-run.' 'ERROR'; exit 4 }
            try {
                $cur = Show-HubLease
                if ($cur.Error) { Write-Log 'cannot read the lease' 'ERROR'; exit 2 }
                if (-not $cur.Holder) { Write-Log 'already released' 'OK'; break }
                if ($cur.Holder -ine $env:COMPUTERNAME -and -not $Force) { Write-Log "held by $($cur.Holder), not this host; pass -Force -LeaseReason to override" 'ERROR'; exit 3 }
                if ($cur.Holder -ine $env:COMPUTERNAME -and -not "$LeaseReason".Trim()) { Write-Log '-Force needs a non-blank -LeaseReason (releasing another host''s lease)' 'ERROR'; exit 3 }
                Invoke-Step "Release hub lease (was $($cur.Holder))" { Set-HubLease -Holder '' -Current $cur -Reason $(if ($LeaseReason) { $LeaseReason } else { 'release' }) }
            } finally { $xlock.Dispose() }
        }
    }
}

if (-not $isGate) {
    if ($script:Failures.Count) {
        Write-LogSafe "$($script:Failures.Count) step(s) failed; fix and re-run (idempotent): $($script:Failures -join ' | ')" 'ERROR'   # r6: the exit code of a failed run never depends on its log being writable
        exit 1
    }
    Write-LogSafe "done. log: $script:LogFile" 'OK'
}
