# VenueLegSpecPreflight.psm1 -- the ONE leg-spec preflight the venue chain (Invoke-VenueChain.ps1) and the lease batch (Invoke-VenueLeaseBatch.ps1) both call
# (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1; EVERY-FRAME-VISUAL-LEG-SPEC-1 r3 adversary A1/A5/A6/A8 and r1 A2, on master 37aa1916).
#
#   Read-VenueLegSpecBytesWithin   a leg spec's bytes read on a pool thread and given up on after a bound: a share that stopped answering cannot hold the caller past its
#                                  deadline (state OK | FAILED | TIMEOUT). Moved here from Invoke-VenueLeaseBatch.ps1 (Read-SpecBytesWithin, r19 sol r18 B2), which now calls it.
#   Get-VenueLegSpecReadBoundSec   the bound a read may take now: what is left before the deadline less a reserve, under a cap. No room is a bound of 0 (no read starts).
#   Get-VenueLegSpecSha256         the RAW bytes' sha256 (no line-ending normalisation): the hash Invoke-VenueLeg -ExpectSpecSha256 compares.
#   Get-VenueLegSpecRefusal        the refusals Invoke-VenueLeg throws (DVE_LEG_SPEC_INVALID) BEFORE it generates or submits anything, judged on bytes the caller already
#                                  read: not one JSON object, a legType the strict reader cannot type, the shape predicate (Get-DvLegSpecShapeRefusal), the schema, the backend
#                                  (blank = the spec's first, as the leg does), and the fields the leg casts before its terminal try (playSeconds, the visual-capture pair, scale,
#                                  display, card, legId). Moved here from Invoke-VenueLeaseBatch.ps1 (Get-LegSpecRefusal), which keeps its bounded read and calls this.
#   Get-VenueFileLocationWithin    a path's final path, file identity (volume serial + file index) and link count, read on a pool thread within a bound.
#   Get-VenueChainOutputRefusal    the chain's input/output guard: a spec that IS one of the files the chain writes (-ChainLog, by name or by hard link; a runner-owned
#                                  output name in -RunDir; anything under -RunDir\quiet) is refused before CHAIN_START. The lease batch keeps its own zone guard
#                                  (Get-RunDirOutputRefusal: its claim-guard worker copies those function bodies by name).
# ASCII only. Every function here is self-contained apart from DualVenueRunner.psm1's predicates, so a caller's worker runspace can import this module and call it.

Import-Module (Join-Path $PSScriptRoot 'DualVenueRunner.psm1')

function Initialize-VenueLegSpecNative {
    if ('VenueLegSpecNative' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
public static class VenueLegSpecNative {
    // 0 OK (bytes), 1 FAILED (error), 2 TIMEOUT (no answer within timeoutMs, or no bound at all). delayMs is an offline test seam (0 in production).
    public static int ReadWithin(string path, int delayMs, int timeoutMs, out byte[] bytes, out string error) {
        bytes = null; error = null;
        if (timeoutMs <= 0) { return 2; }
        System.Threading.Tasks.Task<byte[]> t = System.Threading.Tasks.Task.Run(() => { if (delayMs > 0) { System.Threading.Thread.Sleep(delayMs); } return System.IO.File.ReadAllBytes(path); });
        try { if (!t.Wait(timeoutMs)) { return 2; } } catch (AggregateException e) { error = e.InnerException != null ? e.InnerException.Message : e.Message; return 1; }
        bytes = t.Result;
        return 0;
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFinalPathNameByHandleW(SafeFileHandle handle, StringBuilder buffer, uint length, uint flags);
    [StructLayout(LayoutKind.Sequential)]
    struct FileTime { public uint Low; public uint High; }
    [StructLayout(LayoutKind.Sequential)]
    struct ByHandleFileInformation {
        public uint Attributes; public FileTime Created; public FileTime Accessed; public FileTime Written;
        public uint VolumeSerial; public uint SizeHigh; public uint SizeLow; public uint Links; public uint IndexHigh; public uint IndexLow;
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle handle, out ByHandleFileInformation info);
    static string[] Locate(string path) {
        // access 0 (attributes only), share all, OPEN_EXISTING, BACKUP_SEMANTICS (a directory opens too); a link is followed to its target
        using (SafeFileHandle h = CreateFileW(path, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
            if (h.IsInvalid) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
            ByHandleFileInformation info;
            if (!GetFileInformationByHandle(h, out info)) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
            string key = info.VolumeSerial.ToString("x8") + ":" + info.IndexHigh.ToString("x8") + info.IndexLow.ToString("x8");
            uint size = 1024;
            while (true) {
                StringBuilder sb = new StringBuilder((int)size);
                uint n = GetFinalPathNameByHandleW(h, sb, size, 0);
                if (n == 0) { throw new Win32Exception(Marshal.GetLastWin32Error()); }
                if (n < size) {
                    string s = sb.ToString();
                    if (s.StartsWith(@"\\?\UNC\", StringComparison.Ordinal)) { s = @"\\" + s.Substring(8); }
                    else if (s.StartsWith(@"\\?\", StringComparison.Ordinal)) { s = s.Substring(4); }
                    return new string[] { s, key, info.Links.ToString() };
                }
                size = n + 1;
            }
        }
    }
    // 0 OK, 1 FAILED (error), 2 TIMEOUT: the final path, the identity and the link count of path, read on a pool thread and given up on after timeoutMs
    public static int LocateWithin(string path, int timeoutMs, out string physical, out string key, out int links, out string error) {
        physical = null; key = null; links = 0; error = null;
        if (timeoutMs <= 0) { return 2; }
        System.Threading.Tasks.Task<string[]> t = System.Threading.Tasks.Task.Run(() => Locate(path));
        try { if (!t.Wait(timeoutMs)) { return 2; } } catch (AggregateException e) { error = e.InnerException != null ? e.InnerException.Message : e.Message; return 1; }
        physical = t.Result[0]; key = t.Result[1]; links = int.Parse(t.Result[2]);
        return 0;
    }
}
'@
}

function Get-VenueLegSpecReadBoundSec {
    # The longest a spec read may take now: the room before -DeadlineUtc less -ReserveSec, under -CapSec. No floor: a room under the reserve is a bound <= 0, and
    # Read-VenueLegSpecBytesWithin starts no read on it (TIMEOUT at once), so the caller's typed answer lands before the deadline (lease batch r19, adversary pass 22 A1).
    param([Parameter(Mandatory)][datetime]$DeadlineUtc, [double]$CapSec = 120.0, [double]$ReserveSec = 2.0)
    [Math]::Min([double]$CapSec, ($DeadlineUtc - [DateTime]::UtcNow).TotalSeconds - $ReserveSec)
}

function Read-VenueLegSpecBytesWithin {
    # A leg spec's bytes read on a pool thread and given up on after -BoundSec. state OK (bytes), FAILED (error: the read threw) or TIMEOUT (no answer in the bound, or no bound left).
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$BoundSec, [int]$DelayMs = 0)
    Initialize-VenueLegSpecNative
    $ms = [int][Math]::Floor([Math]::Max(0.0, [Math]::Min(3600.0, $BoundSec)) * 1000.0)
    $b = $null; $e = $null
    $full = try { [IO.Path]::GetFullPath($Path) } catch { return [pscustomobject]@{ state = 'FAILED'; bytes = $null; error = ($_.Exception.Message -replace '\s+', ' ') } }
    $rc = [VenueLegSpecNative]::ReadWithin($full, $DelayMs, $ms, [ref]$b, [ref]$e)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT')[$rc]; bytes = $b; error = $e }
}

function Get-VenueLegSpecSha256 {
    # the RAW bytes' sha256 (no line-ending normalisation): the binding is to the exact bytes judged, and Invoke-VenueLeg -ExpectSpecSha256 hashes its read the same way
    param([Parameter(Mandatory)][AllowEmptyCollection()][byte[]]$Bytes)
    $h = [Security.Cryptography.SHA256]::Create()
    try { ([BitConverter]::ToString($h.ComputeHash($Bytes)) -replace '-', '').ToLowerInvariant() } finally { $h.Dispose() }
}

function Get-VenueLegSpecRefusal {
    <#
    .SYNOPSIS
    The refusal Invoke-VenueLeg would throw (DVE_LEG_SPEC_INVALID) on these bytes, found before any probe, claim or lease. code '' when the leg can take the backend.
    -PlannedLegType is the caller's strict reading of the same bytes (VenueChain.psm1 Get-VenuePlannedLegType); 'unknown' (a member repeated in any spelling) is refused.
    Returns code ('' | LEG_SPEC_INVALID | BAD_BACKEND), message (the lease batch's wording, naming -Path), reason (the same without the path), judged (the bytes got past the
    object and strict-type checks, so sha256 is the hash of bytes a shape check judged) and sha256.
    #>
    param([Parameter(Mandatory)][AllowEmptyCollection()][byte[]]$Bytes, [Parameter(Mandatory)][string]$Path, [string]$Backend = '', [Parameter(Mandatory)][string]$PlannedLegType)
    $out = { param($Code, $Message, $Reason, $Judged, $Sha) [pscustomobject]@{ code = $Code; message = $Message; reason = $Reason; judged = $Judged; sha256 = $Sha } }
    $spec = try { [Text.Encoding]::UTF8.GetString($Bytes) | ConvertFrom-Json -NoEnumerate } catch { $null }
    if ($null -eq $spec -or $spec -isnot [System.Management.Automation.PSCustomObject]) { return (& $out 'LEG_SPEC_INVALID' "'$Path' is not a JSON object" 'the leg spec is not a JSON object' $false '') }
    if ([string]::Equals($PlannedLegType, 'unknown', [StringComparison]::Ordinal)) {
        $why = 'its legType cannot be judged by the strict spec reader (a member repeated in any spelling): a spec whose legType is ambiguous is never planned or run'
        return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $why" $why $false '')
    }
    $sha = Get-VenueLegSpecSha256 -Bytes $Bytes
    $shapeRefusal = Get-DvLegSpecShapeRefusal -Spec $spec
    if ($null -ne $shapeRefusal) { return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $shapeRefusal" ([string]$shapeRefusal) $true $sha) }
    if ($spec.schema -ne 'mlv-app/dual-venue-leg/v1') { $why = "schema is '$($spec.schema)', expected mlv-app/dual-venue-leg/v1"; return (& $out 'LEG_SPEC_INVALID' "'$Path' $why" $why $true $sha) }
    # Invoke-VenueLeg.ps1: a blank -Backend runs the spec's first listed backend
    $be = $(if ([string]::IsNullOrWhiteSpace($Backend)) { [string]@($spec.backends)[0] } else { $Backend })
    if ($be -notin @($spec.backends)) { $why = "backend '$be' is not one of this leg's backends ($(@($spec.backends) -join ', '))"; return (& $out 'BAD_BACKEND' "$why in '$Path'" $why $true $sha) }
    try {
        if ($null -ne $spec.PSObject.Properties['playSeconds']) { $null = [int]$spec.playSeconds }
        $null = Get-DvVisualCaptureRequest -Spec $spec
        $null = Get-DvScaleEvidence -Spec $spec -Backend $be -LogText $null
        $null = Get-DvDisplayEvidence -Spec $spec -LogText $null
        if ([string]::IsNullOrEmpty([string]$spec.card)) { throw 'the spec has no card (Invoke-VenueLeg binds it to New-DvReceipt, which refuses an empty one)' }
        if ([string]::IsNullOrEmpty([string]$spec.legId)) { throw 'the spec has no legId (Invoke-VenueLeg binds it to New-DvReceipt, which refuses an empty one)' }
    } catch { $why = ($_.Exception.Message -replace '\s+', ' '); return (& $out 'LEG_SPEC_INVALID' "'$Path' cannot be run: $why" $why $true $sha) }
    & $out '' '' '' $true $sha
}

function Get-VenueFileLocationWithin {
    # A path's final path (every link, junction, subst and 8.3 spelling resolved), file identity (volume serial + file index: a hard link is the same file) and link count,
    # read on a pool thread within -BoundSec. state OK | FAILED (the path cannot be opened) | TIMEOUT (no answer in the bound, or no bound left).
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][double]$BoundSec)
    Initialize-VenueLegSpecNative
    $ms = [int][Math]::Floor([Math]::Max(0.0, [Math]::Min(3600.0, $BoundSec)) * 1000.0)
    $phys = $null; $key = $null; $links = 0; $err = $null
    $full = try { [IO.Path]::GetFullPath($Path) } catch { return [pscustomobject]@{ state = 'FAILED'; physical = $null; key = $null; links = 0; error = ($_.Exception.Message -replace '\s+', ' ') } }
    $rc = [VenueLegSpecNative]::LocateWithin($full, $ms, [ref]$phys, [ref]$key, [ref]$links, [ref]$err)
    [pscustomobject]@{ state = @('OK', 'FAILED', 'TIMEOUT')[$rc]; physical = $phys; key = $key; links = $links; error = $err }
}

# The files Invoke-VenueChain.ps1 writes in -RunDir (leaf names, matched whole, case-insensitively and culture-invariant, as the file system does) and the folder it owns there.
$script:VenueChainOutputLeafPatterns = @('^chain\.log\z', '^gate\.log\z', '^quiet-.+\.out\.txt\z', '^leg-.+\.out\.txt\z')
$script:VenueChainOutputDirs = @('quiet')

function Get-VenueChainOutputRefusal {
    <#
    .SYNOPSIS
    '' when the chain's outputs cannot write into this leg spec, else why they can. -Spec is the spec's Get-VenueFileLocationWithin answer (state OK). Refused: a -ChainLog that is the
    spec's own file (by name, by another spelling or by a hard link: the same identity), a spec at a runner-owned output name directly in -RunDir or anywhere under -RunDir\quiet, and a
    spec with more than one name when one of them is an existing runner-owned output in -RunDir. A location this guard cannot read within -BoundSec is a refusal too (an unknown place is
    not a safe one); state TIMEOUT tells the caller it ran out of room.
    #>
    param([Parameter(Mandatory)]$Spec, [Parameter(Mandatory)][string]$RunDir, [string]$ChainLog = '', [Parameter(Mandatory)][double]$BoundSec)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $left = { [Math]::Max(0.0, $BoundSec - $sw.Elapsed.TotalSeconds) }
    $res = { param($State, $Why) [pscustomobject]@{ state = $State; reason = $Why } }
    $opt = [Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [Text.RegularExpressions.RegexOptions]::CultureInvariant
    $isOutputLeaf = { param($Leaf) foreach ($p in $script:VenueChainOutputLeafPatterns) { if ([regex]::IsMatch([string]$Leaf, $p, $opt)) { return $true } }; $false }
    if ($ChainLog -and (Test-Path -LiteralPath $ChainLog)) {
        $cl = Get-VenueFileLocationWithin -Path $ChainLog -BoundSec (& $left)
        if ($cl.state -ceq 'TIMEOUT') { return (& $res 'TIMEOUT' "the chain log '$ChainLog' did not answer in time, so it cannot be told apart from the leg spec") }
        if ($cl.state -cne 'OK') { return (& $res 'REFUSED' "the chain log '$ChainLog' cannot be located ($($cl.error)), so it cannot be told apart from the leg spec") }
        if ([string]$cl.key -ceq [string]$Spec.key) { return (& $res 'REFUSED' "-ChainLog '$ChainLog' is this leg spec's own file (the same file identity $($Spec.key)): CHAIN_START and every event line would be appended to the judged bytes") }
    }
    $rd = Get-VenueFileLocationWithin -Path $RunDir -BoundSec (& $left)
    if ($rd.state -ceq 'TIMEOUT') { return (& $res 'TIMEOUT' "-RunDir '$RunDir' did not answer in time") }
    if ($rd.state -cne 'OK') { return (& $res 'REFUSED' "-RunDir '$RunDir' cannot be located ($($rd.error))") }
    $root = ([string]$rd.physical).TrimEnd('\') + '\'
    $sp = [string]$Spec.physical
    if ($sp.StartsWith($root, [StringComparison]::OrdinalIgnoreCase)) {
        $rel = $sp.Substring($root.Length)
        $first = ($rel -split '\\', 2)[0]
        if ($rel.Contains('\') -and ($script:VenueChainOutputDirs | Where-Object { [string]::Equals($_, $first, [StringComparison]::OrdinalIgnoreCase) })) { return (& $res 'REFUSED' "the leg spec '$sp' is under -RunDir\$first, a folder the chain's quiet probes write into") }
        if (-not $rel.Contains('\') -and (& $isOutputLeaf $rel)) { return (& $res 'REFUSED' "the leg spec '$sp' is at a name the chain writes in -RunDir ($rel): a probe or leg transcript, gate.log or chain.log would replace the judged bytes") }
    }
    if ([int]$Spec.links -gt 1) {
        # another name of the same file: one that is a runner-owned output in -RunDir would be written through
        $cands = @(Get-ChildItem -LiteralPath $rd.physical -File -Force -ErrorAction SilentlyContinue | Where-Object { & $isOutputLeaf $_.Name })
        foreach ($d in $script:VenueChainOutputDirs) { $qd = Join-Path $rd.physical $d; if (Test-Path -LiteralPath $qd -PathType Container) { $cands += @(Get-ChildItem -LiteralPath $qd -File -Recurse -Force -ErrorAction SilentlyContinue) } }
        foreach ($c in $cands) {
            $cl = Get-VenueFileLocationWithin -Path $c.FullName -BoundSec (& $left)
            if ($cl.state -ceq 'TIMEOUT') { return (& $res 'TIMEOUT' "the run output '$($c.FullName)' did not answer in time") }
            if ($cl.state -ceq 'OK' -and [string]$cl.key -ceq [string]$Spec.key) { return (& $res 'REFUSED' "the leg spec '$sp' is a hard link of the run output '$($c.FullName)' (the same file identity $($Spec.key)): the chain would write through it") }
        }
    }
    & $res 'OK' ''
}

# The native reader is compiled at import: the type is process-wide, so a caller's worker runspace in the same process (the lease batch's claim guard) reads through it too.
Initialize-VenueLegSpecNative
Export-ModuleMember -Function Get-VenueLegSpecReadBoundSec, Read-VenueLegSpecBytesWithin, Get-VenueLegSpecSha256, Get-VenueLegSpecRefusal, Get-VenueFileLocationWithin, Get-VenueChainOutputRefusal
