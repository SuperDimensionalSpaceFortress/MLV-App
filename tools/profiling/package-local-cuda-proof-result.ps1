param(
    [string]$RepoRoot = ".",
    [string]$RunRoot = "",
    [string]$SummaryPath = "",
    [string]$ReportPath = "",
    [string]$PacketPath = "",
    [switch]$StrictQuotable,
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"

function Resolve-RepoPath {
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [Parameter(Mandatory = $true)][string]$Path
    )
    if ([System.IO.Path]::IsPathRooted($Path)) {
        return $Path
    }
    return (Join-Path $Root $Path)
}

function Write-JsonFile {
    param(
        [Parameter(Mandatory = $true)]$Value,
        [Parameter(Mandatory = $true)][string]$Path
    )
    $dir = Split-Path -Parent $Path
    if ($dir) {
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
    }
    $Value | ConvertTo-Json -Depth 32 | Set-Content -LiteralPath $Path -Encoding UTF8
}

function Get-FileSha256 {
    param([Parameter(Mandatory = $true)][string]$Path)
    (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

function Get-FileArtifact {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) {
        return [pscustomobject]@{
            path = $Path
            exists = $false
            length = $null
            lastWriteTime = $null
            sha256 = $null
        }
    }
    $item = Get-Item -LiteralPath $Path
    [pscustomobject]@{
        path = $item.FullName
        exists = $true
        length = $item.Length
        lastWriteTime = $item.LastWriteTime
        sha256 = Get-FileSha256 -Path $item.FullName
    }
}

function Get-RelativeArtifactPath {
    param(
        [Parameter(Mandatory = $true)][string]$Root,
        [Parameter(Mandatory = $true)][string]$Path
    )
    return ([System.IO.Path]::GetRelativePath($Root, $Path) -replace '\\', '/')
}

function Get-ArtifactFileEntries {
    param([Parameter(Mandatory = $true)][string]$Root)
    $rootPath = (Resolve-Path -LiteralPath $Root).Path
    return @(Get-ChildItem -LiteralPath $rootPath -Recurse -File | Sort-Object FullName | ForEach-Object {
        [pscustomobject]@{
            relativePath = Get-RelativeArtifactPath -Root $rootPath -Path $_.FullName
            length = $_.Length
            sha256 = Get-FileSha256 -Path $_.FullName
        }
    })
}

function Get-GitScalar {
    param(
        [Parameter(Mandatory = $true)][string]$Repo,
        [Parameter(Mandatory = $true)][string[]]$Args
    )
    $value = & git -C $Repo @Args 2>$null
    if ($LASTEXITCODE -ne 0) {
        return $null
    }
    [string]$value
}

function Get-GitStatusLines {
    param([Parameter(Mandatory = $true)][string]$Repo)
    @(& git -C $Repo status --short --branch 2>$null | ForEach-Object { [string]$_ })
}

function Invoke-ProofSummarizer {
    param(
        [Parameter(Mandatory = $true)][string]$Repo,
        [Parameter(Mandatory = $true)][string]$Summary,
        [Parameter(Mandatory = $true)][string]$MarkdownReport,
        [Parameter(Mandatory = $true)][string]$JsonReport
    )

    $summaryScript = Join-Path $Repo "tools\profiling\summarize-local-cuda-proof.ps1"
    if (!(Test-Path -LiteralPath $summaryScript -PathType Leaf)) {
        throw "Proof summarizer not found: $summaryScript"
    }

    & pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass `
        -File $summaryScript `
        -RepoRoot $Repo `
        -SummaryPath $Summary `
        -Output $MarkdownReport | Out-Null
    $markdownExit = $LASTEXITCODE
    if ($markdownExit -notin @(0, 1)) {
        throw "Markdown proof report generation exited with code $markdownExit."
    }

    & pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass `
        -File $summaryScript `
        -RepoRoot $Repo `
        -SummaryPath $Summary `
        -Output $JsonReport `
        -Json | Out-Null
    $jsonExit = $LASTEXITCODE
    if ($jsonExit -notin @(0, 1)) {
        throw "JSON proof report generation exited with code $jsonExit."
    }

    [pscustomobject]@{
        markdownExitCode = $markdownExit
        jsonExitCode = $jsonExit
    }
}

# CUDA-PROOF-PACKAGER-PATH-ALIAS-1: the summary and the four outputs must be distinct PHYSICAL
# files. A SUBST, mapped-drive, 8.3 or junction spelling of one directory is the same directory,
# so identity comes from the volume serial and file index of the file (when it exists) and of its
# parent directory (created first), never from the spelling. Whether two names that differ only in case
# collide is asked of THAT directory itself; an unknown answer folds case (fails closed).
function Initialize-PathIdentityType {
    if ('MlvProofPathIdentity' -as [type]) {
        return
    }
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class MlvProofPathIdentity {
    [StructLayout(LayoutKind.Sequential)]
    struct ByHandleInfo {
        public uint Attributes, C1, C2, A1, A2, W1, W2, VolumeSerial, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr sa, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle h, out ByHandleInfo info);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandleEx(SafeFileHandle h, int infoClass, out uint flags, uint size);
    static SafeFileHandle Open(string path) {
        // FILE_READ_ATTRIBUTES, share read|write|delete, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS (directories)
        return CreateFileW(path, 0x80, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero);
    }
    public static string Identity(string path) {
        using (SafeFileHandle h = Open(path)) {
            ByHandleInfo i;
            if (h.IsInvalid || !GetFileInformationByHandle(h, out i)) { return null; }
            return i.VolumeSerial.ToString("X8") + ":" + i.IndexHigh.ToString("X8") + i.IndexLow.ToString("X8");
        }
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetFinalPathNameByHandleW(SafeFileHandle h, System.Text.StringBuilder buf, uint size, uint flags);
    // r3 (adversary 631e8917 A1): FILE_LIST_DIRECTORY|FILE_READ_ATTRIBUTES (a data access, so the
    // share mode is enforced), share read|write but NOT delete: while held, the directory cannot be
    // renamed or removed, so its final path keeps naming it.
    public static SafeFileHandle HoldDirectory(string path) {
        return CreateFileW(path, 0x81, 3, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero);
    }
    // The path with every junction, symlink, SUBST and 8.3 spelling resolved; null when unreadable.
    public static string FinalPath(SafeFileHandle h) {
        var buf = new System.Text.StringBuilder(32768);
        uint n = GetFinalPathNameByHandleW(h, buf, (uint)buf.Capacity, 0);
        if (n == 0 || n >= buf.Capacity) { return null; }
        string p = buf.ToString();
        if (p.StartsWith(@"\\?\UNC\")) { return @"\\" + p.Substring(8); }
        if (p.StartsWith(@"\\?\")) { return p.Substring(4); }
        return p;
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool SetFileInformationByHandle(SafeFileHandle h, int infoClass, IntPtr info, uint size);
    // r3 (adversary 7888b239 A1/A2): GENERIC_READ|DELETE, share READ only. While held, no other
    // process writes, renames, replaces or deletes the file; this run reads it, renames it and
    // deletes it through THIS handle, so no step re-resolves a name another process can re-point.
    // r5 (adversary 588021d6 A1): FILE_FLAG_OPEN_REPARSE_POINT, so a link at the name is held itself, never its target.
    public static SafeFileHandle HoldFile(string path) {
        return CreateFileW(path, 0x80010000, 1, IntPtr.Zero, 3, 0x00200000, IntPtr.Zero);
    }
    // GENERIC_READ, share read|delete, no-follow; BACKUP_SEMANTICS so a junction or folder opens too.
    public static SafeFileHandle HoldOldPacket(string path) {
        return CreateFileW(path, 0x80000000, 5, IntPtr.Zero, 3, 0x02200000, IntPtr.Zero);
    }
    // The attributes read from the held handle; -1 when unreadable.
    public static long HandleAttributes(SafeFileHandle h) {
        ByHandleInfo i;
        if (h.IsInvalid || !GetFileInformationByHandle(h, out i)) { return -1; }
        return i.Attributes;
    }
    public static string HandleIdentity(SafeFileHandle h) {
        ByHandleInfo i;
        if (h.IsInvalid || !GetFileInformationByHandle(h, out i)) { return null; }
        return i.VolumeSerial.ToString("X8") + ":" + i.IndexHigh.ToString("X8") + i.IndexLow.ToString("X8");
    }
    // A stream over the held file that never closes the handle.
    public static System.IO.FileStream ReadStream(SafeFileHandle h) {
        var fs = new System.IO.FileStream(new SafeFileHandle(h.DangerousGetHandle(), false), System.IO.FileAccess.Read, 1, false);
        fs.Seek(0, System.IO.SeekOrigin.Begin);
        return fs;
    }
    // FileDispositionInfo (4): the held file is deleted when its last handle closes.
    public static void MarkDelete(SafeFileHandle h) {
        IntPtr p = Marshal.AllocHGlobal(4);
        try {
            Marshal.WriteInt32(p, 1);
            if (!SetFileInformationByHandle(h, 4, p, 4)) { throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error()); }
        } finally { Marshal.FreeHGlobal(p); }
    }
    // FileRenameInfo (3), ReplaceIfExists = false: the held file itself takes the target name, and
    // the call fails atomically when anything already has it.
    public static void RenameNoReplace(SafeFileHandle h, string target) {
        int lenOff = 2 * IntPtr.Size, nameOff = lenOff + 4;
        byte[] name = System.Text.Encoding.Unicode.GetBytes(target);
        int size = nameOff + name.Length + 2;
        IntPtr p = Marshal.AllocHGlobal(size);
        try {
            for (int k = 0; k < size; k++) { Marshal.WriteByte(p, k, 0); }
            Marshal.WriteInt32(p, lenOff, name.Length);
            Marshal.Copy(name, 0, p + nameOff, name.Length);
            if (!SetFileInformationByHandle(h, 3, p, (uint)size)) { throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error()); }
        } finally { Marshal.FreeHGlobal(p); }
    }
    // 1 = case-sensitive directory, 0 = case-insensitive, -1 = unknown (FileCaseSensitiveInfo = 23)
    public static int CaseSensitive(string dir) {
        using (SafeFileHandle h = Open(dir)) {
            uint flags;
            if (h.IsInvalid || !GetFileInformationByHandleEx(h, 23, out flags, 4)) { return -1; }
            return (flags & 1) != 0 ? 1 : 0;
        }
    }
}
'@
}

function Get-DirectoryCaseSensitivity {
    param([Parameter(Mandatory = $true)][string]$Path)
    Initialize-PathIdentityType
    switch ([MlvProofPathIdentity]::CaseSensitive($Path)) {
        1 { return $true }
        0 { return $false }
        default { return $null }
    }
}

function Get-OutputPathKeys {
    param([Parameter(Mandatory = $true)][string]$Path)
    Initialize-PathIdentityType
    $full = [System.IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path))
    # r2 (adversary 29340af9 A1): past the volume root a ':' only names an NTFS stream, and
    # report.json::$DATA IS report.json; no spelling of that kind gets a key of its own.
    if ($full.Substring([System.IO.Path]::GetPathRoot($full).Length).Contains(':')) {
        throw "Refusing to package: $full names an NTFS stream (':' after the volume root)."
    }
    $keys = @()
    if (Test-Path -LiteralPath $full) {
        $fileId = [MlvProofPathIdentity]::Identity($full)
        if (-not $fileId) {
            throw "Refusing to package: cannot read the physical identity of $full."
        }
        $keys += "file:$fileId"
    }
    $dir = Split-Path -Parent $full
    $dirId = if ($dir -and (Test-Path -LiteralPath $dir -PathType Container)) { [MlvProofPathIdentity]::Identity($dir) } else { $null }
    if (-not $dirId) {
        throw "Refusing to package: cannot read the physical identity of the directory holding $full."
    }
    $tail = Split-Path -Leaf $full
    if ((Get-DirectoryCaseSensitivity -Path $dir) -ne $true) {
        $tail = $tail.ToUpperInvariant()
    }
    $keys += "dir:${dirId}:$tail"
    return $keys
}

function Assert-DistinctProofPaths {
    param([Parameter(Mandatory = $true)][System.Collections.Specialized.OrderedDictionary]$Paths)
    # Every parent exists before the first key is taken, so no key depends on which directories
    # happened to exist (or another process created) while the keys were being read.
    foreach ($name in $Paths.Keys) {
        $parent = Split-Path -Parent ([System.IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Paths[$name])))
        if ($parent -and -not (Test-Path -LiteralPath $parent -PathType Container)) {
            New-Item -ItemType Directory -Force -Path $parent | Out-Null
        }
    }
    $seen = [System.Collections.Generic.Dictionary[string, string]]::new([System.StringComparer]::Ordinal)
    foreach ($name in $Paths.Keys) {
        $label = "$name ($($Paths[$name]))"
        foreach ($key in @(Get-OutputPathKeys -Path $Paths[$name])) {
            if ($seen.ContainsKey($key)) {
                throw "Refusing to package: $label and $($seen[$key]) are the same physical file."
            }
            $seen[$key] = $label
        }
    }
}

# r2 (adversary 29340af9 A2): a name checked once can be re-pointed afterwards (a hard link or a
# junction made by another process). Each protected file is held open for reading with
# FileShare.Read only, so no later write, truncate, rename-over or delete reaches its bytes
# through ANY name until this run ends; readers (the summarizer, Get-FileHash, Compress-Archive)
# still open it.
$script:proofHolds = [System.Collections.Generic.List[System.IDisposable]]::new()
function Add-ProofHold {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (Test-Path -LiteralPath $Path -PathType Leaf) {
        $script:proofHolds.Add([System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read))
    }
}
function Close-ProofHolds {
    foreach ($hold in $script:proofHolds) { $hold.Dispose() }
    $script:proofHolds.Clear()
}
# A failed run releases its holds too, also when a caller dot-sources it and survives the throw.
trap { Close-ProofHolds; break }

function Convert-ToInt64 {
    param([object]$Value)
    if ($null -eq $Value -or [string]::IsNullOrWhiteSpace([string]$Value)) {
        return 0L
    }
    [long]$Value
}

$root = (Resolve-Path -LiteralPath $RepoRoot).Path
if ([string]::IsNullOrWhiteSpace($SummaryPath)) {
    if ([string]::IsNullOrWhiteSpace($RunRoot)) {
        $SummaryPath = Join-Path $root ".claude-state\profiling\local-cuda-playback-dng-smoke-latest.json"
    }
    else {
        $SummaryPath = Join-Path (Resolve-RepoPath -Root $root -Path $RunRoot) "summary.json"
    }
}
else {
    $SummaryPath = Resolve-RepoPath -Root $root -Path $SummaryPath
}
if (!(Test-Path -LiteralPath $SummaryPath -PathType Leaf)) {
    throw "Summary not found: $SummaryPath"
}

$summaryFullPath = (Resolve-Path -LiteralPath $SummaryPath).Path
if ([string]::IsNullOrWhiteSpace($RunRoot)) {
    $RunRoot = Split-Path -Parent $summaryFullPath
}
else {
    $RunRoot = Resolve-RepoPath -Root $root -Path $RunRoot
}
if (!(Test-Path -LiteralPath $RunRoot -PathType Container)) {
    throw "Run root not found: $RunRoot"
}
$runRootResolved = (Resolve-Path -LiteralPath $RunRoot).Path

if ([string]::IsNullOrWhiteSpace($ReportPath)) {
    $ReportPath = Join-Path $runRootResolved "proof-report.md"
}
else {
    $ReportPath = Resolve-RepoPath -Root $root -Path $ReportPath
}
$jsonReportPath = [System.IO.Path]::ChangeExtension($ReportPath, ".json")

$summary = Get-Content -LiteralPath $summaryFullPath -Raw | ConvertFrom-Json -Depth 100

$hostSafe = if ([string]::IsNullOrWhiteSpace([string]$summary.host.name)) {
    [Environment]::MachineName
}
else {
    [string]$summary.host.name
}
$hostSafe = ($hostSafe -replace '[^A-Za-z0-9_.-]', '-')
$stamp = (Get-Date).ToUniversalTime().ToString("yyyyMMdd-HHmmss")
$packetDefaulted = [string]::IsNullOrWhiteSpace($PacketPath)
if ($packetDefaulted) {
    $packetParent = Split-Path -Parent $runRootResolved
    $PacketPath = Join-Path $packetParent "mlvapp-local-cuda-proof-$hostSafe-$stamp.zip"
}
else {
    $PacketPath = Resolve-RepoPath -Root $root -Path $PacketPath
}
$packetFullPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($PacketPath)
# Compress-Archive appends .zip when GetExtension is empty; name the file it will really write.
if (-not [System.IO.Path]::GetExtension($packetFullPath)) {
    $packetFullPath += ".zip"
}
# Compress-Archive has no literal form: [ ] * ? in either path select some OTHER directory, and
# the predicate skips a character escaped by a backtick that -Path then unescapes (r2 key3 B2).
foreach ($archivePath in @($packetFullPath, $runRootResolved)) {
    if ([System.Management.Automation.WildcardPattern]::ContainsWildcardCharacters($archivePath) -or $archivePath.Contains('`')) {
        throw "Refusing to package: Compress-Archive would expand the wildcard characters in $archivePath."
    }
}

$manifestPath = Join-Path $runRootResolved "local-cuda-proof-packet-manifest.json"
$proofPaths = [ordered]@{
    summary = $summaryFullPath
    markdownReport = $ReportPath
    jsonReport = $jsonReportPath
    manifest = $manifestPath
    packet = $packetFullPath
}
Add-ProofHold -Path $summaryFullPath
Assert-DistinctProofPaths -Paths $proofPaths
# r3 (adversary 7888b239 A1): an explicit packet that exists now is the one the caller asked to
# replace, and the packet step replaces only that physical file. r4 (adversary 511aadb6 A1/A2):
# opening it IS the existence check. The handle stays open, so nobody rewrites the file and its file
# id is never reused; it shares read and delete, so a packet inside the run root can still be read.
$packetOldHold = $null
if (-not $packetDefaulted -and -not $DryRun) {
    # r5 (adversary 588021d6 A1, hub ruling): the name is opened WITHOUT following a link and the
    # reparse attribute is read from that held handle, so a link of any kind at the packet path is
    # refused before anything is opened for delete. A link in a parent folder is not checked here.
    Initialize-PathIdentityType
    $packetOldHandle = [MlvProofPathIdentity]::HoldOldPacket($packetFullPath)
    if (-not $packetOldHandle.IsInvalid) {
        $script:proofHolds.Add($packetOldHandle)
        $packetOldAttributes = [MlvProofPathIdentity]::HandleAttributes($packetOldHandle)
        if ($packetOldAttributes -ne -1 -and ($packetOldAttributes -band 0x400)) {
            throw "Refusing to package: the packet path $packetFullPath is a link (symbolic link, junction or other reparse point); it is not replaced."
        }
        if ($packetOldAttributes -eq -1 -or ($packetOldAttributes -band 0x10)) {
            throw "Refusing to package: cannot hold the existing packet $packetFullPath to replace it."
        }
        $packetOldHold = $packetOldHandle
    }
    elseif (Test-Path -LiteralPath $packetFullPath) {
        throw "Refusing to package: cannot hold the existing packet $packetFullPath to replace it."
    }
}

$summarizerResult = Invoke-ProofSummarizer `
    -Repo $root `
    -Summary $summaryFullPath `
    -MarkdownReport $ReportPath `
    -JsonReport $jsonReportPath
# r2 (keys fable B1, opus B1): a name of a file that did not exist yet (an 8.3 short name of the
# JSON report) had only a spelling key above; now the reports exist, so check again by file id.
Assert-DistinctProofPaths -Paths $proofPaths
# A destination made into another's parent directory (adversary ba6c72f4 A1) leaves a report unwritten.
foreach ($reportFile in @($ReportPath, $jsonReportPath)) {
    if (-not (Test-Path -LiteralPath $reportFile -PathType Leaf)) {
        throw "Refusing to package: the summarizer did not write the report file $reportFile."
    }
}
Add-ProofHold -Path $ReportPath
Add-ProofHold -Path $jsonReportPath
$proofReport = Get-Content -LiteralPath $jsonReportPath -Raw | ConvertFrom-Json -Depth 100

if (Test-Path -LiteralPath $manifestPath -PathType Leaf) {
    Remove-Item -LiteralPath $manifestPath -Force
}

$sourceHead = Get-GitScalar -Repo $root -Args @("rev-parse", "HEAD")
$sourceBranch = Get-GitScalar -Repo $root -Args @("rev-parse", "--abbrev-ref", "HEAD")
$sourceStatus = Get-GitStatusLines -Repo $root

$manifest = [ordered]@{
    schema = "mlvapp-local-cuda-proof-packet.v1"
    status = if ($DryRun) { "planned" } else { "creating" }
    createdAtUtc = (Get-Date).ToUniversalTime().ToString("o")
    dryRun = [bool]$DryRun
    source = [ordered]@{
        host = $summary.host.name
        repoRoot = $root
        repoHead = $sourceHead
        branch = $sourceBranch
        gitStatus = @($sourceStatus)
    }
    summary = [ordered]@{
        path = $summaryFullPath
        artifact = Get-FileArtifact -Path $summaryFullPath
        schema = $summary.schema
        status = $summary.status
        dryRun = [bool]$summary.dryRun
        capturedAtUtc = $summary.capturedAtUtc
    }
    proofReport = [ordered]@{
        markdown = Get-FileArtifact -Path $ReportPath
        json = Get-FileArtifact -Path $jsonReportPath
        status = $proofReport.status
        topLevelStatus = $proofReport.topLevelStatus
        markdownExitCode = $summarizerResult.markdownExitCode
        jsonExitCode = $summarizerResult.jsonExitCode
        blockers = @($proofReport.blockers)
        warnings = @($proofReport.warnings)
        diagnosticSummary = $proofReport.diagnosticSummary
        diagnosticCodes = @($proofReport.diagnostics | ForEach-Object { [string]$_.code } | Where-Object {
                -not [string]::IsNullOrWhiteSpace($_)
            } | Select-Object -Unique)
        actionPlan = $proofReport.actionPlan
    }
    proof = [ordered]@{
        nvidiaRows = @($summary.host.nvidiaSmi.rows)
        releaseExeSha256 = $summary.artifacts.exe.sha256
        backendSha256 = $summary.artifacts.backend.sha256
        cudartSha256 = $summary.artifacts.cudart.sha256
        playbackStatus = $summary.proof.playback.status
        playbackCorrectnessValidated = [bool]$summary.proof.playback.correctnessValidated
        totalGpuTextureNoReadbackFrames = Convert-ToInt64 $summary.proof.playback.totalGpuTextureNoReadbackFrames
        totalFallbackFrames = Convert-ToInt64 $summary.proof.playback.totalFallbackFrames
        totalGlProbeActiveFrames = Convert-ToInt64 $summary.proof.playback.totalGlProbeActiveFrames
        totalGlParityMismatches = Convert-ToInt64 $summary.proof.playback.totalGlParityMismatches
        playbackAbStatus = $summary.proof.playbackAb.status
        cdngVerdict = $summary.proof.cdng.verdict
        dngHashVerdict = $summary.proof.cdng.dngHash.verdict
        candidateFrameCount = Convert-ToInt64 $summary.proof.cdng.candidateFrameCount
        candidateGpuExportAttemptedFrames = Convert-ToInt64 $summary.proof.cdng.candidateGpuExportAttemptedFrames
        candidateGpuExportReplacedFrames = Convert-ToInt64 $summary.proof.cdng.candidateGpuExportReplacedFrames
        candidateGpuExportTrustedFrames = Convert-ToInt64 $summary.proof.cdng.candidateGpuExportTrustedFrames
        candidateUseAsyncWriter = [bool]$summary.proof.cdng.asyncWriter.candidateUseAsyncWriter
        candidateUseAsyncWriterCompression = [bool]$summary.proof.cdng.asyncWriter.candidateUseAsyncWriterCompression
        candidateAsyncWriterOverlapRuns = Convert-ToInt64 $summary.proof.cdng.asyncWriter.candidateAsyncWriterOverlapRuns
        candidateAsyncWriterMaxActive = Convert-ToInt64 $summary.proof.cdng.asyncWriter.candidateAsyncWriterMaxActive
        candidateAsyncWriterMaxQueued = Convert-ToInt64 $summary.proof.cdng.asyncWriter.candidateAsyncWriterMaxQueued
        candidateAsyncWriterJobsStarted = Convert-ToInt64 $summary.proof.cdng.asyncWriter.candidateAsyncWriterJobsStarted
        candidateAsyncWriterJobsFinished = Convert-ToInt64 $summary.proof.cdng.asyncWriter.candidateAsyncWriterJobsFinished
        dngThroughputClassificationStatus = $summary.proof.cdng.throughputClassification.status
        dngThroughputClassifiedRuns = Convert-ToInt64 $summary.proof.cdng.throughputClassification.classifiedRunCount
        dngThroughputWallClockImprovedRuns = Convert-ToInt64 $summary.proof.cdng.throughputClassification.wallClockImprovedCount
        dngThroughputAttributionHoldRuns = Convert-ToInt64 $summary.proof.cdng.throughputClassification.attributionHoldCount
        dngThroughputDefaultPromotionCandidateRuns = Convert-ToInt64 $summary.proof.cdng.throughputClassification.defaultPromotionCandidateCount
        dngThroughputSuggestedOptimization = $summary.proof.cdng.throughputClassification.suggestedOptimization
        dngThroughputByCodec = if ($summary.proof.cdng.throughputClassificationByCodec) { @($summary.proof.cdng.throughputClassificationByCodec) } else { @() }
        dngThroughputByCase = if ($summary.proof.cdng.throughputClassificationByCase) { @($summary.proof.cdng.throughputClassificationByCase) } else { @() }
    }
    outputs = [ordered]@{
        runRoot = $runRootResolved
        packet = if ($DryRun) { $packetFullPath } else { $null }
        manifest = $manifestPath
    }
    files = @()
    proofBoundary = [ordered]@{
        packetOnly = $true
        provesDellSupport = $false
        provesRealtimePlayback = $false
        provesDngHashParity = $false
        notes = @(
            "This packet preserves the host-local CUDA proof outputs and their hashes.",
            "Quote hardware support or speed only from proofReport.status=QUOTABLE_PASS for the same host being claimed.",
            "A NOT_QUOTABLE packet is still useful for diagnosing fallback, missing NVIDIA/GL proof, DNG hash failures, or dry-run planning."
        )
    }
}

Write-JsonFile -Value ([pscustomobject]$manifest) -Path $manifestPath
$manifest["files"] = @(Get-ArtifactFileEntries -Root $runRootResolved | Where-Object {
    $_.relativePath -ne "local-cuda-proof-packet-manifest.json"
})
Write-JsonFile -Value ([pscustomobject]$manifest) -Path $manifestPath
# The manifest exists now too: the packet (planned or written) may not be any spelling of it or
# of the reports (adversary ba6c72f4 A2: a dry run plans one too).
Assert-DistinctProofPaths -Paths $proofPaths

if ($DryRun) {
    $manifest["status"] = "planned"
    Write-JsonFile -Value ([pscustomobject]$manifest) -Path $manifestPath
    $manifest | ConvertTo-Json -Depth 16
    Close-ProofHolds
    if ($StrictQuotable -and [string]$proofReport.status -ne "QUOTABLE_PASS") {
        exit 1
    }
    exit 0
}

$packetParent = Split-Path -Parent $packetFullPath
if ($packetParent) {
    New-Item -ItemType Directory -Force -Path $packetParent | Out-Null
}
# The default name is stamped before the summarizer runs, so a concurrent run on this host can
# pick the same name (adversary 22e8e96a A1). A default packet that exists, or any packet that
# appeared after the check above, belongs to another run and is never replaced.
$packetReplaceable = $null -ne $packetOldHold
$packetRefusal = "Refusing to package: $packetFullPath was written by another run; it is not replaced."
if ((Test-Path -LiteralPath $packetFullPath) -and -not $packetReplaceable) {
    throw $packetRefusal
}
# r3 (adversary 631e8917 A1): a junction on the way to the packet's directory can be retargeted
# between the archive write and the rename. The directory is held open (no delete sharing) and
# everything below uses its FINAL path, so the temp, the rename and the cleanup all name the one
# physical directory the archive was written into.
Initialize-PathIdentityType
$packetDirHold = [MlvProofPathIdentity]::HoldDirectory($packetParent)
if ($packetDirHold.IsInvalid) {
    throw "Refusing to package: cannot hold the packet directory $packetParent."
}
$script:proofHolds.Add($packetDirHold)
$packetDirFinal = [MlvProofPathIdentity]::FinalPath($packetDirHold)
if (-not $packetDirFinal) {
    throw "Refusing to package: cannot read the physical path of the packet directory $packetParent."
}
$packetFullPath = Join-Path $packetDirFinal (Split-Path -Leaf $packetFullPath)
if ([System.Management.Automation.WildcardPattern]::ContainsWildcardCharacters($packetFullPath) -or $packetFullPath.Contains('`')) {
    throw "Refusing to package: Compress-Archive would expand the wildcard characters in $packetFullPath."
}
$packetRefusal = "Refusing to package: $packetFullPath was written by another run; it is not replaced."
if ((Test-Path -LiteralPath $packetFullPath) -and -not $packetReplaceable) {
    throw $packetRefusal
}
# r3 (adversary 7888b239 A1): the name in the held directory must still be the packet held since
# the check (a junction moved meanwhile names another run's packet).
if ($packetReplaceable -and ([MlvProofPathIdentity]::Identity($packetFullPath) -ne [MlvProofPathIdentity]::HandleIdentity($packetOldHold))) {
    throw $packetRefusal
}
$manifest["status"] = "created"
$manifest["outputs"]["packet"] = $packetFullPath
Write-JsonFile -Value ([pscustomobject]$manifest) -Path $manifestPath
# r3 (adversary 8520f1a7 A1): a test of the name and a later write leave a window another run can
# write into. The archive goes to a fresh name of this run's own in the packet's directory, and one
# rename publishes it: without replace (fails atomically when any packet is there by then) unless
# the caller named an explicit packet that existed at the check. A left-behind temporary archive is
# named in the failure.
$packetTemp = Join-Path $packetDirFinal (".mlvapp-proof-packet-" + [guid]::NewGuid().ToString("N") + ".zip")
$manifestHold = [System.IO.File]::Open($manifestPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read)
$packetHold = $null
$packetOwnId = $null
$packetPublished = $false
$compressFailed = $false
try {
    try { Compress-Archive -Path (Join-Path $runRootResolved "*") -DestinationPath $packetTemp }
    catch { $compressFailed = $true; throw }
    # r3 (adversary 7888b239 A2): from here the archive is held (no other writer, rename or delete),
    # and what is held must be THIS run's archive: every entry is a run-root file the manifest
    # lists, with the same SHA-256, plus the manifest itself. A file changed in the gap between
    # Compress-Archive closing it and this hold fails here and is never published.
    $packetHold = [MlvProofPathIdentity]::HoldFile($packetTemp)
    if ($packetHold.IsInvalid) {
        $packetHold = $null
        throw "Refusing to package: the archive $packetTemp was taken by another process before it could be held."
    }
    $expected = [System.Collections.Generic.Dictionary[string, string]]::new([System.StringComparer]::Ordinal)
    foreach ($f in @($manifest["files"])) { $expected[[string]$f.relativePath] = [string]$f.sha256 }
    $expected["local-cuda-proof-packet-manifest.json"] = [Convert]::ToHexString(
        [System.Security.Cryptography.SHA256]::HashData([System.IO.File]::ReadAllBytes($manifestPath)))
    $archived = [System.Collections.Generic.Dictionary[string, string]]::new([System.StringComparer]::Ordinal)
    $entryCount = 0
    $entryNames = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $runDirs = @(Get-ChildItem -LiteralPath $runRootResolved -Recurse -Directory | ForEach-Object {
        Get-RelativeArtifactPath -Root $runRootResolved -Path $_.FullName
    })
    Add-Type -AssemblyName System.IO.Compression
    $zipStream = [MlvProofPathIdentity]::ReadStream($packetHold)
    try {
        $zip = [System.IO.Compression.ZipArchive]::new($zipStream, [System.IO.Compression.ZipArchiveMode]::Read, $true)
        foreach ($entry in $zip.Entries) {
            $entryName = $entry.FullName -replace '\\', '/'
            # r4 (adversary 37ea0309 A1): a repeated name would hide the first entry's hash.
            if (-not $entryNames.Add($entryName.TrimEnd('/'))) { throw "it repeats the entry name $entryName" }
            if ($entryName.EndsWith('/')) {
                # r4 (adversary 511aadb6 A3): a directory entry is empty and names a directory of this run.
                if ($entry.Length -ne 0 -or $runDirs -cnotcontains $entryName.Substring(0, $entryName.Length - 1)) {
                    throw "its directory entry $entryName is not an empty entry for a directory of this run"
                }
                continue
            }
            $entryCount++
            $entryStream = $entry.Open()
            try { $archived[$entryName] = [Convert]::ToHexString([System.Security.Cryptography.SHA256]::HashData($entryStream)) }
            finally { $entryStream.Dispose() }
        }
        $zip.Dispose()
    }
    catch {
        throw "Refusing to package: the archive $packetTemp is not a readable zip of this run ($($_.Exception.Message))."
    }
    finally {
        $zipStream.Dispose()
    }
    $archiveMatches = $entryCount -eq $expected.Count
    foreach ($key in $expected.Keys) {
        if (-not $archived.ContainsKey($key) -or $archived[$key] -ne $expected[$key]) { $archiveMatches = $false }
    }
    if (-not $archiveMatches) {
        throw "Refusing to package: the archive $packetTemp does not hold exactly this run's files; it is not published."
    }
    $packetOwnId = [MlvProofPathIdentity]::HandleIdentity($packetHold)
    if ($packetReplaceable) {
        # r3 (adversary 631e8917 A2): the base replaced an explicit read-only packet (Remove-Item
        # -Force). The old packet is held for delete only now, after the last reader, and must still
        # be the physical file held since the check. It loses ReadOnly and is deleted through its
        # own handle; the rename below then never replaces anything.
        $packetOldDelete = [MlvProofPathIdentity]::HoldFile($packetFullPath)
        $script:proofHolds.Add($packetOldDelete)
        $packetOldId = [MlvProofPathIdentity]::HandleIdentity($packetOldDelete)
        if (-not $packetOldId -or $packetOldId -ne [MlvProofPathIdentity]::HandleIdentity($packetOldHold)) {
            throw $packetRefusal
        }
        $packetAttributes = [System.IO.File]::GetAttributes($packetFullPath)
        if ($packetAttributes -band [System.IO.FileAttributes]::ReadOnly) {
            [System.IO.File]::SetAttributes($packetFullPath, $packetAttributes -band (-bnot [System.IO.FileAttributes]::ReadOnly))
        }
        [MlvProofPathIdentity]::MarkDelete($packetOldDelete)
        $packetOldDelete.Dispose()
        $packetOldHold.Dispose()
    }
    try {
        [MlvProofPathIdentity]::RenameNoReplace($packetHold, $packetFullPath)
        $packetPublished = $true
    }
    catch {
        # A Win32Exception arrives wrapped in MethodInvocationException; the name is the test.
        if (Test-Path -LiteralPath $packetFullPath) {
            throw $packetRefusal
        }
        throw
    }
}
catch {
    # r4 (adversary 37ea0309 A2/A3): only the file held open, with its file id read through that
    # handle after its contents were proven to be this run's, is deleted, and only through that
    # handle. On any other failure the temporary archive is left alone and named.
    $packetFailure = $_
    if ($packetOwnId) {
        try { [MlvProofPathIdentity]::MarkDelete($packetHold) } catch { $packetOwnId = $null }
    }
    if ($packetOwnId) { throw $packetFailure }
    # r5 (adversary 588021d6 A2, ACCEPTED pre-existing cmdlet window): a failing Compress-Archive
    # deletes its own unfinished output BY NAME (master does the same), so this run never vouches for it.
    if ($compressFailed) {
        throw "$($packetFailure.Exception.Message) Compress-Archive failed; it may have removed $packetTemp. A temporary archive may be left at $packetTemp."
    }
    throw "$($packetFailure.Exception.Message) A temporary archive may be left at $packetTemp; this run did not delete it."
}
finally {
    $manifestHold.Dispose()
    if ($packetHold -and -not $packetPublished) { $packetHold.Dispose() }
}
# The packet stays held by the handle that verified and renamed it (ba6c72f4 A4, 7888b239 A2), so
# its hash is read through that handle, never through a name.
$script:proofHolds.Add($packetHold)
$packetHashStream = [MlvProofPathIdentity]::ReadStream($packetHold)
try {
    $packetLength = $packetHashStream.Length
    $packetSha256 = [Convert]::ToHexString([System.Security.Cryptography.SHA256]::HashData($packetHashStream))
}
finally {
    $packetHashStream.Dispose()
}
$packetArtifact = [pscustomobject]@{
    path = $packetFullPath
    exists = $true
    length = $packetLength
    lastWriteTime = (Get-Item -LiteralPath $packetFullPath).LastWriteTime
    sha256 = $packetSha256
}
$manifest["outputs"]["packet"] = $packetArtifact.path
$manifest["packet"] = $packetArtifact
Write-JsonFile -Value ([pscustomobject]$manifest) -Path $manifestPath

$manifest | ConvertTo-Json -Depth 16
Close-ProofHolds
if ($StrictQuotable -and [string]$proofReport.status -ne "QUOTABLE_PASS") {
    exit 1
}
