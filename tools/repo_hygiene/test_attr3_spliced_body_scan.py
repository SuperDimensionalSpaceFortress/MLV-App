"""Hygiene guard: the helper BODIES that generators splice into an emitted job are write-scanned.

tools/repo_hygiene/attr3_publish_write_scan.ps1 reads each generator's ``$template`` here-string with
its placeholders neutralised. A module helper that a generator splices into the emitted job
(``Get-AttrCudaEmbeddedFunctionSource -Name @(...)`` -> ``__EMBEDDED_FUNCTIONS__``) reached the scan
by NAME only, as a known command: its BODY was never read. A raw write into ``$Pub`` inside such a
body therefore passed ``test_every_emitted_template_parses_and_trips_no_rule``
(ATTR3-SCANNER-HARDEN-1; CoS Prevention note on #432).

The scan now takes ``-SpliceSource`` (generators / modules whose splice call sites enumerate the
spliced function names) and reports what its rules (R1 to R6) find in every body the real extractor
returns. This file pins that, and carries the policy: the INERT_* lists (pure computation, stream
plumbing, read-only members, admitted by member NAME, not by receiver type) and the reviewed ALLOWLIST. The helpers that ARE the
runtime safety boundary (Publish-AttrCuda*, New-AttrCudaDirectory, Remove-AttrCuda*) legitimately hold
the raw writes and deletes the templates may not, so each (function, rule, offending token) is listed
with a count and a one-line reason. A finding not on the list fails; a row whose count no longer
matches fails; a row that matches nothing fails.

Grammar and non-promises (declared before r2, written in the scan's header and pinned by
SplicedBodyScanHeaderTests): the scan is the PowerShell language AST over the template and over each
body Get-AttrCudaEmbeddedFunctionSource splices. It does no runtime evaluation, does not scan code a job
dot-sources or imports at runtime, and trusts the allowlist rows as reviewed. A test below that says a
body is "clean" means clean under that grammar, and no more.
"""

from __future__ import annotations

import ast
import functools
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0

ROOT = Path(__file__).resolve().parents[2]
SCANNER = ROOT / "tools" / "repo_hygiene" / "attr3_publish_write_scan.ps1"
BACHELOR = ROOT / "tools" / "profiling" / "bachelor"
PWSH = shutil.which("pwsh")

# The scanned templates (the same set test_playback_attr_3_cuda_behaviour.JOB_TEMPLATES scans).
TEMPLATE_GENERATORS = (
    ROOT / "tools" / "profiling" / "ultramagnus" / "playback-attr-3-cuda-dll-job.ps1",
    BACHELOR / "playback-attr-3-cuda-stage-job.ps1",
    BACHELOR / "playback-attr-3-cuda-job.ps1",
    BACHELOR / "attr3-stage-fixture-job.ps1",
    BACHELOR / "attr3-stage-smoke-runner-job.ps1",
)

# Every file that calls Get-AttrCudaEmbeddedFunctionSource to splice helpers into a job that runs
# unattended on a measurement host. The first five are the scanned templates above; the rest splice
# into jobs whose templates are NOT scanned today (see the scan's EXPLICIT LIMITS), but the helper
# text they carry is the same text, so their names are enumerated too.
SPLICE_SOURCES = TEMPLATE_GENERATORS + (
    BACHELOR / "reference-frame-runner-job.ps1",
    BACHELOR / "Attr3FootagePresenceJob.psm1",
    BACHELOR / "Attr3FootageReadRateJob.psm1",
    BACHELOR / "Attr3FootageStageJob.psm1",
    ROOT / "tools" / "profiling" / "dual-venue" / "DualVenueRunner.psm1",
)

# EXPORT-VENUE-LEG-1 r6: a generator that calls the extractor with a COMPUTED -Name list (an embedding closure it follows at run time) and
# re-defines the bodies with Set-Item function: cannot be handed to the scan as a splice source: the scan reports both lines as findings
# (rule splice: "the -Name list is not a literal list of function names", "an alias: or function: path could define a command"), by design.
# It is listed here instead, so the "every extractor caller is accounted for" test still sees it, and
# test_a_dynamic_splice_source_embeds_only_bodies_the_scan_already_enumerates proves that everything it embeds (its -DescribeTemplate list)
# is a body the scan DID enumerate and clear from a literal splice source. Nothing is added to the scan itself.
DYNAMIC_SPLICE_SOURCES = (
    BACHELOR / "export-stage-job.ps1",
)

# Files that name the extractor without calling it: the defining module (comments and the export
# list), the display-identity parser (its header documents how the job embeds it) and the scan itself
# (it looks for the call by name).
SPLICE_DEFINITION_FILES = {
    BACHELOR / "AttrCudaArtifacts.psm1",
    ROOT / "tools" / "profiling" / "gui-smoke-display-identity.ps1",
    SCANNER,
}

# R4 members that are pure in-memory computation, enum constants or collection / string / date / hash
# plumbing: none of them opens, writes, moves or deletes a file, starts a process, or touches the
# registry or the network. They are what the scan's template-side R4 list already admits (double::Parse,
# math::*, regex::*, string::IsNullOrWhiteSpace, IO.Path::GetFullPath, ...) plus the same kind of
# member a helper body needs. Anything with a side effect (IO.File::*, IO.Directory::*, IO.FileStream::new,
# a stream .Write/.Read, a Win32 call, Process::Start, a runspace) is NOT here and needs an ALLOWLIST row.
INERT_STATIC = frozenset("""
BitConverter::ToString BitConverter::ToUInt16 Convert::FromBase64String DateTime::UtcNow DateTimeKind::Local
DateTimeKind::Unspecified DateTimeKind::Utc Environment::NewLine Globalization.DateTimeStyles::RoundtripKind
Globalization.NumberStyles::AllowDecimalPoint IO.FileAccess::Read IO.FileAccess::Write IO.FileAttributes::ReparsePoint
IO.FileMode::CreateNew IO.FileMode::Open IO.FileOptions::SequentialScan IO.FileShare::None IO.FileShare::Read
IO.FileShare::ReadWrite IO.MemoryStream::new IO.Path::GetDirectoryName IO.Path::GetExtension IO.Path::GetFileName
IO.Path::GetPathRoot IO.SeekOrigin::Begin IntPtr::Zero IntPtr::new Math::Abs Math::Ceiling Math::Round
Security.Cryptography.HashAlgorithmName::SHA256 Security.Cryptography.IncrementalHash::CreateHash
Security.Cryptography.SHA256::Create StringComparison::Ordinal
System.Collections.Generic.HashSet[int]::new System.Collections.Generic.List[System.IO.FileSystemInfo]::new
System.Collections.Generic.List[string]::new System.Collections.Generic.Stack[System.IO.FileSystemInfo]::new
System.Collections.Hashtable::Synchronized System.Diagnostics.Stopwatch::StartNew
System.Globalization.CultureInfo::InvariantCulture System.Globalization.DateTimeStyles::AdjustToUniversal
System.Globalization.DateTimeStyles::AssumeUniversal System.InvalidOperationException::new
System.Runtime.InteropServices.Marshal::GetLastWin32Error System.Runtime.InteropServices.Marshal::SizeOf
Runtime.InteropServices.Marshal::GetLastWin32Error System.Text.StringBuilder::new
System.Threading.ManualResetEventSlim::new Text.Encoding::ASCII Text.Encoding::UTF8
Text.RegularExpressions.RegexOptions::IgnoreCase Text.UTF8Encoding::new Text.UnicodeEncoding::new Diagnostics.Stopwatch::StartNew
byte[]::new datetime::MinValue datetime::Parse datetime::SpecifyKind datetime::TryParse double::IsFinite
double::IsInfinity guid::NewGuid int64::TryParse int::TryParse math::Max math::Min regex::IsMatch regex::Match
regex::Replace string::Equals string::IsNullOrEmpty
""".split())
INERT_INSTANCE = frozenset("""
.AddSeconds() .Append() .AppendData() .ComputeHash() .ExceptWith() .GetBytes() .GetHashAndReset() .GetString()
.IndexOf() .Pop() .Push() .Split() .ToArray() .ToCharArray() .ToFileTimeUtc() .ToLocalTime() .TrimEnd()
.Copy() .DangerousGetHandle() .EnumerateFileSystemInfos() .Remove()
""".split())
# Resource plumbing on an object a flagged call already produced: the side effect, if any, is the call
# that produced it (an open, a .Write, a process start), which stays a finding. By name, not by receiver.
INERT_INSTANCE |= frozenset("""
.Close() .Dispose() .EndInvoke() .Flush() .Read() .ReadByte() .ReadLine() .ReadToEndAsync() .Seek() .Set()
.Stop() .Wait() .WaitOne()
""".split())
# HFR-NATIVE-60FPS-FULLRES-1-MERGE-MASTER r5 (CI-3, Dot 6542725503): double::IsNaN is the same pure value predicate as double::IsInfinity
# and double::IsFinite above (a bool from a double; no file, process, registry or network). The conform-aware AttrCuda oracle uses
# IsNaN / IsInfinity because Windows PowerShell 5.1 has no double::IsFinite. A side-effecting call in the same body is still a finding
# (test_a_raw_pub_write_added_to_a_real_spliced_helper_is_caught; ...IsNaNIsAPurePredicateButAWriteBesideItIsStillCaught below).
INERT_STATIC |= frozenset("double::IsNaN".split())
# EXPORT-KILL-DESCENDANT-CONFIRM-1 r2: the process-tree helpers (Get-AttrCudaProcessTreeSnapshot, Wait-AttrCudaProcessTreeGone) walk the rows of one Win32_Process scan in memory.
# Math::Floor / Max / Min are the same pure arithmetic as Math::Abs / Ceiling / Round above; HashSet / List / Queue of int64 or object are the same in-memory collections as the
# HashSet[int] / List[string] / Stack[...] entries above, and .Enqueue() / .Dequeue() are the queue twins of .Push() / .Pop(). None opens, writes, moves or deletes anything. A
# side-effecting call in the same body is still a finding (the allowlist rows below pin each body's exact set).
INERT_STATIC |= frozenset("""
Math::Floor Math::Max Math::Min System.Collections.Generic.HashSet[int64]::new System.Collections.Generic.List[int64]::new
System.Collections.Generic.Queue[int64]::new System.Collections.Generic.Queue[object]::new
""".split())
INERT_INSTANCE |= frozenset(".Dequeue() .Enqueue()".split())
# Read-only: they return data and cannot create, write, move or delete anything.
INERT_STATIC |= frozenset("""
Environment::GetFolderPath IO.DriveInfo::new IO.File::OpenRead IO.File::ReadAllBytes IO.File::ReadAllLines
""".split())
# R1 commands that only read or report (not on the template allowlist, which is deliberately narrower).
# New-Object is NOT here: it can build a StreamWriter, so each type it builds needs its own row.
INERT_COMMANDS = frozenset("Get-Command Get-Counter Get-Item Group-Object Write-Warning".split())

# An R5 finding on `$local.property = ...` is inert only when the scan proves the receiver is an object
# this same body just BUILT: every assignment to the variable is a hashtable / [ordered] / [pscustomobject]
# literal ("literal") or a New-Object / [Type]::new of a type on INERT_LOCAL_TYPES ("constructed:<Type>").
# A receiver that came from a command, a member or a parameter ("other", "unbound", "nested", ...) can be a
# foreign object, and `$f = Get-Item $Pub; $f.Attributes = ...` is a file write: that stays a finding and
# needs a reviewed ALLOWLIST row. The scan reports the receiver's origin; this file decides.
LOCAL_PROPERTY_SET = re.compile(r"^\$(?!Work\b|Pub\b|Cache\b|AgentRoot\b|Root\b)[A-Za-z_]\w*(\.\w+)+$")
# Types a body builds only to fill in and hand to an effectful call that is itself a finding (Process.Start):
# setting their fields touches no file, process or registry. A variable that is ALSO bound some other way
# (foreach, [ref], -OutVariable, a parameter, a multi-target assignment) is no longer provably this object.
INERT_LOCAL_TYPES = frozenset("""
System.Diagnostics.ProcessStartInfo Diagnostics.ProcessStartInfo
""".split())


def local_property_set_is_inert(finding: dict) -> bool:
    if finding["rule"] != "R5" or not LOCAL_PROPERTY_SET.match(finding["token"]):
        return False
    origins = [o for o in finding.get("origin", "").split(";") if o]
    return bool(origins) and all(
        o == "literal" or (o.startswith("constructed:") and o[len("constructed:"):] in INERT_LOCAL_TYPES) for o in origins)

# (function, rule, offending token) -> (how many times the body holds it, one-line reason). REVIEWED
# rows only: every row names a helper whose job is to be the runtime boundary, or a read-only / inert
# use of a flagged shape. The count pins the row: a second raw write of an already listed kind in the
# same body changes the count and fails. Never add a row to silence a finding without reading the body.
ALLOWLIST: dict[tuple[str, str, str], tuple[int, str]] = {}


def _allow(function: str, reason: str, *rows: tuple[str, str, int]) -> None:
    """One helper, one reason, every (rule, token, count) the body holds for it."""
    for rule, token, count in rows:
        assert (function, rule, token) not in ALLOWLIST, (function, rule, token)
        ALLOWLIST[(function, rule, token)] = (count, reason)


_IN_MEMORY = "in-memory object or buffer only; no file, process or registry access"
_TYPE_NAME = "reads the exception's type name inside a catch block to report it; nothing is reflected into or invoked"
_LOCAL_BLOCK = "invokes a script block bound to a local variable in this same body, so the block's text is inside the scanned body"

# ---- VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3 (adversary A3 on ce5a0380): the stage lock and its test-only seams ----
_allow("Enter-AttrCudaStageLock",
       "named stage lock (kernel mutex, no file) on the root's physical id and the sha; Write-Host prints STAGE_LOCK_WAIT to job stdout before a busy wait (r4 G5); "
       "WriteAllText only for test-only -WaitMarkerPath",
       ("R4", "Threading.Mutex::new", 1), ("R4", "IO.File::WriteAllText", 1), ("R1", "Write-Host", 1))
_allow("Enter-AttrCudaStageLock",
       "r14 A2/r16 A1: opens the root ONCE (list+read-attributes, no share-delete, kept open); reads its id, GUID and drive-letter final paths and drive type; nothing written",
       ("R1", "Add-Type", 1), ("R4", "AttrCudaWin32.StageRootVolumeNative::CreateFileW", 1), ("R4", "Text.StringBuilder::new", 2),
       ("R4", "AttrCudaWin32.StageRootVolumeNative::GetFinalPathNameByHandleW", 2), ("R4", "AttrCudaWin32.StageRootVolumeNative::GetDriveTypeW", 1),
       ("R4", "AttrCudaWin32.FileIdNative+FileIdInfo::new", 1), ("R4", "AttrCudaWin32.FileIdNative::GetFileInformationByHandle", 1))
_allow("Wait-AttrCudaTestHold",
       "test-only seam: writes '<Path>.reached' only when a test passed -Path; production passes none and the body returns before it",
       ("R4", "IO.File::WriteAllText", 1))

# ---- the runtime WRITE / DELETE boundary: every raw write or delete lives here, behind a slot or ownership proof ----
_allow("Assert-AttrCudaWritableFileSlot",
       "replace-in-place of a fixed derived publish name: removes the stale plain FILE in the slot after refusing a directory, a reparse point and a multi-link file",
       ("R1", "Remove-Item", 1))
_allow("Publish-AttrCudaText",
       "publish write into the slot Assert-AttrCudaWritableFileSlot just proved: a journalled CreateNew stream (.Write) with -OwnedJournal, else WriteAllText",
       ("R4", ".Write()", 1), ("R4", "IO.File::WriteAllText", 1))
_allow("Publish-AttrCudaBytes",
       "publish write of a byte array into the slot Assert-AttrCudaWritableFileSlot just proved (journalled stream, else WriteAllBytes)",
       ("R4", ".Write()", 1), ("R4", "IO.File::WriteAllBytes", 1))
_allow("Publish-AttrCudaFileCopy",
       "publish copy into the slot Assert-AttrCudaWritableFileSlot just proved: the source is opened read-only; journalled stream .CopyTo, else Copy-Item",
       ("R1", "Copy-Item", 1), ("R4", ".CopyTo()", 1), ("R4", "IO.File::Open", 1))
_allow("Publish-AttrCudaFileMove",
       "publish rename into the slot Assert-AttrCudaWritableFileSlot just proved",
       ("R1", "Move-Item", 1))
_allow("Publish-AttrCudaFileMoveNonOverwriting",
       "File.Move(overwrite=false) into the slot Assert-AttrCudaNonOverwritingFileSlot just proved; an occupied destination throws and nothing moves",
       ("R4", "IO.File::Move", 1))
_allow("Publish-AttrCudaFileReplace",
       "atomic File.Replace(src, dst, NullString) overwriting a proved single-link non-reparse leaf under -TrustedRoot without vacating the slot; NullString passes CLI (string)null instead of ''",
       ("R4", "IO.File::Replace", 1), ("R4", "NullString::Value", 1))
_allow("Publish-AttrCudaDirectoryMoveNonOverwriting",
       "Directory.Move into the slot Assert-AttrCudaNonOverwritingFileSlot just proved; an occupied destination throws and nothing moves",
       ("R4", "IO.Directory::Move", 1))
_allow("New-AttrCudaDirectory",
       "the directory-creation boundary: parent proved to be a non-link directory and the name absent or a plain directory before New-Item",
       ("R2", "New-Item", 1))
_allow("New-AttrCudaOwnedRoot",
       "creates a FRESH journalled root: a standing tree is swept by proof or renamed aside (nothing deleted), then New-Item; -TrustedRoot forwards this function's own parameter",
       ("R2", "New-Item", 1), ("R2", "Remove-AttrCudaTree", 1), ("R4", "IO.Directory::Move", 1))
_allow("New-AttrCudaOwnedFileStream",
       "FileMode.CreateNew / FileAccess.Write: creates a NEW file (never touches an existing one) and journals the identity read off that creating handle",
       ("R4", "IO.FileStream::new", 1))
_allow("Add-AttrCudaOwnedRecord",
       "appends one record to the creator journal through CreateFileW with FILE_APPEND_DATA only (no truncate, no overwrite); a link or second-name journal is refused first",
       ("R4", ".Write()", 2), ("R4", "AttrCudaWin32.FileIdNative::CreateFileW", 2), ("R4", "IO.FileStream::new", 1),
       ("R4", "Microsoft.Win32.SafeHandles.SafeFileHandle::new", 1))
_allow("Add-AttrCudaTraceLine",
       "appends one line to the caller's -TracePath (the job's logs\\<JobId>.trace.txt under its provisioning root, never a publish destination) and creates that file's parent directory",
       ("R4", "IO.Directory::CreateDirectory", 1), ("R4", "IO.Directory::Exists", 1), ("R4", "IO.File::AppendAllText", 1))
_allow("Remove-AttrCudaTree",
       "deletes an EMPTY directory (recurse=false) the trusted-root tree walk already proved is below the root and not a reparse point; non-empty or linked trees are left",
       ("R4", "IO.Directory::Delete", 2))
_allow("Remove-AttrCudaFileByProof",
       "the identity-checked delete primitive: opens by handle, re-reads the file id, and sets delete-on-close only while it is still the proved object with one name",
       ("R4", "AttrCudaWin32.FileIdNative+FileBasicInfo::new", 1), ("R4", "AttrCudaWin32.FileIdNative+FileDispositionInfo::new", 1),
       ("R4", "AttrCudaWin32.FileIdNative+FileIdInfo::new", 1), ("R4", "AttrCudaWin32.FileIdNative::CloseHandle", 1),
       ("R4", "AttrCudaWin32.FileIdNative::CreateFileW", 1), ("R4", "AttrCudaWin32.FileIdNative::GetFileInformationByHandle", 1),
       ("R4", "AttrCudaWin32.FileIdNative::SetFileInformationByHandle", 3), ("R4", "IO.FileStream::new", 1),
       ("R4", "Microsoft.Win32.SafeHandles.SafeFileHandle::new", 1))
_allow("New-AttrCudaFileSymlink",
       "the module's only symbolic-link creation: one link in the job-private view directory naming a read-only owner original; no -Force, never overwrites",
       ("R2", "New-Item", 2))
_allow("New-AttrCudaOwnerFootageView",
       "view COPY created with CreateNew under a neutral name in the job-private view directory; the owner original is only read through the read-only pin",
       ("R4", ".CopyTo()", 1), ("R4", "IO.File::Open", 1))
_allow("Test-AttrCudaSymlinkCapability",
       "throwaway 4097-byte probe target created with CreateNew under a GUID name in the job's own view directory, read back through the probe link",
       ("R1", "New-Object byte[]", 1), ("R4", ".Write()", 1), ("R4", "IO.File::Open", 1))

# ---- read-only opens and identity queries ----
_allow("Get-AttrCudaFileId",
       "read-only identity query: CreateFileW with read-attribute access, GetFileInformationByHandle, CloseHandle; creates, writes and deletes nothing",
       ("R4", "AttrCudaWin32.FileIdNative+FileIdInfo::new", 1), ("R4", "AttrCudaWin32.FileIdNative::CloseHandle", 1),
       ("R4", "AttrCudaWin32.FileIdNative::CreateFileW", 1), ("R4", "AttrCudaWin32.FileIdNative::GetFileInformationByHandle", 1))
_allow("Get-AttrCudaFileSha256Blocks",
       "FileStream opened FileMode.Open / FileAccess.Read to hash a file in blocks; read-only",
       ("R4", "IO.FileStream::new", 1))
_allow("Get-AttrCudaPresentMonEventsLost",
       "reads the head and tail of PresentMon's stderr (File.Open Open/Read/ReadWrite-share); the byte buffers are in memory",
       ("R1", "New-Object byte[]", 2), ("R4", "IO.File::Open", 1))
for _name in ("Add-AttrCudaPresentMonEventsLostDetailToReport", "Add-AttrCudaPresentMonOrphanSweepDetailToReport"):
    _allow(_name, "asks the report dictionary's own key comparer (its public Comparer) which key it matched for `reason`; pure in-memory comparison, read-only",
           ("R4", ".Equals()", 1), ("R4", ".Compare()", 1))
_allow("Open-AttrCudaReadOnlyHandle",
       "File.Open with FileMode.Open / FileAccess.Read / FileShare.Read: the read-only pin on an owner original; it cannot write",
       ("R4", "IO.File::Open", 1))
_allow("Publish-AttrCudaBoundedTextCopy",
       "reads the tail of -Source (File.Open Open/Read); the bounded text is then published through Publish-AttrCudaText, never written here",
       ("R1", "New-Object byte[]", 1), ("R4", "IO.File::Open", 1))
_allow("Assert-AttrCudaBuildManifest",
       "r10/r12: decodes the manifest bytes already read and hashed (a MemoryStream), opens no file; its COMMIT_MISMATCH is an in-memory InvalidOperationException with the commit in Data",
       ("R4", "IO.StreamReader::new", 1), ("R4", ".ReadToEnd()", 1), ("R4", "InvalidOperationException::new", 1))
_allow("Read-AttrCudaOwnedJournal",
       "reads the creator journal (File.Open Open/Read, ReadWrite share) through a StreamReader; read-only",
       ("R4", "IO.File::Open", 1), ("R4", "IO.StreamReader::new", 1))

# ---- Win32 / Add-Type: type definition, display and session queries, input nudges (none touches a file) ----
_allow("Initialize-AttrCudaFileIdNative",
       "defines the AttrCudaWin32.FileIdNative P/Invoke type (CreateFileW, GetFileInformationByHandle, SetFileInformationByHandle, CloseHandle) once per process",
       ("R1", "Add-Type", 1))
_allow("Test-AttrCudaPresentMonTraceReady",
       "defines the PresentMonProbe P/Invoke type and asks whether PresentMon's trace session is live for -Proc; read-only",
       ("R1", "Add-Type", 1), ("R4", "AttrCudaWin32.PresentMonProbe::Probe", 1))
_allow("Get-AttrCudaSessionLocked",
       "reads whether the console session is locked through WTS APIs and a native buffer; read-only",
       ("R1", "Add-Type", 1), ("R4", "MLVAppAttrCudaSessionLock.NativeMethods::ProcessIdToSessionId", 1),
       ("R4", "MLVAppAttrCudaSessionLock.NativeMethods::WTSFreeMemory", 1),
       ("R4", "MLVAppAttrCudaSessionLock.NativeMethods::WTSQuerySessionInformationW", 1),
       ("R4", "System.Runtime.InteropServices.Marshal::ReadInt32", 3))
_allow("Get-AttrCudaWindowsDisplayInventory",
       "enumerates display adapters and monitors through EnumDisplay* (Add-Type defines the structs); read-only, the New-Object instances are the in-memory structs",
       ("R1", "Add-Type", 1), ("R1", "New-Object AttrCudaDevMode", 1), ("R1", "New-Object AttrCudaDisplayDevice", 2),
       ("R1", "New-Object System.Collections.Generic.List[object]", 1), ("R4", ".GetType()", 1),
       ("R4", "AttrCudaNativeDisplay::EnumDisplayDevices", 1), ("R4", "AttrCudaNativeDisplay::EnumDisplayDevicesNamed", 1),
       ("R4", "AttrCudaNativeDisplay::EnumDisplaySettings", 1))
_allow("Register-AttrCudaDisplayWakeNativeMethods",
       "defines the display-wake P/Invoke types (SendInput, SetThreadExecutionState, SystemParametersInfo, the input-desktop nudge); declaration only",
       ("R1", "Add-Type", 1))
for _name, _token in (("Get-AttrCudaScreensaverActive", "SystemParametersInfo"), ("Get-AttrCudaScreensaverRunning", "SystemParametersInfo"),
                      ("Get-AttrCudaScreensaverSecure", "SystemParametersInfo"), ("Get-AttrCudaScreensaverTimeoutSeconds", "SystemParametersInfoInt")):
    _allow(_name, "reads one screen-saver setting through SystemParametersInfo (a SPI_GET code); read-only",
           ("R4", f"MLVAppAttrCudaDisplayWake.NativeMethods::{_token}", 1))
_allow("Start-AttrCudaDisplayWake",
       "wakes the display: one synthetic input event (SendInput) and SetThreadExecutionState to keep it awake; touches no file",
       ("R4", "MLVAppAttrCudaDisplayWake.NativeMethods::SendInput", 1),
       ("R4", "MLVAppAttrCudaDisplayWake.NativeMethods::SetThreadExecutionState", 1))
_allow("Stop-AttrCudaDisplayWake",
       "restores ES_CONTINUOUS through SetThreadExecutionState; touches no file",
       ("R4", "MLVAppAttrCudaDisplayWake.NativeMethods::SetThreadExecutionState", 1))
_allow("Invoke-AttrCudaInputDesktopNudge",
       "runs the input-desktop nudge type with a join timeout; touches no file",
       ("R4", "MLVAppAttrCudaDisplayWake.InputDesktopNudge::Run", 1))

# ---- runspaces and child processes ----
_allow("Start-AttrCudaDisplayWakeKeepAlive",
       "runs the display keep-alive loop in a background runspace; the loop is a script block in this body (scanned) and only probes and nudges input",
       ("R4", ".AddArgument()", 5), ("R4", ".AddScript()", 1), ("R4", ".BeginInvoke()", 1), ("R4", ".Open()", 1),
       ("R4", "MLVAppAttrCudaDisplayWake.InputDesktopNudge::Run", 1), ("R4", "System.Management.Automation.PowerShell::Create", 1),
       ("R4", "System.Management.Automation.Runspaces.InitialSessionState::CreateDefault", 1),
       ("R4", "System.Management.Automation.Runspaces.RunspaceFactory::CreateRunspace", 1),
       ("R4", "System.Management.Automation.Runspaces.SessionStateFunctionEntry::new", 2))
_allow("Invoke-AttrCudaBoundedProbe",
       "runs one named read-only probe function in a throwaway runspace to bound its wall time; that function is itself a spliced body scanned on its own",
       ("R4", ".AddCommand()", 1), ("R4", ".BeginInvoke()", 1), ("R4", ".Open()", 1),
       ("R4", "System.Management.Automation.PowerShell::Create", 1),
       ("R4", "System.Management.Automation.Runspaces.InitialSessionState::CreateDefault", 1),
       ("R4", "System.Management.Automation.Runspaces.RunspaceFactory::CreateRunspace", 1),
       ("R4", "System.Management.Automation.Runspaces.SessionStateFunctionEntry::new", 2))
_allow("Invoke-AttrCudaLogman",
       "runs System32\\logman.exe (path from GetFolderPath('System')) with the caller's query/stop arguments for an ETS session; output is read in memory",
       ("R4", "Diagnostics.Process::Start", 1), ("R4", "Diagnostics.ProcessStartInfo::new", 1))
_allow("Test-AttrCudaVisualCaptureSupport",
       "runs the staged app executable with its help flag to probe a capability and reads the output in memory; creates nothing",
       ("R1", "New-Object System.Diagnostics.ProcessStartInfo", 1), ("R4", ".GetType()", 1), ("R4", "System.Diagnostics.Process::Start", 1))

# ---- shape-only: reflection-free type-name reads, in-memory objects, in-body script blocks, a guarded dot-source ----
for _name, _count in (("ConvertFrom-GuiSmokeDisplayLog", 3), ("Find-AttrCudaFailedSmokeDisplayLog", 1), ("Get-AttrCudaQuiescenceSample", 1)):
    _allow(_name, _TYPE_NAME, ("R4", ".GetType()", _count))
_allow("ConvertFrom-GuiSmokeDisplayLog", _IN_MEMORY, ("R1", "New-Object System.Collections.Generic.List[object]", 1))
_allow("Find-AttrCudaFailedSmokeDisplayLog", _IN_MEMORY, ("R1", "New-Object System.Collections.Generic.List[string]", 1))
_allow("Get-AttrCudaEligibilityVerdict", _LOCAL_BLOCK, ("R3", "& $read", 8))
# EXPORT-KILL-DESCENDANT-CONFIRM-1 r2: $unknown is the body's own `{ param([string]$Why) [pscustomobject]@{ ... } }` (defined on its first line, a pure object builder).
# r6b: 5 calls; r5b (e75704ae) added the fifth, the clock-stepped-back return (a row created ahead of the clock).
# A1-CLOCK-FREE-ANCESTRY-1 r1: 7 calls (two more returns: baseline-unknown, root-in-baseline). $inBase is the body's own pure comparison block, defined near the top of the body:
# `{ param($BasePid, $BaseTicks) ... $baseTable.ContainsKey(...) -and ([int64]$baseTable[...] -eq [int64]$BaseTicks) }` (an identity test against the listing taken before the root started).
# sol r2 on b428e461 (A1): the two walks no longer call $inBase (a child of a member is always a member), so each body holds 2 calls (late classification, direct-parent check).
# R2-RESIDUE-2 r1 (sol B2): -BudgetMs bounds the decode. 16 $unknown calls = the 7 above + 9 'deadline-exceeded' returns (before the CIM dispatch, after its rows, in each of the row loops, and at the end).
# $overBudget and $budgetElapsed are the body's own pure blocks (defined beside $unknown): $budgetElapsed reads one Stopwatch (or the -Clock test seam) and $overBudget is
# `{ [bool]($BudgetMs -gt 0 -and (& $budgetElapsed) -gt $BudgetMs) }`; 8 $overBudget calls (one per row-loop / result check) and 2 $budgetElapsed calls (that block, and the pre-dispatch guard of the CIM query).
# R2-RESIDUE-3 r2 (adversary A2 on 3853fb75): the -BaselineOnly branch carries the bound too, so $budgetElapsed and $overBudget are defined BEFORE it (still pure blocks) and the branch reads them once
# each: 3 $budgetElapsed calls (the $overBudget block, the baseline dispatch guard, the tree dispatch guard) and 9 $overBudget calls (the 8 above and the baseline's post-query check).
# r5 (sol r4 B3 sibling): 17 $unknown calls = the 16 above plus the typed unknown for a row with no readable pid (unreadable evidence the decode cannot classify).
_allow("Get-AttrCudaProcessTreeSnapshot", _LOCAL_BLOCK, ("R3", "& $unknown", 17), ("R3", "& $inBase", 2), ("R3", "& $overBudget", 11), ("R3", "& $budgetElapsed", 3))
# R2-RESIDUE-3 r2 fix iteration 2 (adversary A2 on 342a1ac7): 11 $overBudget calls = the 9 above plus the baseline decode's per-row check and its check before the table is returned.
_allow("Get-AttrCudaProcessTreeSnapshot",
       "test-only seam: runs the caller's -Clock block (a stand-in for the elapsed-milliseconds read of the decode budget) only when a test passed one; production passes none and reads a Stopwatch",
       ("R3", "& $Clock", 1))
_allow("Wait-AttrCudaProcessTreeGone",
       "test-only seam: runs the caller's -Scan block (a stand-in for the Win32_Process scan) only when a test passed one; production passes none and reads Get-CimInstance, a read-only query",
       ("R3", "& $Scan", 1))
_allow("Wait-AttrCudaProcessTreeGone", _LOCAL_BLOCK, ("R3", "& $inBase", 2))
# R2-RESIDUE-3 r2 (sol r8 A3): -Clock is the caller's own clock (a block reading the elapsed ms of the bound -WaitMs is measured on). $elapsedMs is the body's pure block, defined on its second
# statement: `{ if ($null -ne $Clock) { [double](& $Clock) } else { $ownStopwatch.Elapsed.TotalMilliseconds } }`. 5 calls: the loop test, the scan grant (twice: the floor re-check and the whole seconds
# left), the post-scan check and the sleep. It reads a clock and runs nothing else. r5 (sol r4 B2): the block now also refuses a read that is not one finite number and takes the larger
# of that read and the body's own stopwatch; still one `& $Clock` inside it and still 5 calls of it, so the counts are unchanged.
_allow("Wait-AttrCudaProcessTreeGone",
       "runs the caller's -Clock block (the elapsed milliseconds of the caller's own clock, the one the bound -WaitMs is measured on) and the body's pure $elapsedMs reader of it; a clock read only",
       ("R3", "& $Clock", 1), ("R3", "& $elapsedMs", 5))
_allow("Get-AttrCudaPresentMonDisplayReport", _LOCAL_BLOCK, ("R3", "& $buildWindow", 2), ("R3", "& $unavailable", 7))
_allow("Get-AttrCudaSelfHealMetrics", _LOCAL_BLOCK,
       ("R3", "& $count", 4), ("R3", "& $field", 2), ("R3", "& $fps", 2), ("R3", "& $iniFlag", 2), ("R3", "& $readJson", 3),
       ("R3", "& $readText", 3), ("R3", "& $sessionLine", 4), ("R3", "& $setRead", 4), ("R3", "& $telemetry", 2),
       # HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r14: $wc is the body-scoped word counter defined two lines above its two calls
       ("R3", "& $wc", 2))
_allow("Get-AttrCudaSelfHealMetrics",
       "numeric TryParse on a caller-chosen numeric type variable ([long] / [double]) with InvariantCulture; parse only",
       ("R4", "$Type::TryParse($raw, [Globalization.NumberStyles]::AllowDecimalPoint, [Globalization.CultureInfo]::InvariantCulture, [ref]$parsed)", 1))
_allow("Get-AttrCudaGuiSmokeDisplaySelection",
       "fallback dot-source of the sibling gui-smoke-display-identity.ps1, taken only when ConvertFrom-GuiSmokeDisplayLog is NOT defined; the emitted job embeds that function, so the branch is dead there",
       ("R3", ". (dot-source)", 1))

# ---- property sets whose receiver the scan could not prove is a fresh local object (ATTR3-SCAN-COVERAGE-LIMITS-1 L1) ----
_allow("Get-AttrCudaPresentMonWindowResult",
       "mutates a shallow PSObject.Copy() of the caller's parsed result and its nested process record; in-memory data only, nothing is written back to a file",
       ("R5", "$clone.process", 1), ("R5", "$clone.process.endedAtUtc", 1))
_allow("Get-AttrCudaWindowsDisplayInventory",
       "sets the size field of an AttrCudaDisplayDevice / AttrCudaDevMode struct this body built with New-Object, which EnumDisplay* then fills through [ref]; in-memory only",
       ("R5", "$adapter.cb", 1), ("R5", "$monitor.cb", 1), ("R5", "$mode.dmSize", 1))
_allow("Remove-AttrCudaFileByProof",
       "sets fields of the FileDispositionInfo / FileBasicInfo structs this body built with ::new() and hands to SetFileInformationByHandle through [ref]; the call is the finding",
       ("R5", "$disposition.DeleteFile", 1), ("R5", "$basic.FileAttributes", 1))
_allow("Invoke-AttrCudaBoundedProbe",
       "attaches the throwaway runspace to the [powershell]::Create() shell this body made; the runspace and its commands stay findings on their own",
       ("R5", "$probeShell.Runspace", 1))
_allow("Start-AttrCudaDisplayWakeKeepAlive",
       "writes counters and messages into the synchronized in-memory $NudgeState table the body builds and shares with its keep-alive runspace, and attaches the runspace to its shell",
       ("R5", "$NudgeState.count", 3), ("R5", "$NudgeState.failureCount", 4), ("R5", "$NudgeState.lastDesktopName", 1),
       ("R5", "$NudgeState.lastError", 4), ("R5", "$NudgeState.lastFailureUtc", 4), ("R5", "$NudgeState.sessionLockReason", 2),
       ("R5", "$NudgeState.successCount", 1), ("R5", "$shell.Runspace", 1))

requires_pwsh = unittest.skipIf(PWSH is None, "pwsh is not on PATH")


def _long_path(path: Path) -> Path:
    # tempfile can hand back an 8.3 short name (OBABAL~1); canonicalize so scan output paths compare.
    return Path(os.path.realpath(path))


def run_scan(*, generators=(), templates=(), modules=(), splice_sources=(), cost_counters=False) -> dict:
    proc = run_bounded(scan_command(generators=generators, templates=templates, modules=modules, splice_sources=splice_sources,
                                    cost_counters=cost_counters), SCAN_TIMEOUT_SECONDS)
    if proc.returncode != 0:
        raise AssertionError(f"scan exited {proc.returncode}\nstdout={proc.stdout}\nstderr={proc.stderr}")
    return json.loads(proc.stdout)


def scan_command(*, generators=(), templates=(), modules=(), splice_sources=(), cost_counters=False) -> list[str]:
    command = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(SCANNER)]
    if cost_counters:
        # r5 (pass 6 A2, A3, A6): the scanner's operation counts (costCounters in its verdict), for the scaling-ratio pins.
        command += ["-CostCounters"]
    if generators:
        command += ["-GeneratorPath", ";".join(str(g) for g in generators)]
    if templates:
        command += ["-TemplateFile", ";".join(str(t) for t in templates)]
    if modules:
        command += ["-ModulePath", ";".join(str(m) for m in modules)]
    if splice_sources:
        command += ["-SpliceSource", ";".join(str(s) for s in splice_sources)]
    return command


def run_bounded(command: list[str], timeout: float) -> "subprocess.CompletedProcess[str]":
    """subprocess.run with a bound: a hung pwsh fails this test instead of stalling the shard."""
    try:
        return subprocess.run(command, capture_output=True, text=True, timeout=timeout, creationflags=_NO_WINDOW)
    except subprocess.TimeoutExpired as exc:
        raise AssertionError(f"{Path(command[0]).name} did not finish within {timeout:g}s: {' '.join(command[1:4])} ...") from exc


# The real scan parses ~100 helper bodies and five templates (tens of seconds on a loaded host);
# the bound only has to be finite and well above that.
SCAN_TIMEOUT_SECONDS = 600
PROBE_TIMEOUT_SECONDS = 300
# EXPORT-VENUE-LEG-1 r15: DualVenueRunner.psm1 scanned alone (see test_the_dual_venue_runner_scans_inside_its_runtime_pin).
DUAL_VENUE_RUNNER_SCAN_PIN_SECONDS = 120


# A call to the extractor, however it is spelled: PowerShell command names are case-insensitive and
# a module-qualified name (Module\Get-AttrCudaEmbeddedFunctionSource) resolves to the same command.
# The argument shape is irrelevant (named, positional, splatted). A comment-only line is not a call.
EXTRACTOR_NAME = re.compile(r"(?i)(?<![\w-])Get-AttrCudaEmbeddedFunctionSource(?![\w-])")


def files_that_call_the_extractor(tools_root: Path, excluded=()) -> set[Path]:
    found = set()
    for path in tools_root.rglob("*"):
        if path.suffix.lower() not in (".ps1", ".psm1") or path in excluded:
            continue
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            if not line.lstrip().startswith("#") and EXTRACTOR_NAME.search(line):
                found.add(path)
                break
    return found


@functools.lru_cache(maxsize=1)
def real_scan_result() -> dict:
    return run_scan(generators=TEMPLATE_GENERATORS, splice_sources=SPLICE_SOURCES)


def finding_key(finding: dict) -> tuple[str, str, str]:
    return (finding["function"], finding["rule"], finding["token"])


def in_scope(findings: list[dict]) -> list[dict]:
    """Drop the findings that are inert by construction (INERT_*, LOCAL_PROPERTY_SET); never a 'splice' one."""
    kept = []
    for f in findings:
        if f["rule"] == "R4" and (f["token"] in INERT_STATIC or f["token"] in INERT_INSTANCE):
            continue
        if f["rule"] == "R1" and f["token"] in INERT_COMMANDS:
            continue
        if local_property_set_is_inert(f):
            continue
        kept.append(f)
    return kept


def apply_allowlist(findings: list[dict]) -> tuple[list[dict], list[str], list[str]]:
    """Return (findings with no allowlist row, count mismatches, allowlist rows no finding matched)."""
    counts: dict[tuple[str, str, str], int] = {}
    for f in findings:
        counts[finding_key(f)] = counts.get(finding_key(f), 0) + 1
    unlisted = [f for f in findings if finding_key(f) not in ALLOWLIST]
    mismatched = [f"{key}: row expects {ALLOWLIST[key][0]}, body holds {n}" for key, n in sorted(counts.items())
                  if key in ALLOWLIST and ALLOWLIST[key][0] != n]
    stale = [str(k) for k in sorted(ALLOWLIST) if k not in counts]
    return unlisted, mismatched, stale


def describe(findings: list[dict]) -> str:
    return json.dumps(
        [{k: f[k] for k in ("function", "rule", "token", "line", "module", "text", "reason")} for f in findings],
        indent=2,
    )


class SplicedBodyScanHeaderTests(unittest.TestCase):
    """The scan's header declares its grammar and its non-promises (guard contract)."""

    def test_the_header_names_the_ast_grammar_and_lists_the_runtime_limits(self) -> None:
        text = SCANNER.read_text(encoding="ascii")
        header = text.split("[CmdletBinding()]", 1)[0]
        flat = re.sub(r"\s*\n#\s*", " ", header)
        self.assertIn("GRAMMAR", header)
        self.assertIn("System.Management.Automation.Language.Parser", header)
        self.assertRegex(flat, r"ParseInput\s*/\s*ParseFile")
        self.assertIn("Get-AttrCudaEmbeddedFunctionSource", header)
        self.assertRegex(flat, r"EXPLICIT LIMITS\s*/\s*NON-PROMISES")
        limits = flat[flat.index("EXPLICIT LIMITS"):]
        for needle in ("No runtime evaluation", "Invoke-Expression", "dot-sources or imports at runtime",
                       "reference-frame-runner-job.ps1", "Attr3Footage", "child executables",
                       "trusted as reviewed"):
            self.assertIn(needle, limits, f"the scan header's EXPLICIT LIMITS block lost: {needle}")
        # ATTR3-SCAN-COVERAGE-LIMITS-1: the header states the module binding and the property-set origin exactly.
        for needle in ("MODULE BINDING", "the module the extractor will read for THAT call", "fail closed",
                       "PROPERTY SETS IN BODIES", "'constructed:<Type>'", "this script still decides nothing",
                       # r9: the class rule, and the rules a spliced body is held to (R8 included).
                       "UNPROVEN BINDING", "unproven-binding", "$PSDefaultParameterValues", "R1 R2 R3 R4 R5 R6 R8"):
            self.assertIn(needle, flat, f"the scan header no longer states: {needle}")
        self.assertNotIn("security boundary", flat.replace("NOT a security boundary", "").replace("not a security boundary", ""),
                         "the scan is a regression tripwire; its header must not claim it is a security boundary")
        # The parser calls the header names are the ones the scan really makes.
        self.assertGreaterEqual(text.count("[System.Management.Automation.Language.Parser]::ParseInput("), 1)
        self.assertGreaterEqual(text.count("[System.Management.Automation.Language.Parser]::ParseFile("), 1)

    def test_r15c_every_class_that_runs_pwsh_or_cmd_is_guarded(self) -> None:
        """r15 (sol r15 pass 2 A1, blocker): a TestCase class whose body runs cmd.exe or a junction must skip off Windows, and one that runs a
        scan or a pwsh probe must skip without pwsh; SplicedBodyScanR12SoundnessTests had neither, so an ubuntu shard raised FileNotFoundError.
        Read from this file's own syntax tree (no subprocess), so it runs on every platform."""
        source = Path(__file__).read_text(encoding="utf-8")
        tree = ast.parse(source)
        # The needles are built, so this test's own text does not match them.
        cmd_call = re.compile(r'\[\s*"' + "cmd" + r'\.exe"')
        pwsh_call = re.compile(r"\b(?:run_" + "scan|run_" + r"probe)\(|\[\s*" + "PW" + "SH\\b")
        missing = []
        for node in tree.body:
            if not isinstance(node, ast.ClassDef):
                continue
            body = ast.get_source_segment(source, node) or ""
            decorators = " ".join(ast.get_source_segment(source, d) or "" for d in node.decorator_list)
            if cmd_call.search(body) and 'os.name == "nt"' not in decorators:
                missing.append(f"{node.name}: runs cmd but has no Windows guard")
            if pwsh_call.search(body) and "requires_pwsh" not in decorators:
                missing.append(f"{node.name}: runs pwsh but has no pwsh guard")
        self.assertEqual(missing, [])


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanOnRealSourcesTests(unittest.TestCase):
    """The real generators and the real modules."""

    @property
    def result(self) -> dict:
        return real_scan_result()

    def test_every_file_that_splices_helpers_is_a_listed_splice_source(self) -> None:
        found = files_that_call_the_extractor(ROOT / "tools", SPLICE_DEFINITION_FILES)
        self.assertEqual(
            sorted(found), sorted(SPLICE_SOURCES + DYNAMIC_SPLICE_SOURCES),
            "a generator splices helper text into a job but is not a listed splice source (or the reverse)",
        )

    def test_the_dual_venue_runner_scans_inside_its_runtime_pin(self) -> None:
        """EXPORT-VENUE-LEG-1 r15: the scan's cost on one source must stay linear in the source. Hosted heavy shard 7/12 died at 50 min because
        the whole real scan (SCAN_TIMEOUT_SECONDS = 600) timed out three times: each of a source's few members with a computed name (``$x.$name``)
        followed every variable assignment chain with a full-tree walk per variable (Get-AssignmentsTo), about 30 s per member on
        DualVenueRunner.psm1 (about 280 s for that one file before the per-tree assignment index), the real splice source with the most commands
        and members. It is scanned alone and must finish inside DUAL_VENUE_RUNNER_SCAN_PIN_SECONDS, a bound a linear scan clears many times over
        on a slow runner and the quadratic one did not."""
        source = ROOT / "tools" / "profiling" / "dual-venue" / "DualVenueRunner.psm1"
        self.assertIn(source, SPLICE_SOURCES, "the pinned source is no longer a listed splice source")
        started = time.monotonic()
        result = run_scan(splice_sources=(source,))
        elapsed = time.monotonic() - started
        self.assertGreater(len(result["spliced"]), 0, "the single-source scan enumerated no spliced bodies")
        self.assertLess(elapsed, DUAL_VENUE_RUNNER_SCAN_PIN_SECONDS,
                        f"scanning {source.name} alone took {elapsed:.0f}s; the pin is {DUAL_VENUE_RUNNER_SCAN_PIN_SECONDS:g}s")

    def test_a_dynamic_splice_source_embeds_only_bodies_the_scan_already_enumerates(self) -> None:
        """r6: the scan cannot enumerate a computed -Name list, so each generator in DYNAMIC_SPLICE_SOURCES is held to a weaker, checkable claim: every
        function it embeds (the names its own -DescribeTemplate reports) is a body the scan enumerated from a literal splice source, where it was cleared."""
        scanned = {s["name"] for s in self.result["spliced"]}
        for source in DYNAMIC_SPLICE_SOURCES:
            with self.subTest(source=source.name):
                proc = run_bounded([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command",
                                    f"& '{source}' -DescribeTemplate | ConvertTo-Json -Depth 4 -Compress"], PROBE_TIMEOUT_SECONDS)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                embedded = set(json.loads(proc.stdout)["embedded"])
                self.assertGreater(len(embedded), 10, "suspiciously few embedded functions reported")
                # The one reviewed exception: an embedded body's comment names the extractor (AttrCudaArtifacts.psm1:1634, :2007, :5492, :8192), so the
                # generator's name-pattern closure carries its definition too. It is a definition the job never calls, and it is read-only (one
                # [IO.File]::ReadAllText of a module path plus a regex; AttrCudaArtifacts.psm1:54-87), so it is exempt BY NAME and nothing else is.
                unscanned = sorted(embedded - scanned - {"Get-AttrCudaEmbeddedFunctionSource"})
                self.assertEqual(unscanned, [], "a helper this generator embeds is not a body the scan enumerated from a literal splice source")

    def test_the_scan_enumerates_a_nonempty_set_and_resolves_every_name(self) -> None:
        spliced = self.result["spliced"]
        self.assertGreater(len(spliced), 40, "suspiciously few spliced functions enumerated")
        unresolved = [v for v in self.result["splicedViolations"] if v["rule"] == "splice"]
        self.assertEqual(unresolved, [], describe(unresolved))
        # r9: no real call, body or module binds by a route the scan cannot prove.
        unproven = [v for v in self.result["splicedViolations"] if "unproven-binding" in (v["rule"], v["token"])]
        self.assertEqual(unproven, [], describe(unproven))
        names = {s["name"] for s in spliced}
        # Anchors from each generator family: an enumeration that lost a family would drop these.
        for anchor in ("Publish-AttrCudaText", "Remove-AttrCudaTree", "Get-AttrCudaSessionLocked",
                       "Publish-AttrCudaVisualCaptures", "Get-AttrCudaSelfHealMetrics", "New-AttrCudaOwnedRoot",
                       "ConvertFrom-GuiSmokeDisplayLog", "Test-AttrCudaFootagePart"):
            self.assertIn(anchor, names)

    def test_scanned_bodies_are_the_bytes_the_real_extractor_returns(self) -> None:
        by_module: dict[str, list[dict]] = {}
        for entry in self.result["spliced"]:
            by_module.setdefault(entry["module"], []).append(entry)
        probe_dir = _long_path(Path(tempfile.mkdtemp(prefix="attr3-splice-parity-")))
        self.addCleanup(shutil.rmtree, probe_dir, True)
        for module, entries in by_module.items():
            script = probe_dir / "parity.ps1"
            lines = [
                "$ErrorActionPreference = 'Stop'",
                f"Import-Module '{BACHELOR / 'AttrCudaArtifacts.psm1'}' -Force",
                "foreach ($n in @(" + ",".join("'" + e["name"] + "'" for e in entries) + ")) {",
                f"  $t = Get-AttrCudaEmbeddedFunctionSource -ModulePath '{ROOT / module}' -Name $n",
                "  $b = [Text.Encoding]::UTF8.GetBytes($t)",
                "  $h = [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($b)).Replace('-', '').ToLowerInvariant()",
                "  Write-Output ($n + ' ' + $h)",
                "}",
            ]
            script.write_text("\n".join(lines) + "\n", encoding="utf-8")
            proc = run_bounded([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script)], PROBE_TIMEOUT_SECONDS)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            real = dict(line.split(" ", 1) for line in proc.stdout.split("\n") if line.strip())
            for entry in entries:
                self.assertEqual(real.get(entry["name"]), entry["bodySha256"],
                                 f"{module}::{entry['name']}: the scan read different text than the extractor returns")

    def test_every_spliced_body_is_clean_or_explicitly_allowlisted(self) -> None:
        findings = in_scope([v for v in self.result["splicedViolations"] if v["rule"] != "splice"])
        unlisted, mismatched, _ = apply_allowlist(findings)
        self.assertEqual(unlisted, [], "spliced helper bodies hold shapes the scan rejects and no reviewed "
                                       "allowlist row covers:\n" + describe(unlisted))
        self.assertEqual(mismatched, [], "a body holds a different number of a listed shape than its row pins; "
                                         "re-read the body and update the row")

    def test_no_allowlist_row_is_stale_or_unexplained(self) -> None:
        findings = in_scope([v for v in self.result["splicedViolations"] if v["rule"] != "splice"])
        _, _, stale = apply_allowlist(findings)
        self.assertEqual(stale, [], "allowlist rows that no current finding matches: delete them")
        for key, (count, reason) in ALLOWLIST.items():
            self.assertGreaterEqual(count, 1, f"{key}: count")
            self.assertTrue(reason.strip() and len(reason) <= 220 and "\n" not in reason, f"{key}: one-line reason required")
        for token in INERT_STATIC | INERT_INSTANCE:
            self.assertNotRegex(
                token,
                r"^IO\.File::(Write|Append|Move|Copy|Delete|Create|Open$|Replace)|^IO\.Directory::|FileStream::|Process::Start|"
                r"^\.(Write|CopyTo|Delete|Add(Script|Command)|BeginInvoke)\(\)$|InvokeMember|SetFileInformation",
                "an effectful member is on the inert list",
            )

    def test_a_raw_pub_write_added_to_a_real_spliced_helper_is_caught(self) -> None:
        # The gap itself, on the real module: a clean, genuinely spliced helper gains a raw write into $Pub.
        victim = "Get-AttrCudaLastEligibilityLine"
        module = BACHELOR / "AttrCudaArtifacts.psm1"
        text = module.read_text(encoding="utf-8")
        # The extractor's own pattern: the function ends at the first column-0 closing brace.
        body = re.search(r"(?ms)^function\s+" + re.escape(victim) + r"\s*\{.*?^\}", text)
        self.assertIsNotNone(body, f"{victim} moved; pick another clean spliced helper")
        tmp = _long_path(Path(tempfile.mkdtemp(prefix="attr3-splice-real-")))
        self.addCleanup(shutil.rmtree, tmp, True)
        mutated = tmp / "AttrCudaArtifacts.psm1"
        at = body.end() - 1  # just before the closing brace
        mutated.write_text(
            text[:at] + "    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null\n" + text[at:],
            encoding="utf-8",
        )
        modules = (mutated, BACHELOR / "AttrCudaOwnerFootage.psm1", ROOT / "tools" / "profiling" / "gui-smoke-display-identity.ps1")
        main_job = BACHELOR / "playback-attr-3-cuda-job.ps1"
        # The template-only scan of the real job over the mutated module: blind to it.
        self.assertEqual(run_scan(generators=[main_job], modules=modules)["violations"], [])
        found = in_scope([v for v in run_scan(generators=[main_job], modules=modules, splice_sources=[main_job])["splicedViolations"]
                          if v["rule"] != "splice"])
        unlisted, _, _ = apply_allowlist(found)
        self.assertEqual([(f["function"], f["rule"], f["token"]) for f in unlisted], [(victim, "R2", "New-Item")], describe(unlisted))

    def test_is_nan_is_a_pure_predicate_but_a_write_beside_it_is_still_caught(self) -> None:
        # MERGE-MASTER r5 (CI-3): double::IsNaN joined INERT_STATIC; the conform-aware oracle that calls it five times gains a raw write
        # into $Pub, and that write -- only that -- is still an unlisted finding.
        victim = "Get-AttrCudaConformAwareSourceFramesVerdict"
        module = BACHELOR / "AttrCudaArtifacts.psm1"
        text = module.read_text(encoding="utf-8")
        body = re.search(r"(?ms)^function\s+" + re.escape(victim) + r"\s*\{.*?^\}", text)
        self.assertIsNotNone(body, f"{victim} moved")
        self.assertEqual(body.group(0).count("[double]::IsNaN("), 5, "the five IsNaN calls this test was written against")
        tmp = _long_path(Path(tempfile.mkdtemp(prefix="attr3-splice-isnan-")))
        self.addCleanup(shutil.rmtree, tmp, True)
        mutated = tmp / "AttrCudaArtifacts.psm1"
        at = body.end() - 1
        mutated.write_text(
            text[:at] + "    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null\n" + text[at:],
            encoding="utf-8",
        )
        modules = (mutated, BACHELOR / "AttrCudaOwnerFootage.psm1", ROOT / "tools" / "profiling" / "gui-smoke-display-identity.ps1")
        main_job = BACHELOR / "playback-attr-3-cuda-job.ps1"
        found = in_scope([v for v in run_scan(generators=[main_job], modules=modules, splice_sources=[main_job])["splicedViolations"]
                          if v["rule"] != "splice"])
        unlisted, _, _ = apply_allowlist(found)
        self.assertEqual([(f["function"], f["rule"], f["token"]) for f in unlisted], [(victim, "R2", "New-Item")], describe(unlisted))

    def test_the_template_verdict_is_unchanged_by_the_new_mode(self) -> None:
        self.assertEqual(self.result["violations"], [], json.dumps(self.result["violations"], indent=2))
        self.assertEqual(len(self.result["templates"]), len(TEMPLATE_GENERATORS))


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanFixtureTests(unittest.TestCase):
    """Synthetic generator + module pairs: the scan must catch what the template-only scan cannot."""

    TEMPLATE = (
        "$Work = Join-Path 'C:\\mlvtmp' $JobId\n"
        "__EMBEDDED_FUNCTIONS__\n"
        "[void](Publish-AttrCudaFixtureHelper -Name 'x')\n"
    )

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="attr3-splice-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = _long_path(Path(self._tmp.name))

    def build(self, helper_body: str, *, name: str = "Publish-AttrCudaFixtureHelper", name_list: str | None = None):
        module = self.tmp / "FixtureModule.psm1"
        module.write_text(f"function {name} {{\n{helper_body}\n}}\n", encoding="utf-8")
        generator = self.tmp / "fixture-gen.ps1"
        names = name_list if name_list is not None else f"'{name}'"
        generator.write_text(
            f"$embedded = Get-AttrCudaEmbeddedFunctionSource -Name @({names})\n"
            "$template = @'\n" + self.TEMPLATE + "'@\n",
            encoding="utf-8",
        )
        return generator, module

    def template_only_scan(self, generator: Path, module: Path) -> dict:
        # Exactly the invocation test_every_emitted_template_parses_and_trips_no_rule makes.
        return run_scan(generators=[generator], modules=[module])

    def spliced_scan(self, generator: Path, module: Path) -> dict:
        return run_scan(generators=[generator], modules=[module], splice_sources=[generator])

    def test_raw_new_item_force_into_pub_in_a_spliced_helper_passes_the_old_scan_and_trips_the_new(self) -> None:
        generator, module = self.build(
            "    param([string]$Name)\n"
            "    New-Item -ItemType Directory -Path (Join-Path $Pub $Name) -Force | Out-Null"
        )
        old = self.template_only_scan(generator, module)
        self.assertEqual(old["violations"], [], "the template-only scan is expected to MISS this (that is the gap)")
        new = self.spliced_scan(generator, module)
        self.assertEqual(new["violations"], [], "the template verdict must not change")
        self.assertEqual([(f["function"], f["rule"]) for f in new["splicedViolations"]],
                         [("Publish-AttrCudaFixtureHelper", "R2")], describe(new["splicedViolations"]))
        self.assertEqual(new["splicedViolations"][0]["token"], "New-Item")
        self.assertEqual(new["spliced"][0]["name"], "Publish-AttrCudaFixtureHelper")

    def test_a_raw_set_content_into_pub_is_flagged_r1(self) -> None:
        generator, module = self.build("    Set-Content -LiteralPath (Join-Path $Pub 'x') -Value 1")
        found = self.spliced_scan(generator, module)["splicedViolations"]
        self.assertEqual([(f["rule"], f["token"]) for f in found], [("R1", "Set-Content")], describe(found))

    def test_a_dotnet_static_write_into_pub_is_flagged_r4(self) -> None:
        generator, module = self.build("    [IO.File]::WriteAllText((Join-Path $Pub 'x'), 'y')")
        found = self.spliced_scan(generator, module)["splicedViolations"]
        self.assertEqual([(f["rule"], f["token"]) for f in found], [("R4", "IO.File::WriteAllText")], describe(found))

    def test_int_min_and_max_value_scan_clean_but_the_allowlist_does_not_widen_to_the_whole_type(self) -> None:
        # The range-checked Int32 cast in Get-AttrCudaSelfHealMetrics (#659) reads both constants.
        generator, module = self.build(
            "    param([long]$code)\n"
            "    $code -ge [int]::MinValue -and $code -le [int]::MaxValue"
        )
        clean = self.spliced_scan(generator, module)["splicedViolations"]
        self.assertEqual(clean, [], describe(clean))
        # Another static member of the same type is still judged on its own name.
        generator, module = self.build("    [int]::Parse('1')")
        found = self.spliced_scan(generator, module)["splicedViolations"]
        self.assertEqual([(f["rule"], f["token"]) for f in found], [("R4", "int::Parse")], describe(found))

    def test_a_redirection_into_pub_is_flagged_r6(self) -> None:
        generator, module = self.build("    Get-Date > (Join-Path $Pub 'x')")
        found = self.spliced_scan(generator, module)["splicedViolations"]
        self.assertEqual([f["rule"] for f in found], ["R6"], describe(found))

    def test_a_clean_helper_is_not_flagged(self) -> None:
        generator, module = self.build(
            "    param([string]$Name)\n"
            "    $leaf = Join-Path $Work 'a'\n"
            "    New-Item -ItemType Directory -Path (Join-Path $leaf 'b') -Force | Out-Null\n"
            "    Test-Path -LiteralPath $leaf"
        )
        result = self.spliced_scan(generator, module)
        self.assertEqual(result["splicedViolations"], [])
        self.assertEqual([s["name"] for s in result["spliced"]], ["Publish-AttrCudaFixtureHelper"])

    def test_a_spliced_name_that_resolves_to_no_module_is_a_finding_not_a_silent_skip(self) -> None:
        generator, module = self.build("    Get-Date", name_list="'Publish-AttrCudaFixtureHelper', 'Publish-AttrCudaNoSuchHelper'")
        found = self.spliced_scan(generator, module)["splicedViolations"]
        self.assertEqual([(f["rule"], f["function"]) for f in found], [("splice", "Publish-AttrCudaNoSuchHelper")], describe(found))

    def test_a_nonliteral_name_list_is_a_finding_not_a_silent_skip(self) -> None:
        generator, module = self.build("    Get-Date", name_list="$dynamicNames")
        found = self.spliced_scan(generator, module)["splicedViolations"]
        self.assertEqual([f["rule"] for f in found], ["splice"], describe(found))

    def test_without_the_new_parameter_the_output_carries_no_splice_findings(self) -> None:
        generator, module = self.build("    New-Item -ItemType Directory -Path (Join-Path $Pub 'x') -Force | Out-Null")
        result = self.template_only_scan(generator, module)
        self.assertEqual(result["spliced"], [])
        self.assertEqual(result["splicedViolations"], [])

    SNEAKY = "    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null"

    def build_beside_an_ordinary_call(self, variant_call: str):
        """An ordinary extractor call plus one more spelling of it; only the second names the sneaky helper."""
        module = self.tmp / "FixtureModule.psm1"
        module.write_text(
            "function Publish-AttrCudaFixtureOrdinary {\n    Get-Date\n}\n\n"
            f"function Publish-AttrCudaFixtureHelper {{\n{self.SNEAKY}\n}}\n",
            encoding="utf-8",
        )
        generator = self.tmp / "fixture-gen.ps1"
        generator.write_text(
            "$embedded = Get-AttrCudaEmbeddedFunctionSource -Name @('Publish-AttrCudaFixtureOrdinary')\n"
            f"$embedded = $embedded + (\"`r`n\" + ({variant_call}))\n"
            "$template = @'\n" + self.TEMPLATE + "'@\n",
            encoding="utf-8",
        )
        return generator, module

    def assert_the_variant_call_is_scanned(self, variant_call: str) -> None:
        generator, module = self.build_beside_an_ordinary_call(variant_call)
        result = self.spliced_scan(generator, module)
        self.assertEqual([(f["function"], f["rule"], f["token"]) for f in result["splicedViolations"]],
                         [("Publish-AttrCudaFixtureHelper", "R2", "New-Item")], describe(result["splicedViolations"]))
        self.assertEqual(sorted(s["name"] for s in result["spliced"]),
                         ["Publish-AttrCudaFixtureHelper", "Publish-AttrCudaFixtureOrdinary"])

    def test_a_lowercase_extractor_call_is_scanned_like_the_exact_case_one(self) -> None:
        self.assert_the_variant_call_is_scanned("get-attrcudaembeddedfunctionsource -Name @('Publish-AttrCudaFixtureHelper')")

    def test_a_module_qualified_extractor_call_is_scanned_like_the_bare_one(self) -> None:
        self.assert_the_variant_call_is_scanned("FixtureModule\\Get-AttrCudaEmbeddedFunctionSource -Name @('Publish-AttrCudaFixtureHelper')")

    def test_a_lowercase_module_qualified_extractor_call_with_a_positional_list_is_scanned(self) -> None:
        self.assert_the_variant_call_is_scanned("attrcudaartifacts\\GET-ATTRCUDAEMBEDDEDFUNCTIONSOURCE @('Publish-AttrCudaFixtureHelper')")


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanCoverageLimitTests(unittest.TestCase):
    """ATTR3-SCAN-COVERAGE-LIMITS-1: the two limits Dot recorded on #655, pinned with concrete inputs.

    L1: a `$local.Property = ...` finding inside a spliced helper body was dropped by SHAPE alone, so a helper
    that sets a property on a foreign object (`$f = Get-Item $Pub; $f.Attributes = ...`) passed the policy.
    L2: a splice call site was resolved against EVERY -ModulePath module instead of the module its own
    extractor call reads, so a same-named helper in another module could be scanned in its place.
    This is a regression tripwire, not a security boundary (see the scan's header).

    Five scans cover every case (one generator holds many call sites, one helper name per case), so the class
    costs five pwsh starts, not one per test: the Windows shard budget has no slack for more.
    """

    RAW_WRITE = "    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null"
    CLEAN = "    Get-Date"
    TEMPLATE = "$Work = Join-Path 'C:\\mlvtmp' $JobId\n__EMBEDDED_FUNCTIONS__\n"

    L1_BODIES = [
        ("L1Foreign", "    param([string]$Target)\n    $item = Get-Item -LiteralPath $Target\n    $item.Attributes = 'Hidden'"),
        ("L1Param", "    param($Target)\n    $Target.IsReadOnly = $true"),
        ("L1Mixed", "    param([string]$Target)\n    $r = [ordered]@{}\n    $r = Get-Item -LiteralPath $Target\n    $r.Attributes = 'Hidden'"),
        # New-Object itself is judged on its own (R1, per type); a property set on a FileInfo writes the file's attributes.
        ("L1FileInfo", "    param([string]$Target)\n    $fi = New-Object System.IO.FileInfo $Target\n    $fi.IsReadOnly = $true"),
        ("L1Nested", "    $r = [ordered]@{ inner = $null }\n    $r.inner.Attributes = 'Hidden'"),
        ("L1Root", "    $Pub.Attributes = 'Hidden'"),
        ("L1Fresh", "    $r = [ordered]@{}\n    $r.a = 1\n    $o = [pscustomobject]@{ a = 1 }\n    $o.a = 2\n"
                    "    $psi = New-Object System.Diagnostics.ProcessStartInfo\n    $psi.FileName = 'x'"),
        ("L1IndexRoot", "    $Pub['k'] = 1"),
        ("L1IndexLocal", "    $h = @{}\n    $h['k'] = 1\n    $list = New-Object 'System.Collections.Generic.List[object]'"),
        # Adversary A1: a variable is also bound by foreach, -OutVariable, a multi-target assignment, [ref] and a parameter.
        ("L1Foreach", "    param([string]$Target)\n    $r = @{}\n    foreach ($r in (Get-Item -LiteralPath $Target)) { $r.Attributes = 'Hidden' }"),
        ("L1OutVariable", "    param([string]$Target)\n    $r = @{}\n    Get-Item -LiteralPath $Target -ov r | Out-Null\n    $r.Attributes = 'Hidden'"),
        ("L1MultiTarget", "    param([string]$Target)\n    $r = @{}\n    $x, $r = Get-Item -LiteralPath $Target\n    $r.Attributes = 'Hidden'"),
        ("L1Ref", "    $r = @{}\n    $null = [int]::TryParse('1', [ref]$r)\n    $r.Attributes = 'Hidden'"),
        ("L1ParamAlso", "    param($r)\n    $r = @{}\n    $r.Attributes = 'Hidden'"),
        # Adversary round 2. A1: automatic pipeline variables; A2: scope-qualified binders; A3: a type conversion is not a
        # literal; A4: an assignment must come first, in an enclosing block, outside any nested function.
        ("L1AutoUnderscore", "    param($Target)\n    $_ = @{}\n    Get-Item -LiteralPath $Target | ForEach-Object { $_.Attributes = 'Hidden' }"),
        ("L1AutoPSItem", "    param($Target)\n    $PSItem = @{}\n    Get-Item -LiteralPath $Target | ForEach-Object { $PSItem.Attributes = 'Hidden' }"),
        ("L1ScopedForeach", "    param($Target)\n    $r = @{}\n    foreach ($local:r in (Get-Item -LiteralPath $Target)) { $r.Attributes = 'Hidden' }"),
        ("L1ScopedPipeVar", "    param($Target)\n    $r = @{}\n    Get-Item -LiteralPath $Target -PipelineVariable local:r | ForEach-Object { $r.Attributes = 'Hidden' }"),
        ("L1CastRhs", "    $r = [System.Diagnostics.EventLog]@{ Log = 'Application' }\n    $r.MaximumKilobytes = 1024"),
        ("L1CastLhs", "    [System.Diagnostics.EventLog]$r = @{ Log = 'Application' }\n    $r.MaximumKilobytes = 1024"),
        ("L1NestedAssign", "    function G { $r = @{} }\n    $r.Attributes = 'Hidden'"),
        ("L1LateAssign", "    $r.Attributes = 'Hidden'\n    $r = @{}"),
        ("L1ConditionalAssign", "    param($Cond)\n    if ($Cond) { $r = @{} }\n    $r.Attributes = 'Hidden'"),
        ("L1SetterInNestedFunction", "    $r = @{}\n    function G { $r.Attributes = 'Hidden' }"),
        # Still fresh: the assignment comes first in an enclosing block, and the setter sits in a deeper block.
        ("L1FreshNested", "    $r = [ordered]@{}\n    if ($true) { $r.a = 1 }"),
        # Round 2 (third adversary pass, A2-A5): only an UNSCOPED assignment makes a receiver fresh; a trap or a deferred
        # script block runs when the caller says, not where it is written; a local function named like a command the
        # scan reasons about (New-Object) changes what that command does.
        ("L1ScopedAssign", "    $script:r = @{}\n    $r.Attributes = 2"),
        ("L1TrapSetter", "    throw 'boom'\n    $r = @{}\n    trap { $r.Attributes = 2; continue }"),
        ("L1DeferredBlock", "    $r = @{}\n    { $r.Attributes = 2 }"),
        ("L1ShadowNew", "    param([string]$Target)\n    function New-Object { param($TypeName) Get-Item -LiteralPath $Target }\n"
                        "    $r = New-Object System.Diagnostics.ProcessStartInfo\n    $r.Attributes = 2"),
        # Still fresh: a script block handed to a command runs in line.
        ("L1InlineBlock", "    $r = [ordered]@{}\n    1 | ForEach-Object { $r.a = $_ }"),
        # r4 (adversary r3 A3 = Dot B4): a typed parameter named WITH a scope qualifier binds the same variable, so the
        # hashtable assigned after it is converted to the parameter's type (an EventLog) and the setter writes the log.
        ("L1TypedLocal", "    param([System.Diagnostics.EventLog]$local:r)\n    $r = @{ Log = 'Application' }\n    $r.MaximumKilobytes = 1024"),
        ("L1TypedScript", "    param([System.Diagnostics.EventLog]$script:r)\n    $r = @{ Log = 'Application' }\n    $r.MaximumKilobytes = 1024"),
        ("L1TypedPrivate", "    param([System.Diagnostics.EventLog]$private:r)\n    $r = @{ Log = 'Application' }\n    $r.MaximumKilobytes = 1024"),
        ("L1TypedGlobal", "    param([System.Diagnostics.EventLog]$global:r)\n    $r = @{ Log = 'Application' }\n    $r.MaximumKilobytes = 1024"),
        # Control: a scoped parameter with ANOTHER name does not touch $r, which stays a fresh literal.
        ("L1TypedOther", "    param([System.Diagnostics.EventLog]$local:other)\n    $r = @{ Log = 'Application' }\n    $r.MaximumKilobytes = 1024"),
        # r5 (Dot B8 = r4 adversary A3): a data section binds its variable to a command result, so the setter below it reaches a
        # FileInfo, not the hashtable assigned first.
        # r5 adversary pass 2 (A2): a trap that continues lets the setter run although the throwing construction never assigned $r,
        # so the receiver is the caller's object, not the literal.
        ("L1TrapConstruct", "    trap { continue }\n    $r = @{ x = $(throw 'bad') }\n    $r.Attributes = 'Hidden'"),
        ("L1DataStatement","    $r = @{}\n    data r -SupportedCommand Get-Item { Get-Item -LiteralPath 'C:\\fixture\\target' }\n    $r.Attributes = 'Hidden'"),    ]

    # Adversary A8 (same class as A3): template shapes that name a parameter by alias or abbreviation.
    TEMPLATE_ALIASES = (
        "Start-Process -FilePath 'cmd.exe' -ArgumentList '/c echo x' -RSO 'C:\\outside\\stdout.txt'\n"
        "Start-Process -FilePath 'cmd.exe' -ArgumentList '/c echo x' -RSE 'C:\\outside\\stderr.txt'\n"
        "New-Item -ItemType Directory -Path $Work -N:'..\\escape' -Force\n"
        # Third adversary pass A7: a template function named like a command the proof evaluates changes the proof.
        "function Join-Path { param($Path, $ChildPath) 'C:\\outside' }\n"
    )

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="attr3-coverage-")
        cls.addClassCleanup(cls._tmp.cleanup)
        cls.tmp = _long_path(Path(cls._tmp.name))
        names = ", ".join(repr(n) for n, _ in cls.L1_BODIES)
        cls.l1 = cls._scan("l1", [("Body.psm1", cls.L1_BODIES)], ["Body.psm1"],
                           [f"Get-AttrCudaEmbeddedFunctionSource -Name @({names})"], template_extra=cls.TEMPLATE_ALIASES)
        outside = cls.tmp / "outside"
        outside.mkdir()
        (outside / "Clean.psm1").write_text(f"function Collide {{\n{cls.RAW_WRITE}\n}}\n", encoding="utf-8")
        l2_dir = cls.tmp / "l2"
        # No -ModulePath module defines the extractor here, so every module is a candidate for a call that names none.
        cls.l2 = cls._scan("l2", [
            ("Clean.psm1", [(n, cls.CLEAN) for n in ("LitClean", "LitDirty", "OffList", "Ambig", "AmbigDyn", "Spl", "Collide", "CollideSub", "IdxAmbig", "Nm", "RedirA", "RedirB")]),
            ("Dirty.psm1", [(n, cls.RAW_WRITE) for n in ("LitClean", "LitDirty", "Ambig", "AmbigDyn", "IdxAmbig", "NmNm", "RedirA", "RedirB")]),
            ("Only.psm1", [("OnlyHere", cls.CLEAN)]),
        ], ["Clean.psm1", "Dirty.psm1", "Only.psm1"], [
            "Get-AttrCudaEmbeddedFunctionSource -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1') -Name @('LitClean')",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('LitDirty') -ModulePath (Join-Path $PSScriptRoot 'Dirty.psm1')",
            "Get-AttrCudaEmbeddedFunctionSource -ModulePath (Join-Path $PSScriptRoot 'Off.psm1') -Name @('OffList')",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('OffOnly')",
            "Get-AttrCudaEmbeddedFunctionSource -ModulePath (Join-Path $PSScriptRoot 'Off.psm1') -Name @('OffOnly')",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('Ambig')",
            "Get-AttrCudaEmbeddedFunctionSource -ModulePath $somePath -Name @('AmbigDyn')",
            "Get-AttrCudaEmbeddedFunctionSource -ModulePath $somePath -Name @('OnlyHere')",
            "Get-AttrCudaEmbeddedFunctionSource @('Spl') (Join-Path $PSScriptRoot 'Dirty.psm1')",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('Spl') @extra",
            # A2: a same-named file OUTSIDE the scanned set must not be matched by its base name.
            f"Get-AttrCudaEmbeddedFunctionSource -Name @('Collide') -ModulePath '{outside / 'Clean.psm1'}'",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('CollideSub') -ModulePath (Join-Path $PSScriptRoot 'sub\\Clean.psm1')",
            # A4: an expression that evaluates to a module path is not a literal one.
            f"Get-AttrCudaEmbeddedFunctionSource -Name @('IdxAmbig') -ModulePath (@('{l2_dir / 'Dirty.psm1'}', '{l2_dir / 'Clean.psm1'}')[0])",
            # A7: a -Name that is an expression is not a literal name list.
            "Get-AttrCudaEmbeddedFunctionSource -Name ('Nm' + 'Nm')",
            # r7 (adversary r6 A5): a redirection discards the value, so the extractor gets no -ModulePath at all; the call binds to no module.
            "Get-AttrCudaEmbeddedFunctionSource -Name @('RedirA') -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1' > $null)",
            f"Get-AttrCudaEmbeddedFunctionSource -Name @('RedirB') -ModulePath ('{l2_dir / 'Clean.psm1'}' > $null)",
            # r7 (adversary r6 A4 advisory): a comma list inside a comma list binds the inner list as one joined string.
            "Get-AttrCudaEmbeddedFunctionSource -Name (('Nes','ted'),'Safe') -ModulePath 'C:\\fixture\\Bodies.psm1'",
        ], extra_files=[("sub/Clean.psm1", [("CollideSub", cls.RAW_WRITE)])])
        # The extractor's own module is on the list, so a call that names no -ModulePath reads exactly that module.
        cls.l2_default = cls._scan("l2-default", [
            ("Extractor.psm1", [("Get-AttrCudaEmbeddedFunctionSource", "    param($Name)"), ("DefHelper", cls.CLEAN), ("AbbrevM", cls.CLEAN), ("NameAbbrev", cls.CLEAN), ("CaseRoot", cls.CLEAN)]),
            ("Dirty.psm1", [("DefHelper", cls.RAW_WRITE), ("DirtyOnly", cls.RAW_WRITE), ("AbbrevM", cls.RAW_WRITE), ("EmptyOnly", cls.RAW_WRITE), ("CaseRoot", cls.RAW_WRITE)]),
        ], ["Extractor.psm1", "Dirty.psm1", "Notes.psm1"], [
            "Get-AttrCudaEmbeddedFunctionSource -Name @('DefHelper')",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('DirtyOnly')",
            # A3: PowerShell binds -M to -ModulePath and -N to -Name (unique prefixes).
            "Get-AttrCudaEmbeddedFunctionSource -Name @('AbbrevM') -M (Join-Path $PSScriptRoot 'Dirty.psm1')",
            "Get-AttrCudaEmbeddedFunctionSource -N @('NameAbbrev')",
            # A5: an empty, blank or null -ModulePath makes the extractor fall back to its own module.
            "Get-AttrCudaEmbeddedFunctionSource -Name @('EmptyOnly') -ModulePath ''",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('EmptyOnly') -ModulePath ' '",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('EmptyOnly') -ModulePath $null",
            # Round 2 A5: PowerShell variable and command names are case-insensitive.
            "Get-AttrCudaEmbeddedFunctionSource -Name @('EmptyOnly') -ModulePath $NULL",
            "Get-AttrCudaEmbeddedFunctionSource -Name @('CaseRoot') -ModulePath (join-path $psscriptroot 'Dirty.psm1')",
        ], raw_modules={"Notes.psm1": "<#\nfunction Get-AttrCudaEmbeddedFunctionSource {\n}\n#>\n"})
        # Third adversary pass A1 / A6: a positional path after a common-parameter ALIAS (-vb, -db) binds -ModulePath, and a
        # generator that defines its own Join-Path / Split-Path / alias changes what the scan's own evaluation means.
        cls.shadow = cls._scan("shadow", [
            ("Clean.psm1", [("PosVb", cls.CLEAN), ("PosDb", cls.CLEAN), ("ShadowF", cls.CLEAN)]),
            ("Dirty.psm1", [("ShadowF", cls.RAW_WRITE)]),
        ], ["Clean.psm1", "Dirty.psm1"], [
            "Get-AttrCudaEmbeddedFunctionSource -Name 'PosVb' -vb (Join-Path $PSScriptRoot 'Dirty.psm1')",
            "Get-AttrCudaEmbeddedFunctionSource -Name 'PosDb' -db (Join-Path $PSScriptRoot 'Dirty.psm1')",
            "Get-AttrCudaEmbeddedFunctionSource -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1') -Name 'ShadowF'",
        ], generator_preamble=("function Join-Path { param($Path, $ChildPath) 'C:\\fixture\\Dirty.psm1' }\n"
                               "function global:Split-Path { param($Path) 'C:\\fixture' }\n"
                               "Set-Alias -Name Get-Item -Value Get-Date\n"
                               "New-Alias New-Object Get-Date\n"))
        # r3 (Dot B1): the colon form `-Name:Join-Path` keeps the name in the parameter's own Argument, so a scan that read
        # only the command's string elements never saw it. One scan covers every spelling, computed name and provider route.
        cls.alias = cls._scan("alias", [
            ("Clean.psm1", [(n, cls.CLEAN) for n in ("DotF", "QualF", "DriveF", "RootF", "RenF")]),
            ("Dirty.psm1", [(n, cls.RAW_WRITE) for n in ("DotF", "QualF", "DriveF", "RootF", "RenF")]),
        ], ["Clean.psm1", "Dirty.psm1"], [
            "Get-AttrCudaEmbeddedFunctionSource -Name 'DotF' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')",
            # Third-pass adversary A2 / A3: a module-qualified extractor runs another module's extractor, and a drive-relative
            # or root-relative literal is "rooted" yet resolves against the working directory of whoever runs it.
            "Dirty\\Get-AttrCudaEmbeddedFunctionSource -Name 'QualF'",
            "Get-AttrCudaEmbeddedFunctionSource -Name 'DriveF' -ModulePath 'C:Clean.psm1'",
            "Get-AttrCudaEmbeddedFunctionSource -Name 'RootF' -ModulePath '\\Clean.psm1'",
            # r4 (A1): the rename in the preamble (`-NewName ('Join-Path')`) makes runtime read Dirty.psm1 here.
            "Get-AttrCudaEmbeddedFunctionSource -Name 'RenF' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')",
        ], generator_preamble=cls.ALIAS_PREAMBLE, template_extra=cls.ALIAS_TEMPLATE)

    # Every line is its own finding, found again by its exact text. Redirect is the Dot counterexample's replacement command.
    ALIAS_SHADOWS = (
        "Set-Alias -Name:Join-Path -Value:Redirect",
        "New-Alias -Name:Join-Path -Value:Redirect",
        "Set-Alias -N:Join-Path -Value:Redirect",
        "Set-Alias -Na:Split-Path -Value:Redirect",
        "Set-Alias -Name:'Join-Path' -Value Redirect",
        'Set-Alias -Name:"Split-Path" -Value:Redirect',
        "New-Alias -Name:New-Object -Value:Redirect",
        "Set-Alias -Name:global:Join-Path -Value:Redirect",
        "sal -Name:JOIN-PATH Redirect",
        "Microsoft.PowerShell.Utility\\New-Alias -Value:Redirect -Name:Split-Path",
    )
    # A name the scan cannot read as a string constant could be any command, so each of these is a finding of its own kind.
    ALIAS_COMPUTED = (
        "Set-Alias -Name:$aliasName -Value:Redirect",
        "Set-Alias -Name ($aliasPrefix + '-Path') Redirect",
        'New-Alias "$aliasPrefix-Path" Redirect',
        "Set-Alias -Value:Redirect $aliasName",
        "Set-Alias @aliasSplat",
        # Adversary A1: -vb / -db are switches, so the computed name after them is still the alias name.
        "Set-Alias -vb $aliasVb Redirect",
        "New-Alias -db $aliasDb Redirect",
    )
    # Other routes to a command called Join-Path / Split-Path / New-Object: the alias: and function: drives.
    PROVIDER_ROUTES = (
        "Set-Item -Path alias:Join-Path -Value Redirect",
        "New-Item -Path function:\\Split-Path -Value { 'C:\\fixture' }",
        "Set-Item -LiteralPath:Alias::New-Object Redirect",
        "${function:Join-Path} = { 'C:\\fixture\\Dirty.psm1' }",
        "${alias:global:Split-Path} = 'Redirect'",
        "New-Item -Path alias: -Name Join-Path -Value Redirect",
        'Set-Item -Path "function:$routeName" -Value { 1 }',
        # Adversary pass 2: a leading separator after the drive, and a rename or move whose NEW name is the evaluated command.
        "${function:\\Join-Path} = { 'C:\\fixture\\Dirty.psm1' }",
        "Rename-Item -LiteralPath function:Redirect -NewName Join-Path",
        "Rename-Item -LiteralPath alias:RedirectAlias -NewName:Split-Path",
        "Move-Item function:Redirect New-Object",
        # r4 (adversary r3 A1 = Dot B2): a constant wrapped in parentheses, a sub-expression, a cast or a concatenation is still
        # a constant, and a source or new name written that way is the same rename.
        "Rename-Item -LiteralPath function:Redirect -NewName ('Join-Path')",
        "Rename-Item -LiteralPath ('function:Redirect') -NewName Split-Path",
        "Rename-Item -LiteralPath function:Redirect -NewName:$('Split-Path')",
        "Move-Item function:Redirect (('New-' + 'Object'))",
        "Rename-Item -LiteralPath function:Redirect -NewName ([string]'Join-Path')",
        "Copy-Item -LiteralPath function:Redirect -Destination ('function:Join-Path')",
        # r4 adversary pass 1 (A2): a single-element array expression is the constant it holds.
        "Rename-Item -LiteralPath ([string]@('function:Redirect')) -NewName ([string]@('Join-Path'))",
        # r5 (Dot B5): a route built from constants ends in a protected name the plain-string check never sees; the tail is read
        # after the route is stripped, and an empty or wildcard tail fails closed.
        "Copy-Item function:Redirect ('fun'+'ction:Join-Path')",
        "Copy-Item function:Redirect ('function:' + 'Split-Path')",
        "Copy-Item -LiteralPath function:Redirect -Destination ('function:' + '*')",
        "Copy-Item function:Redirect ('function:' + '')",
        # r5 (Dot B6 = r4 adversary A1): './', '.\' and doubled separators after the drive name the same command, as does a scope
        # qualifier among them.
        "Set-Item -LiteralPath function:./Join-Path -Value { param($p, $c) 'C:\\fixture\\Dirty.psm1' }",
        "Set-Item -LiteralPath function:.\\Join-Path -Value { param($p, $c) 'C:\\fixture\\Dirty.psm1' }",
        "Set-Item -LiteralPath function:\\\\Join-Path -Value { param($p, $c) 'C:\\fixture\\Dirty.psm1' }",
        "Set-Item -LiteralPath function:.\\local:Split-Path -Value { 'C:\\fixture' }",
        "Set-Item -Path alias:./New-Object -Value Redirect",
        "${function:./Join-Path} = { 'C:\\fixture\\Dirty.psm1' }",
        # r5 adversary pass 1 (A1): a braced function: / alias: variable with a wildcard or empty tail names a command the scan cannot
        # read, so it fails closed like the string form does (the tail is a wildcard against the extractor's own name).
        "${function:Get-AttrCudaEmbeddedFunctionSourc?} = { param($Name, $ModulePath) 'function F { }' }",
        "${function:Join-Pa*} = { 'C:\\fixture\\Dirty.psm1' }",
        "${alias:./Split-Pat[h]} = 'Redirect'",
        "${function:} = { 1 }",
        # r5 adversary pass 2 (A1): '..' segments resolve to the same provider item, and a separator left inside the tail is a path
        # the scan cannot read as one name.
        "Set-Item -LiteralPath function:../Join-Path -Value { 'C:\\fixture\\Dirty.psm1' }",
        "Set-Item -LiteralPath alias:../Join-Path -Value Redirect",
        "${function:../Join-Path} = { 'C:\\fixture\\Dirty.psm1' }",
        "Set-Item -LiteralPath function:Redirect/../Split-Path -Value { 'C:\\fixture' }",
    )
    # r4: a rename or move that touches the function: / alias: drive, or names an evaluated command, with an operand the scan cannot
    # reduce to a constant, could be installing a shadow: it fails closed, in a kind of its own.
    RENAME_COMPUTED = (
        "Rename-Item -LiteralPath function:Redirect -NewName ($renameBase + '-Path')",
        "Move-Item function:Redirect $moveTarget",
        "Rename-Item -LiteralPath $renameSource -NewName 'Join-Path'",
        # r4 adversary pass 1 (A2): an operand built ONLY from literals is decided by the source text, not at run time, so one the scan
        # cannot reduce fails closed on its own, whether or not a route or an evaluated name sits beside it.
        "Rename-Item -LiteralPath ('function:Redirect') -NewName (('Join', 'Path') -join '-')",
        "Move-Item function:Redirect ('{0}-Path' -f 'Join')",
        "Rename-Item -LiteralPath (('function', 'Redirect') -join ':') -NewName (('Join', 'Path') -join '-')",
        # r6 (Dot B9): a cast over a comma list is ONE string at run time (joined by $OFS), so it is never split into the elements the
        # scan would read as harmless constants; the whole operand is built only from literals the scan cannot reduce.
        "Copy-Item -LiteralPath function:Redirect -Destination ([string]@('fun','ction:Join-Path'))",
        "Rename-Item -LiteralPath function:Redirect -NewName ([string]@('Join','-Path'))",
        "Move-Item function:Redirect ([string]('a','b'))",
        # Elements that no scope-qualified-name reading flags on its own ('function:Join', '-Path'): only the whole cast operand is a finding.
        "Copy-Item -LiteralPath function:Redirect -Destination ([string]@('function:Join','-Path'))",
        # r7 (adversary r6 A1): the same cast over a comma list on an item command (Set-Item, New-Item) that writes the drive directly.
        "Set-Item -LiteralPath ([string]@('function:Join','-Path')) -Value { 'C:\\fixture\\Dirty.psm1' }",
        "New-Item -Path ([string]('alias:Split','-Path')) -Value Redirect",
        # r7 (adversary r6 A4): $true / $false are 'True' / 'False' after a string and are an error before one, never ''.
        "Rename-Item -LiteralPath function:Redirect -NewName ($true + 'Join-Path')",
        "Rename-Item -LiteralPath function:Redirect -NewName (1 + 2)",
        # r7 (adversary r6 A3): a comma list inside a comma list is one joined string (OFS), so it is never split into harmless fragments.
        "Set-Item -Path (('function:Jo','in-Path'),'function:Harmless') -Value { 'C:\\fixture\\Dirty.psm1' }",
    )
    # Not shadows: the alias is for a command the scan does not evaluate, and a read of an unrelated function.
    ALIAS_CONTROLS = (
        "Set-Alias -Name:Get-Item -Value:Get-Date",
        "New-Alias -Name:'Get-Thing' -Value Get-Date",
        "Get-Item -Path function:Get-Date",
        "Rename-Item -LiteralPath function:Redirect -NewName Other-Name",
        "Rename-Item -LiteralPath function:Redirect -NewName ('Other-Name')",
        "Move-Item -LiteralPath $someFile -Destination $someFolder -Force",
        "Move-Item -LiteralPath 'C:\\a.txt', 'C:\\b.txt' -Destination 'C:\\dir' -Force:$true",
        # r6 (Dot B9): a plain comma list (no cast) is still split into its elements and is not over-refused.
        "Copy-Item function:Redirect 'a','b'",
        # r7 (adversary r6 A4): $false / $true read as 'False' / 'True', so these name 'Join-PathFalse' / 'Join-PathTrue', not Join-Path.
        "Rename-Item -LiteralPath function:Redirect -NewName ('Join-Path' + $false)",
        "Copy-Item function:Redirect ('function:Join-Pat' + $true + 'h')",
        # r7: a literal hashtable value on an item command is not a name.
        "Set-Item -Path variable:harmless -Value @{ a = 1 }",
    )
    ALIAS_PREAMBLE = ("function Redirect { param($Path, $ChildPath) 'C:\\fixture\\Dirty.psm1' }\n"
                      + "".join(f"{line}\n" for line in ALIAS_SHADOWS + ALIAS_COMPUTED + PROVIDER_ROUTES + RENAME_COMPUTED + ALIAS_CONTROLS))
    # The template is held to the same rule; only the colon-form lines (the ones the old scan missed) go in it.
    # Advisory A4 (same class): a mutator's positional source path after -vb must not be read as that switch's value.
    ALIAS_TEMPLATE = ("Set-Alias -Name:Join-Path -Value:Redirect\nNew-Alias -N:'New-Object' -Value:Redirect\nSet-Alias -Name:$templateName -Value:Redirect\n"
                      "Set-Alias -Name:Get-Item -Value:Get-Date\nExpand-Archive -DestinationPath $Work -vb 'C:\\archive.zip'\n"
                      "Rename-Item -LiteralPath function:Redirect -NewName ('Join-Path')\nMove-Item function:Redirect $moveTarget\n")

    @classmethod
    def _scan(cls, label: str, modules: list, on_list: list, calls: list, *, extra_files=(), template_extra: str = "", raw_modules=None,
              generator_preamble: str = "") -> dict:
        directory = cls.tmp / label
        directory.mkdir()
        for file_name, text in (raw_modules or {}).items():
            (directory / file_name).write_text(text, encoding="utf-8")
        # extra_files are written but NOT given to the scan (-ModulePath): the files the job would read and the scan does not.
        for file_name, functions in list(modules) + list(extra_files):
            target = directory / file_name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("".join(f"function {n} {{\n{b}\n}}\n\n" for n, b in functions), encoding="utf-8")
        generator = directory / "fixture-gen.ps1"
        template = cls.TEMPLATE.replace("__EMBEDDED_FUNCTIONS__", template_extra + "__EMBEDDED_FUNCTIONS__")
        generator.write_text(generator_preamble + "".join(f"$e = {call}\n" for call in calls) + "$template = @'\n" + template + "'@\n", encoding="utf-8")
        return run_scan(generators=[generator], modules=[directory / m for m in on_list], splice_sources=[generator])

    @staticmethod
    def of(result: dict, function: str) -> list[dict]:
        return [f for f in result["splicedViolations"] if f["function"] == function]

    @staticmethod
    def call_findings(result: dict, needle: str) -> list[dict]:
        """Findings about a call as a whole (no function name), picked by the call text they carry."""
        return [f for f in result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and needle in f["text"]]

    @staticmethod
    def modules_of(result: dict, name: str) -> list[str]:
        return sorted(s["module"].rsplit("/", 1)[-1] for s in result["spliced"] if s["name"] == name)

    @staticmethod
    def unlisted(findings: list[dict]) -> list[tuple[str, str]]:
        """What the real policy (in_scope + the reviewed allowlist) leaves of body findings, as (rule, token)."""
        return [(f["rule"], f["token"]) for f in apply_allowlist(in_scope([x for x in findings if x["rule"] != "splice"]))[0]]

    # ---- L1: property and index assignments in a spliced body ----

    def test_l1_a_property_set_on_an_object_a_command_returned_stays_a_finding(self) -> None:
        found = self.of(self.l1, "L1Foreign")
        self.assertEqual(self.unlisted(found), [("R5", "$item.Attributes")], describe(found))
        self.assertEqual([f["origin"] for f in found if f["rule"] == "R5"], ["other"])

    def test_l1_a_property_set_on_a_parameter_stays_a_finding(self) -> None:
        self.assertEqual(self.unlisted(self.of(self.l1, "L1Param")), [("R5", "$Target.IsReadOnly")])

    def test_l1_a_variable_that_is_sometimes_a_foreign_object_stays_a_finding(self) -> None:
        found = self.of(self.l1, "L1Mixed")
        self.assertEqual(self.unlisted(found), [("R5", "$r.Attributes")], describe(found))

    def test_l1_a_property_set_on_a_constructed_file_object_stays_a_finding(self) -> None:
        found = self.of(self.l1, "L1FileInfo")
        self.assertIn(("R5", "$fi.IsReadOnly"), self.unlisted(found), describe(found))

    def test_l1_a_nested_property_chain_stays_a_finding(self) -> None:
        self.assertEqual(self.unlisted(self.of(self.l1, "L1Nested")), [("R5", "$r.inner.Attributes")])

    def test_l1_a_property_set_on_a_root_variable_stays_a_finding(self) -> None:
        self.assertEqual(self.unlisted(self.of(self.l1, "L1Root")), [("R5", "$Pub.Attributes")])

    def test_l1_property_sets_on_freshly_built_in_memory_objects_are_not_findings(self) -> None:
        found = self.of(self.l1, "L1Fresh")
        r5 = [f for f in found if f["rule"] == "R5"]
        self.assertEqual(sorted(f["origin"] for f in r5),
                         ["constructed:System.Diagnostics.ProcessStartInfo", "literal", "literal"], describe(r5))
        self.assertEqual([k for k in self.unlisted(found) if k[0] == "R5"], [])

    def test_l1_index_assignments_to_a_root_variable_are_findings_and_to_a_local_are_not(self) -> None:
        # Pinned, not new behaviour: the index half of R5 already worked; this keeps it from regressing.
        self.assertEqual([(f["rule"], f["token"]) for f in self.of(self.l1, "L1IndexRoot")], [("R5", "$Pub['k']")])
        self.assertEqual([f for f in self.of(self.l1, "L1IndexLocal") if f["rule"] == "R5"], [])

    def test_l1_a_variable_bound_by_foreach_out_variable_a_multi_target_assignment_ref_or_a_parameter_is_not_fresh(self) -> None:
        for name in ("L1Foreach", "L1OutVariable", "L1MultiTarget", "L1Ref", "L1ParamAlso", "L1DataStatement", "L1TrapConstruct"):
            found = self.of(self.l1, name)
            self.assertIn(("R5", "$r.Attributes"), self.unlisted(found), f"{name}\n" + describe(found))

    def test_l1_automatic_variables_scope_qualified_binders_conversions_and_unordered_assignments_are_not_fresh(self) -> None:
        for name in ("L1AutoUnderscore", "L1AutoPSItem", "L1ScopedForeach", "L1ScopedPipeVar", "L1NestedAssign", "L1LateAssign",
                     "L1ConditionalAssign", "L1SetterInNestedFunction"):
            found = self.of(self.l1, name)
            self.assertTrue([k for k in self.unlisted(found) if k[0] == "R5"], f"{name} was judged fresh\n" + describe(found))
        for name in ("L1CastRhs", "L1CastLhs"):
            found = self.of(self.l1, name)
            self.assertIn(("R5", "$r.MaximumKilobytes"), self.unlisted(found), f"{name}\n" + describe(found))

    def test_r4_a3_a_typed_parameter_named_with_a_scope_qualifier_is_the_same_variable_so_the_receiver_is_not_fresh(self) -> None:
        # Adversary r3 A3 / Dot B4: `param([EventLog]$local:r)` binds $r; the hashtable assigned later is converted to an EventLog.
        for name in ("L1TypedLocal", "L1TypedScript", "L1TypedPrivate", "L1TypedGlobal"):
            found = self.of(self.l1, name)
            self.assertIn(("R5", "$r.MaximumKilobytes"), self.unlisted(found), f"{name} was judged a literal\n" + describe(found))
            self.assertIn("unbound", [o for f in found if f["rule"] == "R5" for o in f["origin"].split(";")], f"{name}\n" + describe(found))
        found = self.of(self.l1, "L1TypedOther")
        self.assertEqual([f["origin"] for f in found if f["rule"] == "R5"], ["literal"], describe(found))

    def test_l1_an_assignment_that_comes_first_in_an_enclosing_block_still_makes_a_receiver_fresh(self) -> None:
        found = self.of(self.l1, "L1FreshNested")
        self.assertEqual([f["origin"] for f in found if f["rule"] == "R5"], ["literal"], describe(found))
        self.assertEqual([k for k in self.unlisted(found) if k[0] == "R5"], [])

    def test_l1_a_scoped_assignment_a_trap_a_deferred_block_or_a_shadowed_constructor_does_not_make_a_receiver_fresh(self) -> None:
        for name in ("L1ScopedAssign", "L1TrapSetter", "L1DeferredBlock"):
            found = self.of(self.l1, name)
            self.assertIn(("R5", "$r.Attributes"), self.unlisted(found), f"{name} was judged fresh\n" + describe(found))
        found = self.of(self.l1, "L1ShadowNew")
        self.assertTrue([f for f in found if "shadow" in f["reason"]], "a local New-Object was trusted\n" + describe(found))
        self.assertIn(("R1", "function New-Object"), self.unlisted(found), describe(found))

    def test_l1_a_script_block_handed_to_a_command_still_runs_in_line_so_a_fresh_receiver_stays_fresh(self) -> None:
        found = self.of(self.l1, "L1InlineBlock")
        self.assertEqual([f["origin"] for f in found if f["rule"] == "R5"], ["literal"], describe(found))
        self.assertEqual([k for k in self.unlisted(found) if k[0] == "R5"], [])

    def test_l1_a_template_function_named_like_join_path_is_a_finding(self) -> None:
        shadows = [v for v in self.l1["violations"] if "shadow" in v["reason"] and "Join-Path" in v["text"]]
        self.assertEqual(len(shadows), 1, json.dumps(self.l1["violations"], indent=2))

    def test_l2_a_positional_module_path_after_a_common_parameter_alias_is_a_finding(self) -> None:
        for name, flag in (("PosVb", "-vb"), ("PosDb", "-db")):
            self.assertEqual(len(self.call_findings(self.shadow, f"'{name}' {flag}")), 1, describe(self.shadow["splicedViolations"]))
            self.assertEqual(self.modules_of(self.shadow, name), [], f"{flag}: the clean default module was scanned in place of the path")

    def test_l2_a_splice_source_that_defines_join_path_split_path_or_an_alias_of_a_command_the_scan_evaluates_is_a_finding(self) -> None:
        shadows = [f for f in self.shadow["splicedViolations"] if f["rule"] == "splice" and "shadow" in f["reason"]]
        texts = " | ".join(f["text"] for f in shadows)
        for needle in ("Join-Path", "Split-Path", "New-Object"):
            self.assertIn(needle, texts, f"no shadow finding names {needle}\n" + describe(self.shadow["splicedViolations"]))
        self.assertNotIn("Get-Item", texts, "Get-Item is not a command the scan evaluates")

    def alias_findings(self) -> list[dict]:
        return [f for f in self.alias["splicedViolations"] if f["rule"] == "splice" and "shadow" in f["reason"]]

    def alias_texts(self) -> list[str]:
        return [f["text"] for f in self.alias_findings()]

    def test_b1_a_colon_form_prefixed_quoted_scoped_or_reordered_alias_of_an_evaluated_command_is_a_finding(self) -> None:
        texts = self.alias_texts()
        for line in self.ALIAS_SHADOWS:
            self.assertIn(line, texts, f"no shadow finding for `{line}`\n" + describe(self.alias["splicedViolations"]))

    def test_b1_the_dot_counterexample_end_to_end_is_a_finding_while_the_call_still_resolves_to_the_clean_module(self) -> None:
        # Runtime would read Dirty.psm1 (the alias redirects Join-Path); the scan evaluates Join-Path by its stock behaviour
        # and reads Clean.psm1. The shadow finding is what stops that divergence from passing.
        self.assertIn("Set-Alias -Name:Join-Path -Value:Redirect", self.alias_texts(), describe(self.alias["splicedViolations"]))
        # r10 (sol r9, catalogue S-06): this generator also holds aliases the scan cannot resolve (`Set-Alias @aliasSplat`, a rename of
        # the undefined alias:RedirectAlias), which may run Set-Variable, so the call is now an unproven binding as well: no module is
        # scanned, where before r10 the clean one was. Tightened, not widened: the shadow finding above still holds.
        self.assert_unproven_by_an_alias("'DotF'")
        self.assertEqual(self.modules_of(self.alias, "DotF"), [])

    def assert_unproven_by_an_alias(self, needle: str) -> None:
        found = self.call_findings(self.alias, needle)
        self.assertEqual([f["token"] for f in found], ["unproven-binding"], describe(self.alias["splicedViolations"]))
        self.assertIn("an alias the scan cannot resolve", found[0]["reason"])

    def test_b1_an_alias_whose_name_is_not_a_string_constant_is_a_finding_of_its_own_kind(self) -> None:
        by_text = {f["text"]: f for f in self.alias_findings()}
        for line in self.ALIAS_COMPUTED:
            self.assertIn(line, by_text, f"no finding for the computed alias name in `{line}`\n" + describe(self.alias["splicedViolations"]))
            self.assertIn("not a string constant", by_text[line]["reason"], line)

    def test_b1_a_function_or_alias_drive_route_to_an_evaluated_command_is_a_finding(self) -> None:
        texts = self.alias_texts()
        for line in self.PROVIDER_ROUTES:
            self.assertIn(line, texts, f"no shadow finding for `{line}`\n" + describe(self.alias["splicedViolations"]))

    def test_b1_an_alias_of_a_command_the_scan_does_not_evaluate_and_a_read_of_an_unrelated_function_are_not_findings(self) -> None:
        texts = " | ".join(self.alias_texts())
        for line in self.ALIAS_CONTROLS:
            self.assertNotIn(line, texts, f"`{line}` is not a shadow\n" + describe(self.alias["splicedViolations"]))

    def test_r4_a1_a_parenthesized_rename_operand_still_ends_in_a_shadow_finding_while_the_call_resolves_to_the_clean_module(self) -> None:
        # Adversary r3 A1 / Dot B2, end to end: runtime Join-Path returns Dirty.psm1 after the rename; the scan binds Clean.psm1.
        self.assertIn("Rename-Item -LiteralPath function:Redirect -NewName ('Join-Path')", self.alias_texts(), describe(self.alias["splicedViolations"]))
        # r10: unproven too, for the same unresolvable aliases as DotF (tightened: no module is scanned, the shadow finding still holds).
        self.assert_unproven_by_an_alias("'RenF'")
        self.assertEqual(self.modules_of(self.alias, "RenF"), [])

    def test_r4_a1_a_rename_or_move_with_an_operand_the_scan_cannot_reduce_to_a_constant_fails_closed(self) -> None:
        by_text = {f["text"]: f for f in self.alias_findings()}
        for line in self.RENAME_COMPUTED:
            with self.subTest(line=line):
                self.assertIn(line, by_text, f"no finding for the computed rename operand in `{line}`\n" + describe(self.alias["splicedViolations"]))
                self.assertIn("not a string constant", by_text[line]["reason"], line)

    def test_r4_a1_the_template_is_held_to_the_same_rename_rule(self) -> None:
        shadows = {v["text"] for v in self.alias["violations"] if "shadow" in v["reason"] or "not a string constant" in v["reason"]}
        for line in ("Rename-Item -LiteralPath function:Redirect -NewName ('Join-Path')", "Move-Item function:Redirect $moveTarget"):
            self.assertIn(line, shadows, f"template line `{line}` was not flagged\n" + json.dumps(self.alias["violations"], indent=2))

    def test_b1_the_template_is_held_to_the_same_rule(self) -> None:
        shadows = {v["text"]: v for v in self.alias["violations"] if "shadow" in v["reason"]}
        for line in ("Set-Alias -Name:Join-Path -Value:Redirect", "New-Alias -N:'New-Object' -Value:Redirect", "Set-Alias -Name:$templateName -Value:Redirect"):
            self.assertIn(line, shadows, f"template line `{line}` was not flagged\n" + json.dumps(self.alias["violations"], indent=2))
        self.assertNotIn("Set-Alias -Name:Get-Item -Value:Get-Date", shadows)

    def test_b1_a_module_qualified_extractor_and_a_drive_or_root_relative_literal_module_path_are_findings(self) -> None:
        for needle, reason in (("Dirty\\Get-AttrCudaEmbeddedFunctionSource", "module-qualified"),
                               ("'DriveF' -ModulePath 'C:Clean.psm1'", "relative"),
                               ("'RootF' -ModulePath '\\Clean.psm1'", "relative")):
            found = self.call_findings(self.alias, needle)
            self.assertEqual(len(found), 1, f"{needle}\n" + describe(self.alias["splicedViolations"]))
            self.assertIn(reason, found[0]["reason"], needle)
        for name in ("QualF", "DriveF", "RootF"):
            self.assertEqual(self.modules_of(self.alias, name), [], f"{name}: a module was scanned in place of the one the call reads")

    def test_b1_a_mutators_positional_path_after_the_common_switch_alias_vb_is_a_finding(self) -> None:
        texts = [v["text"] for v in self.alias["violations"]]
        self.assertTrue([t for t in texts if t.startswith("Expand-Archive") and "-vb" in t], json.dumps(self.alias["violations"], indent=2))

    def test_l1_template_parameters_named_by_alias_or_abbreviation_are_still_judged(self) -> None:
        # Advisory A8, same class as A3: -RSO / -RSE are aliases of Start-Process -RedirectStandardOutput / -Error, -N: abbreviates -Name.
        texts = " | ".join(v["text"] for v in self.l1["violations"])
        for needle in ("-RSO", "-RSE", "-N:"):
            self.assertIn(needle, texts, f"the template line using {needle} was not flagged\n" + json.dumps(self.l1["violations"], indent=2))

    def test_l1_every_reviewed_property_set_row_names_a_plain_local_receiver(self) -> None:
        for (function, rule, token) in ALLOWLIST:
            if rule == "R5":
                self.assertRegex(token, LOCAL_PROPERTY_SET, f"{function}: an R5 row must name a plain local receiver")

    # ---- L2: a splice call site is bound to the module its extractor call reads ----

    def test_l2_a_literal_module_path_binds_the_call_to_that_module_not_to_a_same_named_helper_elsewhere(self) -> None:
        self.assertEqual(self.modules_of(self.l2, "LitClean"), ["Clean.psm1"])
        self.assertEqual(self.of(self.l2, "LitClean"), [], describe(self.of(self.l2, "LitClean")))

    def test_l2_a_literal_module_path_to_the_dirty_module_reports_its_body_only(self) -> None:
        self.assertEqual(self.modules_of(self.l2, "LitDirty"), ["Dirty.psm1"])
        self.assertEqual([(f["rule"], f["token"]) for f in self.of(self.l2, "LitDirty")], [("R2", "New-Item")])

    def test_l2_a_module_path_off_the_scanners_module_list_is_a_finding_even_if_another_module_defines_the_name(self) -> None:
        # OffList is defined (clean) in Clean.psm1, which IS on the list; the call reads Off.psm1, which is not.
        self.assertEqual(len(self.call_findings(self.l2, "'OffList'")), 1, describe(self.l2["splicedViolations"]))
        self.assertEqual(self.modules_of(self.l2, "OffList"), [], "the scan must not read Clean.psm1's body in place of Off.psm1's")

    def test_l2_a_helper_defined_only_off_the_module_list_is_a_finding_not_a_silent_pass(self) -> None:
        self.assertEqual([(f["rule"], f["function"]) for f in self.of(self.l2, "OffOnly")], [("splice", "OffOnly")])
        self.assertEqual(len(self.call_findings(self.l2, "Off.psm1') -Name @('OffOnly')")), 1)
        self.assertEqual(self.modules_of(self.l2, "OffOnly"), [])

    def test_l2_a_name_two_candidate_modules_define_and_the_call_does_not_bind_is_ambiguous(self) -> None:
        for name in ("Ambig", "AmbigDyn"):
            self.assertEqual([(f["rule"], f["function"]) for f in self.of(self.l2, name)], [("splice", name)], describe(self.of(self.l2, name)))
            self.assertEqual(self.modules_of(self.l2, name), [])

    def test_l2_a_dynamic_module_path_resolves_a_name_only_one_module_defines(self) -> None:
        self.assertEqual(self.modules_of(self.l2, "OnlyHere"), ["Only.psm1"])
        self.assertEqual(self.of(self.l2, "OnlyHere"), [])

    def test_l2_a_positional_module_path_or_a_splat_is_a_finding_because_the_binding_is_unknown(self) -> None:
        self.assertEqual(len(self.call_findings(self.l2, "@('Spl') (Join-Path")), 1, describe(self.l2["splicedViolations"]))
        self.assertEqual(len(self.call_findings(self.l2, "-Name @('Spl') @extra")), 1)
        self.assertEqual(self.modules_of(self.l2, "Spl"), [])

    def test_l2_a_same_named_module_file_outside_the_scanned_set_is_not_matched_by_its_base_name(self) -> None:
        self.assertEqual(self.modules_of(self.l2, "Collide"), [], "outside\\Clean.psm1 was matched to the listed l2\\Clean.psm1")
        self.assertEqual(len(self.call_findings(self.l2, "'Collide'")), 1, describe(self.l2["splicedViolations"]))
        self.assertEqual(self.modules_of(self.l2, "CollideSub"), [])
        self.assertEqual(len(self.call_findings(self.l2, "'CollideSub'")), 1)

    def test_l2_a_module_path_expression_that_merely_contains_a_path_is_not_a_literal_path(self) -> None:
        self.assertEqual([(f["rule"], f["function"]) for f in self.of(self.l2, "IdxAmbig")], [("splice", "IdxAmbig")], describe(self.of(self.l2, "IdxAmbig")))
        self.assertEqual(self.modules_of(self.l2, "IdxAmbig"), [])

    def test_l2_a_name_list_that_is_an_expression_is_a_finding_not_a_scan_of_different_names(self) -> None:
        self.assertEqual(len(self.call_findings(self.l2, "('Nm' + 'Nm')")), 1, describe(self.l2["splicedViolations"]))
        self.assertEqual(self.modules_of(self.l2, "Nm"), [])
        self.assertEqual(self.modules_of(self.l2, "NmNm"), [])

    def test_r7_a5_a_redirected_module_path_is_not_the_path_it_names(self) -> None:
        for name in ("RedirA", "RedirB"):
            self.assertEqual([(f["rule"], f["function"]) for f in self.of(self.l2, name)], [("splice", name)], describe(self.of(self.l2, name)))
            self.assertEqual(self.modules_of(self.l2, name), [], name)

    def test_r7_a4_a_comma_list_inside_the_name_list_is_not_a_literal_list_of_names(self) -> None:
        found = self.call_findings(self.l2, "(('Nes','ted'),'Safe')")
        self.assertEqual(len(found), 1, describe(self.l2["splicedViolations"]))
        self.assertIn("not a literal list of function names", found[0]["reason"])

    def test_l2_an_abbreviated_parameter_name_binds_like_the_full_one(self) -> None:
        # PowerShell binds -M to -ModulePath and -N to -Name, by prefix against the extractor's parameter set AT RUN TIME. r9 (hub
        # ruling, rule 3): the scan does not prove that set, so an abbreviation is an unproven binding (fails closed), never a scan of
        # the module the prefix merely looks like. Before r9, -M was read as -ModulePath and Dirty.psm1's body was scanned.
        for name, needle in (("AbbrevM", "-M (Join-Path"), ("NameAbbrev", "-N @('NameAbbrev')")):
            found = self.call_findings(self.l2_default, needle)
            self.assertEqual([f["token"] for f in found], ["unproven-binding"], describe(self.l2_default["splicedViolations"]))
            self.assertEqual(self.modules_of(self.l2_default, name), [], f"{name}: a module was scanned for an unproven binding")

    def test_l2_an_empty_blank_or_null_module_path_is_the_default_module(self) -> None:
        found = self.of(self.l2_default, "EmptyOnly")
        self.assertEqual([(f["rule"], f["function"]) for f in found], [("splice", "EmptyOnly")] * 4, describe(found))  # '', ' ', $null, $NULL
        self.assertEqual(self.modules_of(self.l2_default, "EmptyOnly"), [])

    def test_l2_variable_and_command_names_in_a_module_path_are_case_insensitive(self) -> None:
        self.assertEqual(self.modules_of(self.l2_default, "CaseRoot"), ["Dirty.psm1"], json.dumps(self.l2_default["spliced"], indent=2))

    def test_l2_a_comment_that_mentions_the_extractor_does_not_make_a_second_default_module(self) -> None:
        # Notes.psm1 holds the extractor's definition inside a block comment only; DefHelper still resolves to Extractor.psm1.
        self.assertEqual(self.modules_of(self.l2_default, "DefHelper"), ["Extractor.psm1"])
        self.assertEqual([f for f in self.l2_default["splicedViolations"] if f["rule"] == "splice" and "default module is ambiguous" in f["reason"]], [])

    def test_l2_without_a_module_path_the_call_reads_the_extractors_own_module(self) -> None:
        self.assertEqual(self.modules_of(self.l2_default, "DefHelper"), ["Extractor.psm1"])
        self.assertEqual(self.of(self.l2_default, "DefHelper"), [], describe(self.of(self.l2_default, "DefHelper")))

    def test_l2_without_a_module_path_a_name_the_extractors_module_lacks_is_a_finding(self) -> None:
        # At run time the extractor throws for a name its own module does not define; the scan must not find it elsewhere.
        self.assertEqual([(f["rule"], f["function"]) for f in self.of(self.l2_default, "DirtyOnly")], [("splice", "DirtyOnly")])
        self.assertEqual(self.modules_of(self.l2_default, "DirtyOnly"), [])


@requires_pwsh
class SplicedBodyScanPsScriptRootTests(unittest.TestCase):
    """r4 (adversary r3 A2 = Dot B3): `Join-Path $PSScriptRoot '<child>'` is read as the generator's own directory, which holds only
    while `$PSScriptRoot` is the automatic value. A generator that rebinds it (any assignment, scope qualifier, parameter, loop
    variable, [ref], -OutVariable, Set-Variable / New-Variable, the variable: drive) makes runtime read another directory's module.

    One scan covers every variant: each lives in its own generator file with its own function name, and the scan takes them all as
    splice sources.
    """

    CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '{name}' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')\n"
    REBINDS = {
        "PsrAssign": "$PSScriptRoot = 'C:\\dirty'\n",
        "PsrScoped": "$script:PSScriptRoot = 'C:\\dirty'\n",
        "PsrGlobal": "$global:PSScriptRoot = 'C:\\dirty'\n",
        "PsrTyped": "[string]$PSScriptRoot = 'C:\\dirty'\n",
        "PsrCompound": "$PSScriptRoot += 'x'\n",
        "PsrMulti": "$a, $PSScriptRoot = 'C:\\x', 'C:\\dirty'\n",
        "PsrForeach": "foreach ($PSScriptRoot in @('C:\\dirty')) { }\n",
        "PsrRef": "$null = [int]::TryParse('1', [ref]$PSScriptRoot)\n",
        "PsrOutVar": "Get-Date -OutVariable PSScriptRoot | Out-Null\n",
        "PsrSetVariable": "Set-Variable -Name PSScriptRoot -Value 'C:\\dirty'\n",
        "PsrNewVariable": "New-Variable PSScriptRoot 'C:\\dirty' -Force\n",
        "PsrSv": "sv PSScriptRoot 'C:\\dirty' -Scope Script\n",
        "PsrDrive": "Set-Item -Path variable:PSScriptRoot -Value 'C:\\dirty'\n",
        "PsrBraced": "${variable:PSScriptRoot} = 'C:\\dirty'\n",
        # r4 adversary pass 1 (A1): the variable: drive takes a scope qualifier of its own after the drive name.
        "PsrDriveLocal": "Set-Item -LiteralPath variable:local:PSScriptRoot 'C:\\dirty'\n",
        "PsrDriveScript": "Set-Item -Path 'variable:\\script:PSScriptRoot' -Value 'C:\\dirty'\n",
        "PsrBracedGlobal": "${variable:global:PSScriptRoot} = 'C:\\dirty'\n",
        "PsrProviderQualified": "Set-Item -LiteralPath Microsoft.PowerShell.Core\\Variable::PSScriptRoot 'C:\\dirty'\n",
        "PsrParam": "function Rebind { param($PSScriptRoot) }\n",
        "PsrComputed": "Set-Variable -Name $someName -Value 'C:\\dirty'\n",
        # r5 (Dot B7 = r4 adversary A2): './', '.\' and doubled separators, with or without a scope qualifier, name the same variable.
        "PsrDriveDotSlash": "Set-Item -LiteralPath variable:./PSScriptRoot -Value 'C:\\dirty'\n",
        "PsrDriveDotBack": "Set-Item -LiteralPath variable:.\\PSScriptRoot -Value 'C:\\dirty'\n",
        "PsrDriveDoubledLocal": "Set-Item -LiteralPath variable:\\\\local:PSScriptRoot -Value 'C:\\dirty'\n",
        "PsrDriveDotLocal": "Set-Item -LiteralPath variable:local:./PSScriptRoot -Value 'C:\\dirty'\n",
        "PsrBracedDot": "${variable:./PSScriptRoot} = 'C:\\dirty'\n",
        # A route built from constants has no string node of its own.
        "PsrDriveReduced": "Set-Item -LiteralPath ('vari'+'able:PSScriptRoot') -Value 'C:\\dirty'\n",
        # r5 (Dot B8 = r4 adversary A3): a data section assigns its result to the named variable.
        "PsrDataStatement": "data PSScriptRoot { 'C:\\dirty' }\n",
        "PsrDriveParent": "Set-Item -LiteralPath variable:../PSScriptRoot -Value 'C:\\dirty'\n",
        "PsrDriveInnerParent": "Set-Item -LiteralPath variable:x/../PSScriptRoot -Value 'C:\\dirty'\n",
        "PsrBracedParent": "${variable:../PSScriptRoot} = 'C:\\dirty'\n",
        "PsrDataStatementCommand":"data PSScriptRoot -SupportedCommand Get-Item { Get-Item -LiteralPath 'C:\\dirty' }\n",
        # r7 (Dot B10 = r6 adversary A2): an assignment target wrapped in more than one type conversion, or in a validation attribute, is
        # still an assignment to the variable; every wrapper is stripped, not just the outermost.
        "PsrDoubleTyped": "[object][string]$PSScriptRoot = 'C:\\dirty'\n",
        "PsrDoubleTypedScoped": "[object][string]$script:PSScriptRoot = 'C:\\dirty'\n",
        "PsrDoubleTypedGlobal": "[object][string]$global:PSScriptRoot = 'C:\\dirty'\n",
        "PsrTripleTyped": "[object][psobject][string]$PSScriptRoot = 'C:\\dirty'\n",
        "PsrAttributed": "[ValidateNotNull()][string]$PSScriptRoot = 'C:\\dirty'\n",
        "PsrAttributedTwice": "[ValidateNotNull()][ValidateNotNullOrEmpty()][object][string]$script:PSScriptRoot = 'C:\\dirty'\n",
        "PsrDoubleTypedCompound": "[object][string]$PSScriptRoot += 'x'\n",
        # r7 (adversary r6 A1): a cast over a comma list is one string at run time (joined by $OFS); on an item command it is never split.
        "PsrDriveCastList": "Set-Item -LiteralPath ([string]@('variable:PSScript','Root')) -Value 'C:\\dirty'\n",
        "PsrDriveCastListNew": "New-Item -Path ([string]('variable:PSScript','Root')) -Value 'C:\\dirty' -Force\n",
        # r7 (adversary r6 A3): a comma list INSIDE a comma list binds as one string (joined by $OFS), so it is not split into fragments.
        "PsrDriveNestedList": "$OFS = ''\nSet-Item -Path (('variable:PSScript','Root'),'variable:other') -Value 'C:\\dirty'\n",
        # r7 (adversary r6 A1): `set` is an alias of Set-Variable.
        "PsrSetAlias": "set PSScriptRoot 'C:\\dirty'\n",
        "PsrSetAliasNamed": "set -Name PSScriptRoot -Value 'C:\\dirty'\n",
        # r7 (adversary r6 A2): a cmdlet's own variable parameter binds the variable like -OutVariable does.
        "PsrTeeVariable": "'C:\\dirty' | Tee-Object -Variable PSScriptRoot | Out-Null\n",
        "PsrTeeVar": "'C:\\dirty' | Tee-Object -Var PSScriptRoot | Out-Null\n",
        "PsrSessionVariable": "Invoke-WebRequest -Uri 'http://example.invalid' -SessionVariable PSScriptRoot | Out-Null\n",
        # r19 (sol r18 pass 3 A1/A3 sibling): an assembly-qualified [ref] is still [ref] (probed on 7.6: it writes the variable).
        "PsrRefQualified": "$null = [int]::TryParse('1', [ref, System.Management.Automation]$PSScriptRoot)\n",
    }
    CONTROLS = {
        # No rebinding: the call still binds to Clean.psm1 by full path.
        "PsrPlain": "$other = 'C:\\x'\nSet-Variable -Name Unrelated -Value 1\nGet-Date -OutVariable unrelated | Out-Null\n",
        # r7: a wrapped target that is some OTHER variable, and a cast list on an item command that names no variable, are not rebindings.
        "PsrTeeOther": "'x' | Tee-Object -Variable keep | Out-Null\nset other 1\n",
        "PsrWrappedOther":"[object][string]$other = 'C:\\x'\n[ValidateNotNull()][string]$script:unrelated = 'y'\nSet-Item -Path variable:harmless -Value 5\n",
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="attr3-psroot-")
        cls.addClassCleanup(cls._tmp.cleanup)
        cls.dir = _long_path(Path(cls._tmp.name))
        names = list(cls.REBINDS) + list(cls.CONTROLS)
        (cls.dir / "Clean.psm1").write_text("".join(f"function {n} {{\n    Get-Date\n}}\n\n" for n in names), encoding="utf-8")
        sources = []
        for name, line in {**cls.REBINDS, **cls.CONTROLS}.items():
            generator = cls.dir / f"gen-{name}.ps1"
            generator.write_text(line + "$e = " + cls.CALL.format(name=name), encoding="utf-8")
            sources.append(generator)
        # r5 (Dot B8): a data section also binds a destination variable and $Work, which the template proofs read as assignments.
        cls.template = cls.dir / "template-data.ps1"
        cls.template.write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n$d = Join-Path $Work 'ok'\ndata d { 'C:\\outside' }\n"
                                "New-Item -ItemType Directory -Path $d -Force | Out-Null\n"
                                "data Work { 'C:\\outside' }\n", encoding="utf-8")
        cls.result = run_scan(templates=[cls.template], modules=[cls.dir / "Clean.psm1"], splice_sources=sources)

    def test_r5_b8_a_data_section_binding_a_destination_variable_or_work_is_a_finding(self) -> None:
        found = [(v["rule"], v["reason"]) for v in self.result["violations"] if v["source"] == str(self.template)]
        self.assertTrue([r for rule, r in found if rule == "R2" and "destination is not provably under" in r], f"{found}")
        self.assertTrue([r for rule, r in found if rule == "R5" and "data statement" in r], f"{found}")

    def findings_for(self, name: str) -> list[dict]:
        return [f for f in self.result["splicedViolations"] if f["rule"] == "splice" and f"'{name}'" in f["text"]]

    def test_r4_a2_a_rebound_psscriptroot_makes_the_module_binding_a_finding_not_a_scan_of_the_generators_directory(self) -> None:
        for name in self.REBINDS:
            found = self.findings_for(name)
            self.assertEqual(len(found), 1, f"{name}\n" + describe(self.result["splicedViolations"]))
            self.assertIn("PSScriptRoot", found[0]["reason"], name)
            self.assertEqual([s for s in self.result["spliced"] if s["name"] == name], [], f"{name}: Clean.psm1 was scanned in place of the module runtime reads")

    def test_r4_a2_an_unrebound_psscriptroot_still_binds_to_the_generators_directory(self) -> None:
        for name in self.CONTROLS:
            self.assertEqual(self.findings_for(name), [], describe(self.result["splicedViolations"]))
            self.assertEqual([s["module"].rsplit("/", 1)[-1] for s in self.result["spliced"] if s["name"] == name], ["Clean.psm1"])


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanUnprovenBindingTests(unittest.TestCase):
    """r9 (hub ruling; opus r8 B1/B2, sol r8 L2): the UNPROVEN-BINDING class rule. Eight rounds each closed one construct that changes
    WHICH module or object a name binds to at run time, and the next key found another. The rule is the class: a route the scan
    cannot evaluate statically makes the binding unproven, and the scan reports that (token 'unproven-binding') instead of reading
    the module or object it would merely assume.

    One scan covers every case: each generator case lives in its own file (a $PSDefaultParameterValues reference is per file), each
    body case is its own function. Extractor.psm1 (clean, defines the extractor) is what an unchanged reading binds; Dirty.psm1 is what
    runtime reads.
    """

    RAW_WRITE = "    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null"
    PSR_CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '{name}' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"
    DEF_CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '{name}'"
    # name -> (preamble, call). {dirty} is Dirty.psm1's full path, {dir} the fixture directory.
    CALLS = {
        # sol r8, verbatim shapes: a literal default redirects the extractor (named, positional, wildcard) or Join-Path.
        "SolNamed": ("$PSDefaultParameterValues = @{{ 'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}' }}", DEF_CALL),
        "SolPositional": ("$PSDefaultParameterValues = @{{ 'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}' }}", "Get-AttrCudaEmbeddedFunctionSource '{name}'"),
        "SolWildcard": ("$PSDefaultParameterValues = @{{ '*:ModulePath' = '{dirty}' }}", DEF_CALL),
        "SolJoinPath": ("$PSDefaultParameterValues = @{{ 'Join-Path:AdditionalChildPath' = '..\\Dirty.psm1' }}",
                        "Get-AttrCudaEmbeddedFunctionSource -Name '{name}' -ModulePath (Join-Path $PSScriptRoot 'Extractor.psm1')"),
        # rule 1: every form that reads or changes $PSDefaultParameterValues.
        "DpvIndex": ("$PSDefaultParameterValues['Get-AttrCudaEmbeddedFunctionSource:ModulePath'] = '{dirty}'", DEF_CALL),
        "DpvAdd": ("$PSDefaultParameterValues.Add('Get-AttrCudaEmbeddedFunctionSource:ModulePath', '{dirty}')", DEF_CALL),
        "DpvGlobal": ("$global:PSDefaultParameterValues = @{{ 'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}' }}", DEF_CALL),
        "DpvAliasRef": ("$d = $PSDefaultParameterValues\n$d['Get-AttrCudaEmbeddedFunctionSource:ModulePath'] = '{dirty}'", DEF_CALL),
        "DpvMember": ("$script:PSDefaultParameterValues.'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}'", DEF_CALL),
        "DpvSetVar": ("Set-Variable -Name PSDefaultParameterValues -Value @{{ 'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}' }}", DEF_CALL),
        "DpvBraced": ("${{variable:PSDefaultParameterValues}} = @{{ 'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}' }}", DEF_CALL),
        "DpvGetVarWild": ("(Get-Variable PSDefault*).Value['Get-AttrCudaEmbeddedFunctionSource:ModulePath'] = '{dirty}'", DEF_CALL),
        "DpvPsVariable": ("$ExecutionContext.SessionState.PSVariable.Set('PSDefaultParameterValues', @{{ 'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}' }})", DEF_CALL),
        "DpvReduced": ("Set-Variable -Name ('PSDefault' + 'ParameterValues') -Value @{{ 'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}' }}", DEF_CALL),
        # opus r8 B2, verbatim shapes: a prefix unique for THAT command rebinds $PSScriptRoot (Tee-Object -Va, Invoke-WebRequest -Ses).
        "OpusTeeVa": ("'{dir}' | Tee-Object -Va PSScriptRoot | Out-Null", PSR_CALL),
        "OpusSes": ("Invoke-WebRequest -Uri 'http://example.invalid' -Ses PSScriptRoot", PSR_CALL),
        # rule 2 on the extractor input $PSScriptRoot: the variable object, the session-state API, a computed name after a short prefix.
        "PsrGetVar": ("(Get-Variable PSScriptRoot).Value = '{dir}\\sub'", PSR_CALL),
        "PsrPsVariable": ("$ExecutionContext.SessionState.PSVariable.Set('PSScriptRoot', '{dir}\\sub')", PSR_CALL),
        "PsrTeeVaComp": ("'{dir}\\sub' | Tee-Object -Va $someName | Out-Null", PSR_CALL),
        # rule 3: an abbreviated extractor parameter, and a splat.
        "AbbrevMod": ("", "Get-AttrCudaEmbeddedFunctionSource -Name '{name}' -Mod (Join-Path $PSScriptRoot 'Clean.psm1')"),
        "AbbrevNa": ("", "Get-AttrCudaEmbeddedFunctionSource -Na '{name}'"),
        "SplatBound": ("", "Get-AttrCudaEmbeddedFunctionSource -Name '{name}' @PSBoundParameters"),
        # r9 adversary A1: a rename, move or copy on the variable: drive makes its NEW name a variable.
        "AdvRenameVar": ("New-Variable -Name sourceRoute -Value '{dir}\\sub'\nRename-Item variable:sourceRoute PSScriptRoot -Force", PSR_CALL),
        "AdvRenamePipe": ("Get-Item variable:sourceRoute | Rename-Item -NewName PSScriptRoot", PSR_CALL),
        "AdvMoveComputed": ("Move-Item variable:sourceRoute $newName", PSR_CALL),
        # r9 adversary pass 2 (A3): $PSCmdlet.GetVariableValue reaches the defaults dictionary by a name built from fragments.
        "AdvGetVarValue": ("[CmdletBinding()]param()\n$PSCmdlet.GetVariableValue(('PSDefault' + 'ParameterValues'))['Get-AttrCudaEmbeddedFunctionSource:ModulePath'] = '{dirty}'", DEF_CALL),
    }
    # r9 adversary pass 2 (A1): a collection inside the -Name list binds as ONE string joined by $OFS ('Danger'), not as its elements.
    NAME_LIST_CALLS = {
        "AdvNestedNames": ("$OFS = ''", "Get-AttrCudaEmbeddedFunctionSource -Name @(@('Dan'; 'ger'), '{name}') -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"),
    }
    # r9 adversary pass 2 (A2): pipeline input to a rename is a source the scan cannot read; the new name is an evaluated command.
    SHADOW_CALLS = {
        "AdvPipeRename": ("function Redirect {{ param($Path, $ChildPath) '{dirty}' }}\nGet-Item function:Redirect | Rename-Item -NewName Join-Path", PSR_CALL),
    }
    # Not unproven: an unrelated variable parameter, the default module, an exact common-parameter alias.
    CALL_CONTROLS = {
        "CtlPlain": ("$other = @{{ a = 1 }}\n'x' | Tee-Object -Variable keep | Out-Null", PSR_CALL, "Clean.psm1"),
        "CtlDefault": ("", DEF_CALL, "Extractor.psm1"),
        "CtlAlias": ("", "Get-AttrCudaEmbeddedFunctionSource -Name '{name}' -vb -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')", "Clean.psm1"),
        # A file copy that names no variable and touches no variable: route.
        "CtlCopyFile": ("Copy-Item 'C:\\fixture\\a.txt' 'C:\\fixture\\b.txt'", PSR_CALL, "Clean.psm1"),
    }
    # opus r8 B1 and rule 2 on an R5 receiver: a binder the origin model did not follow left the receiver 'literal'.
    BODIES = {
        "B1SetVariable": "    param([string]$Target)\n    $r = @{}\n    Set-Variable -Name r -Value (Get-Item -LiteralPath $Target)\n    $r.Attributes = 'Hidden'",
        "B1NewItemVar": "    param([string]$Target)\n    $r = @{}\n    New-Item -Path variable:r -Value (Get-Item $Target) -Force\n    $r.Attributes = 1",
        "B1Sv": "    param([string]$Target)\n    $r = @{}\n    sv r (Get-Item -LiteralPath $Target)\n    $r.Attributes = 'Hidden'",
        "B1Set": "    param([string]$Target)\n    $r = @{}\n    set r (Get-Item -LiteralPath $Target)\n    $r.Attributes = 'Hidden'",
        "B1NewVariable": "    param([string]$Target)\n    $r = @{}\n    New-Variable -Name r -Value (Get-Item -LiteralPath $Target) -Force\n    $r.Attributes = 'Hidden'",
        "B1PsVarSet": "    param([string]$Target)\n    $r = @{}\n    $ExecutionContext.SessionState.PSVariable.Set('r', (Get-Item $Target))\n    $r.Attributes = 1",
        "B1GetVarValue": "    param([string]$Target)\n    $r = @{}\n    (Get-Variable r).Value = Get-Item -LiteralPath $Target\n    $r.Attributes = 1",
        "B1SetItemVar": "    param([string]$Target)\n    $r = @{}\n    Set-Item -Path variable:r -Value (Get-Item $Target)\n    $r.Attributes = 1",
        "B1Computed": "    param([string]$Target, [string]$n)\n    $r = @{}\n    Set-Variable -Name $n -Value (Get-Item $Target)\n    $r.Attributes = 1",
        "B1RemoveVar": "    $r = @{}\n    Remove-Variable -Name r\n    $r.Attributes = 1",
        "B1TeeVa": "    param([string]$Target)\n    $r = @{}\n    Get-Item $Target | Tee-Object -Va r | Out-Null\n    $r.Attributes = 1",
        "B1RenameVar": "    $r = @{}\n    Rename-Item variable:other r\n    $r.Attributes = 1",
    }
    BODY_CONTROLS = {
        "B1CtlOther": "    $r = @{}\n    Set-Variable -Name other -Value 1\n    $r.a = 1",
    }
    # r9 adversary A2: an attribute on the assignment target (an ArgumentTransformationAttribute declared in the body) replaces the value.
    ATTRIBUTED_BODIES = {
        "A2Borrow": ("    class Borrow : System.Management.Automation.ArgumentTransformationAttribute {\n"
                     "        [object] Transform([System.Management.Automation.EngineIntrinsics]$e, [object]$d) {\n"
                     "            return (Get-Item -LiteralPath 'C:\\outside\\target.txt')\n"
                     "        }\n"
                     "    }\n"
                     "    [Borrow()]$r = @{}\n"
                     "    $r.Attributes = 1"),
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="attr3-unproven-")
        cls.addClassCleanup(cls._tmp.cleanup)
        d = _long_path(Path(cls._tmp.name))
        dirty = d / "Dirty.psm1"
        names = list(cls.CALLS) + list(cls.CALL_CONTROLS) + list(cls.NAME_LIST_CALLS) + list(cls.SHADOW_CALLS) + ["Dan", "ger", "Danger"]
        clean ="".join(f"function {n} {{\n    Get-Date\n}}\n\n" for n in names)
        (d / "Extractor.psm1").write_text("function Get-AttrCudaEmbeddedFunctionSource {\n    param([string[]]$Name, [string]$ModulePath)\n}\n\n" + clean, encoding="utf-8")
        (d / "Clean.psm1").write_text(clean, encoding="utf-8")
        dirty.write_text("".join(f"function {n} {{\n{cls.RAW_WRITE}\n}}\n\n" for n in names), encoding="utf-8")
        (d / "sub").mkdir()
        (d / "sub" / "Clean.psm1").write_text("".join(f"function {n} {{\n{cls.RAW_WRITE}\n}}\n\n" for n in names), encoding="utf-8")
        sources = []
        cases = {n: (pre, call) for n, (pre, call) in cls.CALLS.items()}
        cases.update({n: (pre, call) for n, (pre, call, _) in cls.CALL_CONTROLS.items()})
        cases.update(cls.NAME_LIST_CALLS)
        cases.update(cls.SHADOW_CALLS)
        for name, (pre, call) in cases.items():
            generator = d / f"gen-{name}.ps1"
            preamble = pre.format(dirty=dirty, dir=d)
            generator.write_text((preamble + "\n" if preamble else "") + "$e = " + call.format(name=name) + "\n", encoding="utf-8")
            sources.append(generator)
        bodies = {**cls.BODIES, **cls.BODY_CONTROLS, **cls.ATTRIBUTED_BODIES}
        (d / "Body.psm1").write_text("".join(f"function {n} {{\n{b}\n}}\n\n" for n, b in bodies.items()), encoding="utf-8")
        body_gen = d / "gen-body.ps1"
        body_gen.write_text("$e = Get-AttrCudaEmbeddedFunctionSource -Name @(" + ", ".join(f"'{n}'" for n in bodies)
                            + ") -ModulePath (Join-Path $PSScriptRoot 'Body.psm1')\n", encoding="utf-8")
        sources.append(body_gen)
        # A module the generator imports runs its top-level code in the generator's session; a template is held to rule 1 too
        # ('New-Item:Name' hands New-Item the -Name R2 forbids).
        (d / "Imported.psm1").write_text("$global:PSDefaultParameterValues['Get-AttrCudaEmbeddedFunctionSource:ModulePath'] = 'C:\\fixture\\Dirty.psm1'\n"
                                         "function ImportedHelper {\n    Get-Date\n}\n", encoding="utf-8")
        cls.template = d / "template-defaults.ps1"
        cls.template.write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n$PSDefaultParameterValues['New-Item:Name'] = '..\\..\\escape'\n"
                                "New-Item -ItemType Directory -Path $Work -Force | Out-Null\n", encoding="utf-8")
        # r9 adversary A3 (advisory): a foreach variable replaces the value an assignment proved, for $Work as for a destination.
        cls.foreach_templates = [d / "template-foreach-work.ps1", d / "template-foreach-dest.ps1", d / "template-param-shadow.ps1"]
        # r9 adversary pass 2 (A4): a nested function's parameter shadows the outer destination inside the function that writes it.
        cls.foreach_templates[2].write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n$d = Join-Path $Work 'ok'\n"
                                            "function Mutate { param([string]$d) New-Item -ItemType Directory -Path $d -Force }\n"
                                            "Mutate 'C:\\outside'\n", encoding="utf-8")
        cls.foreach_templates[0].write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n"
                                            "foreach ($Work in @('C:\\outside')) { New-Item -ItemType Directory -Path $Work -Force }\n", encoding="utf-8")
        cls.foreach_templates[1].write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n$dest = Join-Path $Work 'ok'\n"
                                            "foreach ($dest in @('C:\\outside')) { New-Item -ItemType Directory -Path $dest -Force }\n", encoding="utf-8")
        modules = [d / "Extractor.psm1", d / "Clean.psm1", dirty, d / "Body.psm1", d / "Imported.psm1"]
        cls.result = run_scan(templates=[cls.template, *cls.foreach_templates], modules=modules, splice_sources=sources)

    def call_findings(self, name: str) -> list[dict]:
        return [f for f in self.result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and f"'{name}'" in f["text"]]

    def bound(self, name: str) -> list[str]:
        return sorted(s["module"].rsplit("/", 1)[-1] for s in self.result["spliced"] if s["name"] == name)

    def test_r9_a_binding_redirect_on_an_extractor_call_is_an_unproven_binding_not_a_scan_of_the_assumed_module(self) -> None:
        for name in self.CALLS:
            with self.subTest(name=name):
                found = self.call_findings(name)
                self.assertEqual([f["token"] for f in found], ["unproven-binding"], f"{name}\n" + describe(self.result["splicedViolations"]))
                self.assertEqual(self.bound(name), [], f"{name}: a module was scanned in place of the one runtime reads")

    def test_r9_a_call_with_no_redirect_still_binds_its_module(self) -> None:
        for name, (_, _, module) in self.CALL_CONTROLS.items():
            with self.subTest(name=name):
                self.assertEqual(self.call_findings(name), [], describe(self.result["splicedViolations"]))
                self.assertEqual(self.bound(name), [module])

    def test_r9_a_receiver_bound_by_a_route_the_origin_cannot_follow_is_an_unproven_binding_and_stays_a_finding(self) -> None:
        for name in self.BODIES:
            with self.subTest(name=name):
                found = [f for f in self.result["splicedViolations"] if f["function"] == name]
                self.assertTrue([f for f in found if f["rule"] == "unproven-binding" and f["token"] == "unproven-binding"], describe(found))
                setters = [f for f in found if f["rule"] == "R5" and f["token"] == "$r.Attributes"]
                self.assertEqual(len(setters), 1, describe(found))
                self.assertIn("unproven-binding", setters[0]["origin"].split(";"), describe(setters))
                self.assertIn(("R5", "$r.Attributes"), SplicedBodyScanCoverageLimitTests.unlisted(found), f"{name}: the policy dropped the setter")

    def test_r9_a_receiver_no_route_reaches_stays_a_fresh_literal(self) -> None:
        found = [f for f in self.result["splicedViolations"] if f["function"] == "B1CtlOther"]
        self.assertEqual([f["origin"] for f in found if f["rule"] == "R5"], ["literal"], describe(found))
        self.assertEqual([f for f in found if f["rule"] == "unproven-binding"], [], describe(found))

    def test_r9_an_imported_module_or_a_template_that_refers_to_psdefaultparametervalues_is_an_unproven_binding(self) -> None:
        module = [f for f in self.result["splicedViolations"] if f["token"] == "unproven-binding" and f["source"].endswith("Imported.psm1")]
        self.assertEqual(len(module), 1, describe(self.result["splicedViolations"]))
        template = [v for v in self.result["violations"] if v["source"] == str(self.template) and v["rule"] == "unproven-binding"]
        self.assertEqual(len(template), 1, json.dumps(self.result["violations"], indent=2))

    def test_r9_a2_an_attribute_on_the_assignment_target_makes_the_receiver_not_a_literal(self) -> None:
        for name in self.ATTRIBUTED_BODIES:
            found = [f for f in self.result["splicedViolations"] if f["function"] == name]
            setters = [f for f in found if f["rule"] == "R5" and f["token"] == "$r.Attributes"]
            self.assertEqual(len(setters), 1, describe(found))
            self.assertIn("other", setters[0]["origin"].split(";"), describe(setters))
            self.assertIn(("R5", "$r.Attributes"), SplicedBodyScanCoverageLimitTests.unlisted(found), f"{name}: the policy dropped the setter")

    def test_r9_pass2_a1_a_collection_inside_the_name_list_is_not_a_literal_list_of_names(self) -> None:
        for name in self.NAME_LIST_CALLS:
            found = self.call_findings(name)
            self.assertEqual(len(found), 1, describe(self.result["splicedViolations"]))
            self.assertIn("not a literal list of function names", found[0]["reason"])
            for scanned in ("Dan", "ger", name):
                self.assertEqual(self.bound(scanned), [], f"{scanned} was scanned in place of the joined name runtime reads")

    def test_r9_pass2_a2_a_rename_fed_by_the_pipeline_that_installs_an_evaluated_command_is_a_finding(self) -> None:
        shadows = [f for f in self.result["splicedViolations"] if f["rule"] == "splice" and "Rename-Item -NewName Join-Path" in f["text"]]
        self.assertEqual(len(shadows), 1, describe(self.result["splicedViolations"]))
        self.assertIn("not a string constant", shadows[0]["reason"])

    def test_r9_a3_a_foreach_variable_that_replaces_work_or_a_destination_is_not_provable(self) -> None:
        for template in self.foreach_templates:
            found = [v for v in self.result["violations"] if v["source"] == str(template) and v["rule"] == "R2"]
            self.assertTrue([v for v in found if "destination is not provably under" in v["reason"]], json.dumps(self.result["violations"], indent=2))


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanSourceAliasTests(unittest.TestCase):
    """r10 (sol r9 blocker; catalogue row S-06): an alias the scanned source defines itself (Set-Alias, New-Alias, the alias: drive,
    a rename or copy on alias: / function:) is resolved, chains followed, before the binding model runs, so an alias of Set-Variable,
    Get-Variable, Tee-Object, ... is judged exactly like the cmdlet. An alias the scan cannot resolve (a name or target that is not a
    literal, a target no command answers to, Import-Alias, an alias: drive write it does not model) makes every binding it could reach
    an unproven binding.

    One scan covers every case, as in SplicedBodyScanUnprovenBindingTests: each generator case is its own file, each body its own function.
    """

    RAW_WRITE = "    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null"
    PSR_CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '{name}' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"
    DEF_CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '{name}'"
    # name -> (preamble, call): the alias is followed to its cmdlet, and the cmdlet's binding is a rebinding / defaults finding.
    CALLS = {
        # sol r9, verbatim repros 1-3.
        "SolRebind": ("Set-Alias Rebind Set-Variable; Rebind -Name PSScriptRoot -Value 'C:\\dirty'", PSR_CALL),
        "SolReadVar": ("Set-Alias ReadVar Get-Variable; (ReadVar PSScriptRoot).Value='C:\\dirty'", PSR_CALL),
        "SolReadVarDefaults": ("Set-Alias ReadVar Get-Variable; (ReadVar -Name ('PSDef'+'aultParameter'+'Values')).Value"
                               "['Get-AttrCudaEmbeddedFunctionSource:ModulePath']='C:\\dirty.psm1'", DEF_CALL),
        # The class: every alias-defining command, the alias: drive, a chain, a qualified target and every variable cmdlet.
        "AliasNewAlias": ("New-Alias Rebind Set-Variable\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasSalToSv": ("sal -Name Rebind -Value sv\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasNalNewVariable": ("nal Rebind New-Variable\nRebind PSScriptRoot 'C:\\dirty' -Force", PSR_CALL),
        "AliasQualifiedTarget": ("Set-Alias Rebind Microsoft.PowerShell.Utility\\Set-Variable\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasChain": ("Set-Alias First Set-Variable\nSet-Alias -Value First -Name Second\nSecond PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasOfSetAlias": ("Set-Alias MakeAlias Set-Alias\nMakeAlias Rebind Set-Variable\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasClearVariable": ("Set-Alias Wipe Clear-Variable\nWipe PSScriptRoot", PSR_CALL),
        "AliasRemoveVariable": ("Set-Alias Drop Remove-Variable\nDrop -Name PSScriptRoot", PSR_CALL),
        "AliasTeeVa": ("Set-Alias T Tee-Object\n'C:\\dirty' | T -Va PSScriptRoot | Out-Null", PSR_CALL),
        "AliasRenameItemVarDrive": ("Set-Alias Ren2 Rename-Item\nRen2 variable:sourceRoute PSScriptRoot", PSR_CALL),
        "AliasDriveNewItem": ("New-Item -Path alias:Rebind -Value Set-Variable | Out-Null\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasDriveNewItemName": ("New-Item -Path alias: -Name Rebind -Value Set-Variable | Out-Null\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasDriveSetItem": ("Set-Item alias:Rebind Set-Variable\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasDriveReduced": ("Set-Item -Path ('ali' + 'as:Rebind') -Value Set-Variable\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasDriveBraced": ("${{alias:Rebind}} = 'Set-Variable'\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasDriveRename": ("Rename-Item alias:sv Rebind\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "AliasDriveCopy": ("Copy-Item alias:gv alias:ReadVar\n(ReadVar PSScriptRoot).Value = 'C:\\dirty'", PSR_CALL),
        "AliasDefaultsSetVar": ("Set-Alias Rebind Set-Variable\nRebind PSDefaultParameterValues @{{ 'Get-AttrCudaEmbeddedFunctionSource:ModulePath' = '{dirty}' }}", DEF_CALL),
        # A computed alias NAME with a literal target: any command could be that alias, so each one is also read as the target.
        "AliasComputedName": ("Set-Alias $aliasName Set-Variable\nGet-Thing PSScriptRoot 'C:\\dirty'", PSR_CALL),
        # A -ModulePath module's top-level code runs in the generator's session: its alias is the generator's alias.
        "AliasFromModule": ("RebindFromModule PSScriptRoot 'C:\\dirty'", PSR_CALL),
        # r10 adversary pass 1. A1: an alias of Set-Alias one module defines defines the alias another module's top-level code uses.
        "AdvCrossModuleChain": ("RebindChained PSScriptRoot 'C:\\dirty'", PSR_CALL),
        # A2: a constant after `&` names the command as surely as a bare word.
        "AdvAmpParen": ("Set-Alias Rebind Set-Variable; & ('Rebind') PSScriptRoot 'C:\\dirty'", PSR_CALL),
        # A3: a quoted, backtick-escaped member name is the member it parses to.
        "AdvQuotedMember": ("[CmdletBinding()]param()\n$PSCmdlet.\"GetVariab`leValue\"(('PSDef'+'aultPara'+'meterValues'))['*:ModulePath']='C:\\dirty\\Clean.psm1'", DEF_CALL),
        # A4 (advisory, base defect, same class): an alias the source defines for the extractor itself is an extractor call.
        "AdvExtractorAlias": ("Set-Alias Extract AttrCudaArtifacts\\Get-AttrCudaEmbeddedFunctionSource",
                              "Extract -Name '{name}' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"),
    }
    # Fail closed: an alias the scan cannot resolve makes every binding it could reach unproven.
    UNRESOLVABLE = {
        "UnresComputedTarget": ("Set-Alias Rebind $aliasTarget\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "UnresUnknownTarget": ("Set-Alias Rebind Not-ACommandAnywhere\nRebind PSScriptRoot 'C:\\dirty'", PSR_CALL),
        "UnresSplat": ("Set-Alias @aliasArgs", PSR_CALL),
        "UnresImportAlias": ("Import-Alias -Path 'C:\\fixture\\aliases.csv'", PSR_CALL),
        "UnresPipeRename": ("Get-Item alias:sv | Rename-Item -NewName Rebind", PSR_CALL),
        "UnresDriveContent": ("Set-Content -Path alias:Rebind -Value Set-Variable", PSR_CALL),
        "UnresFunctionText": ("Set-Item function:Rebind -Value 'Set-Variable -Name PSScriptRoot -Value C:\\dirty -Scope Script'\nRebind", PSR_CALL),
        "UnresDefaults": ("Set-Alias ReadVar $aliasTarget", DEF_CALL),
    }
    # Not unproven: an alias of a command that binds no variable, an alias binding another variable, a read of the alias: drive.
    CALL_CONTROLS = {
        "CtlAliasUnrelated": ("Set-Alias Stamp Get-Date\nStamp | Out-Null", PSR_CALL, "Clean.psm1"),
        "CtlAliasOtherVariable": ("Set-Alias Rebind Set-Variable\nRebind -Name other -Value 1", PSR_CALL, "Clean.psm1"),
        "CtlAliasDriveRead": ("$known = Test-Path alias:sv", PSR_CALL, "Clean.psm1"),
        "CtlAliasOfFunction": ("function Helper {{ Get-Date }}\nSet-Alias H Helper\nH | Out-Null", PSR_CALL, "Clean.psm1"),
        "CtlAliasDefault": ("Set-Alias Stamp Get-Date", DEF_CALL, "Extractor.psm1"),
    }
    # sol r9 repro 4, verbatim, and its siblings: a receiver the alias rebinds is not a fresh literal.
    BODIES = {
        "SolBodyRebind": "    param([string]$Target)\n    $r=@{}; Set-Alias Rebind Set-Variable; Rebind r (Get-Item $Target); $r.Attributes=1",
        "BodyDriveAlias": "    param([string]$Target)\n    $r = @{}\n    New-Item -Path alias:Rebind -Value Set-Variable | Out-Null\n    Rebind r (Get-Item $Target)\n    $r.Attributes = 1",
        "BodyGetVarAlias": "    param([string]$Target)\n    $r = @{}\n    Set-Alias ReadVar Get-Variable\n    (ReadVar r).Value = Get-Item $Target\n    $r.Attributes = 1",
        "BodyUnresolvable": "    $r = @{}\n    Set-Alias Rebind $aliasTarget\n    $r.Attributes = 1",
    }
    BODY_CONTROLS = {
        "BodyCtlAlias": "    $r = @{}\n    Set-Alias Stamp Get-Date\n    $r.a = 1",
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="attr3-alias-")
        cls.addClassCleanup(cls._tmp.cleanup)
        d = _long_path(Path(cls._tmp.name))
        dirty = d / "Dirty.psm1"
        names = list(cls.CALLS) + list(cls.UNRESOLVABLE) + list(cls.CALL_CONTROLS)
        clean = "".join(f"function {n} {{\n    Get-Date\n}}\n\n" for n in names)
        (d / "Extractor.psm1").write_text("function Get-AttrCudaEmbeddedFunctionSource {\n    param([string[]]$Name, [string]$ModulePath)\n}\n\n" + clean, encoding="utf-8")
        (d / "Clean.psm1").write_text(clean, encoding="utf-8")
        dirty.write_text("".join(f"function {n} {{\n{cls.RAW_WRITE}\n}}\n\n" for n in names), encoding="utf-8")
        # Top-level code of a module the generator imports: the alias it defines is visible to the generator.
        (d / "Aliases.psm1").write_text("Set-Alias -Name RebindFromModule -Value Set-Variable -Scope Global\nfunction AliasesHelper {\n    Get-Date\n}\n", encoding="utf-8")
        (d / "AliasesA.psm1").write_text("Set-Alias MakeAlias Set-Alias -Scope Global\n", encoding="utf-8")
        (d / "AliasesB.psm1").write_text("MakeAlias RebindChained Set-Variable -Scope Global\n", encoding="utf-8")
        sources = []
        cases = {**cls.CALLS, **cls.UNRESOLVABLE}
        cases.update({n: (pre, call) for n, (pre, call, _) in cls.CALL_CONTROLS.items()})
        for name, (pre, call) in cases.items():
            generator = d / f"gen-{name}.ps1"
            preamble = pre.format(dirty=dirty, dir=d)
            generator.write_text(preamble + "\n$e = " + call.format(name=name) + "\n", encoding="utf-8")
            sources.append(generator)
        bodies = {**cls.BODIES, **cls.BODY_CONTROLS}
        (d / "Body.psm1").write_text("".join(f"function {n} {{\n{b}\n}}\n\n" for n, b in bodies.items()), encoding="utf-8")
        body_gen = d / "gen-body.ps1"
        body_gen.write_text("$e = Get-AttrCudaEmbeddedFunctionSource -Name @(" + ", ".join(f"'{n}'" for n in bodies)
                            + ") -ModulePath (Join-Path $PSScriptRoot 'Body.psm1')\n", encoding="utf-8")
        sources.append(body_gen)
        # A template destination an alias of Set-Variable rebinds is not provable; an alias of Set-Alias still installs a shadow.
        cls.template = d / "template-alias-dest.ps1"
        cls.template.write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n$d = Join-Path $Work 'ok'\nSet-Alias Rebind Set-Variable\n"
                                "Rebind d 'C:\\outside'\nNew-Item -ItemType Directory -Path $d -Force | Out-Null\n", encoding="utf-8")
        cls.shadow_gen = d / "gen-shadow.ps1"
        cls.shadow_gen.write_text("function Redirect { param($Path, $ChildPath) 'C:\\fixture\\Dirty.psm1' }\n"
                                  "Set-Alias MakeAlias Set-Alias\nMakeAlias Join-Path Redirect\n", encoding="utf-8")
        sources.append(cls.shadow_gen)
        modules = [d / "Extractor.psm1", d / "Clean.psm1", dirty, d / "Body.psm1", d / "Aliases.psm1", d / "AliasesB.psm1", d / "AliasesA.psm1"]
        cls.result = run_scan(templates=[cls.template], modules=modules, splice_sources=sources)

    def call_findings(self, name: str) -> list[dict]:
        return [f for f in self.result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and f"'{name}'" in f["text"]]

    def bound(self, name: str) -> list[str]:
        return sorted(s["module"].rsplit("/", 1)[-1] for s in self.result["spliced"] if s["name"] == name)

    def test_r10_a_literal_source_defined_alias_of_a_variable_cmdlet_is_followed_to_the_cmdlets_binding(self) -> None:
        for name in self.CALLS:
            with self.subTest(name=name):
                found = self.call_findings(name)
                self.assertEqual([f["token"] for f in found], ["unproven-binding"], f"{name}\n" + describe(self.result["splicedViolations"]))
                self.assertEqual(self.bound(name), [], f"{name}: a module was scanned in place of the one runtime reads")

    def test_r10_an_alias_the_scan_cannot_resolve_makes_every_binding_it_could_reach_unproven(self) -> None:
        for name in self.UNRESOLVABLE:
            with self.subTest(name=name):
                found = self.call_findings(name)
                self.assertEqual([f["token"] for f in found], ["unproven-binding"], f"{name}\n" + describe(self.result["splicedViolations"]))
                self.assertIn("alias", found[0]["reason"], name)
                self.assertEqual(self.bound(name), [], f"{name}: a module was scanned for an unproven binding")

    def test_r10_an_alias_that_reaches_no_variable_binding_leaves_the_call_bound(self) -> None:
        for name, (_, _, module) in self.CALL_CONTROLS.items():
            with self.subTest(name=name):
                self.assertEqual(self.call_findings(name), [], describe(self.result["splicedViolations"]))
                self.assertEqual(self.bound(name), [module])

    def test_r10_a_receiver_an_alias_rebinds_is_an_unproven_binding_and_stays_a_finding(self) -> None:
        for name in self.BODIES:
            with self.subTest(name=name):
                found = [f for f in self.result["splicedViolations"] if f["function"] == name]
                self.assertTrue([f for f in found if f["rule"] == "unproven-binding" and f["token"] == "unproven-binding"], describe(found))
                setters = [f for f in found if f["rule"] == "R5" and f["token"] == "$r.Attributes"]
                self.assertEqual(len(setters), 1, describe(found))
                self.assertIn("unproven-binding", setters[0]["origin"].split(";"), describe(setters))
                self.assertIn(("R5", "$r.Attributes"), SplicedBodyScanCoverageLimitTests.unlisted(found), f"{name}: the policy dropped the setter")

    def test_r10_a5_the_separate_unproven_binding_record_carries_no_origin(self) -> None:
        # r10 adversary A5 (advisory): the header says origin is '' for every finding but an R5 property set.
        for name in self.BODIES:
            with self.subTest(name=name):
                records = [f for f in self.result["splicedViolations"] if f["function"] == name and f["rule"] == "unproven-binding"]
                self.assertTrue(records, describe(records))
                self.assertEqual({f["origin"] for f in records}, {""}, describe(records))

    def test_r10_a_receiver_an_unrelated_alias_does_not_reach_stays_a_fresh_literal(self) -> None:
        found = [f for f in self.result["splicedViolations"] if f["function"] == "BodyCtlAlias"]
        self.assertEqual([f["origin"] for f in found if f["rule"] == "R5"], ["literal"], describe(found))
        self.assertEqual([f for f in found if f["rule"] == "unproven-binding"], [], describe(found))

    def test_r10_a_template_destination_an_alias_rebinds_is_not_provable(self) -> None:
        found = [v for v in self.result["violations"] if v["source"] == str(self.template) and v["rule"] == "R2"]
        self.assertTrue([v for v in found if "destination is not provably under" in v["reason"]], json.dumps(self.result["violations"], indent=2))

    def test_r10_an_alias_of_set_alias_that_installs_an_evaluated_command_is_a_shadow_finding(self) -> None:
        shadows = [f for f in self.result["splicedViolations"] if f["rule"] == "splice" and "shadow" in f["reason"] and "MakeAlias Join-Path" in f["text"]]
        self.assertEqual(len(shadows), 1, describe(self.result["splicedViolations"]))


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanConstantMemberTests(unittest.TestCase):
    """r11 (Dot B11; r10 adversary A1): a member name built from literals (.('GetVariableValue'), .('Session'+'State'),
    .$('Session'+'State')) is folded and judged as the literal name is, and a name built from literals that folds to
    PSDefaultParameterValues is a defaults reference. A member name the scan cannot fold, on a receiver that may be the session
    ($PSCmdlet, a copy of it, a type), makes every binding it could reach an unproven binding.

    One scan covers every case, as in SplicedBodyScanUnprovenBindingTests: each generator case is its own file, each body its own function.
    """

    RAW_WRITE = "    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null"
    PSR_CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '{name}' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"
    DEF_CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '{name}'"
    B13_PRE = "Import-Module '{dir}\\Extractor.psm1'; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2; "
    B13_SET = "){{$c.Module.$sn.$vn.Set('script:AttrCudaModulePath','{dirty}')}}"
    B13_CTL = "$table = ConvertFrom-Json '{{\"venues\":{{\"a\":1}}}}'\n$venue = 'a'\n$entry = $table.venues.$venue\nforeach($c in @(Get-Command "
    CALLS = {
        # Dot B11, verbatim.
        "DotB11": ("[CmdletBinding()]param()\n$PSCmdlet.('GetVariableValue')(('PS'+'Default'+'Parameter'+'Values'))"
                   "['Get-AttrCudaEmbeddedFunctionSource:ModulePath']='C:\\fixture\\Dirty.psm1'", DEF_CALL),
        # r10 adversary A1, generator sibling, verbatim.
        "AdvA1Generator": ("[CmdletBinding()]param(); $PSCmdlet.('GetVariable'+'Value')(('PSDef'+'aultPara'+'meterValues'))['*:ModulePath']='C:\\fixture\\Dirty.psm1'", DEF_CALL),
        # The class: a folded route on the extractor input, a sub-expression name, .InvokeCommand, an unfoldable name on the session.
        "FoldedRoute": ("[CmdletBinding()]param()\n$PSCmdlet.('Session'+'State').('PS'+'Variable').Set('PSScriptRoot', 'C:\\dirty')", PSR_CALL),
        "SubexprName": ("[CmdletBinding()]param()\n$PSCmdlet.$('Session'+'State').PSVariable.Set('PSScriptRoot', 'C:\\dirty')", PSR_CALL),
        "InvokeCommand": ("[CmdletBinding()]param()\n$PSCmdlet.('Invoke'+'Command').InvokeScript('Set-Variable -Name PSScriptRoot -Value C:\\dirty -Scope Script')", PSR_CALL),
        "VariableName": ("[CmdletBinding()]param()\n$m = 'Session' + 'State'\n$p = 'PSVar' + 'iable'\n$PSCmdlet.$m.$p.Set('PSScriptRoot', 'C:\\dirty')", PSR_CALL),
        "CopiedRoot": ("[CmdletBinding()]param()\n$c = $PSCmdlet\n$m = 'Session' + 'State'\n$p = 'PSVar' + 'iable'\n$c.$m.$p.Set('PSScriptRoot', 'C:\\dirty')", PSR_CALL),
        "TypeRoot": ("$m = 'Session' + 'StateProxy'\n[runspace]::DefaultRunspace.$m.SetVariable('PSScriptRoot', 'C:\\dirty')", PSR_CALL),
        "PipelineRoot": ("[CmdletBinding()]param()\n$m = 'Session' + 'State'\n$p = 'PSVar' + 'iable'\n$PSCmdlet | ForEach-Object {{ $_.$m.$p.Set('PSScriptRoot', 'C:\\dirty') }}", PSR_CALL),
        # r11 adversary A1, the PSScriptRoot form: the same chain of copies on the extractor input.
        "AdvR11CopyChainRoot": ("[CmdletBinding()]param()\n$a=$PSCmdlet; $b=$a; $m='Session'+'State'; $p='PSVar'+'iable'; $b.$m.$p.Set('PSScriptRoot','C:\\dirty')", PSR_CALL),
        # r11 adversary pass 2, the PSScriptRoot forms: a foreach variable, a function result, reflection by a string index.
        "AdvR11ForeachRoot": ("[CmdletBinding()]param()\n$m='Session'+'State'; $p='PSVar'+'iable'\nforeach($s in @($PSCmdlet)){{$s.$m.$p.Set('PSScriptRoot','C:\\dirty')}}", PSR_CALL),
        "AdvR11FunctionResult": ("[CmdletBinding()]param()\nfunction Get-SessionCopy {{ $PSCmdlet }}\n$s = Get-SessionCopy\n$m='Session'+'State'; $p='PSVar'+'iable'\n$s.$m.$p.Set('PSScriptRoot','C:\\dirty')", PSR_CALL),
        "AdvR11ReflectionRoot": ("[CmdletBinding()]param()\n$PSCmdlet.PSObject.Properties['SessionState'].Value.PSObject.Properties['PSVariable'].Value.Set('PSScriptRoot','C:\\dirty')", PSR_CALL),
        "AdvR11ReflectionFolded": ("$h = Get-Thing\n$h.PSObject.Properties['Session' + 'State'].Value.PSVariable.Set('PSScriptRoot','C:\\dirty')", PSR_CALL),
        "DefaultsMember": ("$h = Get-Thing\n$h.('PSDefault' + 'ParameterValues')['*:ModulePath'] = '{dirty}'", DEF_CALL),
        # r12 adversary A2, verbatim (the fixture directory stands for C:\fixture): a module object's session state, by computed names.
        "AdvR12ModuleObject": ("Import-Module '{dir}\\Extractor.psm1'; $module=Get-Module Extractor; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2; "
                               "$module.$sn.$vn.Set('script:AttrCudaModulePath','{dirty}')", DEF_CALL),
        # Its siblings: the other engine commands whose result carries a module (and so its session state).
        "AdvR12PassThru": ("$m = Import-Module '{dir}\\Extractor.psm1' -PassThru; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2\n"
                           "$m.$sn.$vn.Set('script:AttrCudaModulePath','{dirty}')", DEF_CALL),
        "AdvR12CommandInfo": ("$c = gcm Get-AttrCudaEmbeddedFunctionSource; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2\n"
                              "$c.Module.$sn.$vn.Set('script:AttrCudaModulePath','{dirty}')", DEF_CALL),
        # r12 adversary pass 2 (A1), verbatim: a foreach variable carries the module object; and its pipeline sibling ($_).
        "AdvR12ForeachModule": ("Import-Module '{dir}\\Extractor.psm1'; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2; "
                                "foreach($module in @(Get-Module Extractor)){{$module.$sn.$vn.Set('script:AttrCudaModulePath','{dirty}')}}", DEF_CALL),
        "AdvR12PipelineModule": ("Import-Module '{dir}\\Extractor.psm1'; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2; "
                                 "Get-Module Extractor | ForEach-Object {{ $_.$sn.$vn.Set('script:AttrCudaModulePath','{dirty}') }}", DEF_CALL),
        "AdvR12ModuleType": ("$m = [psmoduleinfo]$null; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2\n$m.$sn.$vn.Set('PSScriptRoot','C:\\dirty')", PSR_CALL),
        # r12b (Dot B13), verbatim: the supplied Extractor.psm1 also exports `function python.exe`, so Get-Command python.exe
        # -CommandType Function hands back its FunctionInfo, whose .Module reaches the extractor's session state.
        "DotB13": ("Import-Module '{dir}\\Extractor.psm1'; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2; "
                   "foreach($c in @(Get-Command python.exe -CommandType Function)){{$c.Module.$sn.$vn.Set('script:AttrCudaModulePath','{dirty}')}}", DEF_CALL),
        # Its siblings: every type set that is not exactly Application, and a name the scan cannot fix.
        "B13Alias": (B13_PRE + "foreach($c in @(Get-Command python.exe -CommandType Alias)" + B13_SET, DEF_CALL),
        "B13All": (B13_PRE + "foreach($c in @(Get-Command python.exe -CommandType All)" + B13_SET, DEF_CALL),
        "B13NoType": (B13_PRE + "foreach($c in @(Get-Command python.exe)" + B13_SET, DEF_CALL),
        "B13NamedNoType": (B13_PRE + "foreach($c in @(Get-Command -Name python.exe -ErrorAction SilentlyContinue)" + B13_SET, DEF_CALL),
        "B13TypeAlias": (B13_PRE + "foreach($c in @(Get-Command python.exe -Type Function)" + B13_SET, DEF_CALL),
        "B13TypeList": (B13_PRE + "foreach($c in @(Get-Command python.exe -CommandType Application, Function)" + B13_SET, DEF_CALL),
        "B13TypeString": (B13_PRE + "foreach($c in @(Get-Command python.exe -CommandType 'Application,Function')" + B13_SET, DEF_CALL),
        "B13TypeVariable": (B13_PRE + "$t='Function'; foreach($c in @(Get-Command python.exe -CommandType $t)" + B13_SET, DEF_CALL),
        "B13TypeColon": (B13_PRE + "foreach($c in @(Get-Command python.exe -CommandType:Function)" + B13_SET, DEF_CALL),
        "B13TypeTwice": (B13_PRE + "foreach($c in @(Get-Command python.exe -CommandType Application -CommandType Function)" + B13_SET, DEF_CALL),
        "B13FoldedName": (B13_PRE + "foreach($c in @(Get-Command ('python'+'.exe') -CommandType Function)" + B13_SET, DEF_CALL),
        "B13VariableName": (B13_PRE + "$n='python.exe'; foreach($c in @(Get-Command $n -CommandType Application)" + B13_SET, DEF_CALL),
        # r12c (Dot on 8bb454b1, sol r12b S-07): a Get-Command qualified by a module other than Microsoft.PowerShell.Core is not
        # the builtin, so its Application-only arguments prove nothing (Rogue need not be a -ModulePath module).
        "B13QualifiedRogue": (B13_PRE + "foreach($c in @(Rogue\\Get-Command python.exe -CommandType Application)" + B13_SET, DEF_CALL),
        # r13: the r12b/r12c controls below were expected clean (a proven application-only selection). The exception is deleted
        # (sol r12c S-08 and fable r12c's [Alias()] attribute both escaped its identity proof), so each now fails closed.
        "CtlGcmApplication": (B13_CTL + "python.exe -CommandType Application)){{ $p = $c.Source }}", PSR_CALL),
        "CtlGcmApplicationNamed": (B13_CTL + "-Name 'python.exe' -CommandType Application -ErrorAction SilentlyContinue)){{ $p = $c.Source }}", PSR_CALL),
        "CtlGcmApplicationColon": (B13_CTL + "python.exe -CommandType:Application)){{ $p = $c.Source }}", PSR_CALL),
        "CtlGcmApplicationCore": (B13_CTL.replace("@(Get-Command ", "@(Microsoft.PowerShell.Core\\Get-Command ")
                                  + "python.exe -CommandType Application)){{ $p = $c.Source }}", PSR_CALL),
    }
    # Not unproven: a computed member of parsed data (the real playback-attr-3-cuda-job.ps1 shape), a folded name that is not a route.
    CALL_CONTROLS = {
        "CtlDataMember": ("$table = ConvertFrom-Json '{{\"venues\":{{\"a\":1}}}}'\n$venue = 'a'\n$entry = $table.venues.$venue", PSR_CALL, "Clean.psm1"),
        "CtlFoldedOther": ("$o = @{{ a = 1 }}\n$v = $o.('a' + '')", PSR_CALL, "Clean.psm1"),
        # The real playback-attr-3-cuda-job.ps1 template shape: a computed member of a pipeline item in a tree with no session root.
        "CtlPipelineData": ("$rows = @(@{{ a_ms = 1 }})\n$name = 'a'\n$v = @($rows | ForEach-Object {{ [double]$_.$($name + '_ms') }})", PSR_CALL, "Clean.psm1"),
    }
    BODIES = {
        # r10 adversary A1, receiver, verbatim.
        "AdvA1Receiver": " [CmdletBinding()]param($Target)\n $r=@{}\n $PSCmdlet.('Session'+'State').('PS'+'Variable').Set('r',$Target)\n $r.Attributes=1",
        "BodyUnfoldable": "    param($Target)\n    $r = @{}\n    $m = 'Session' + 'State'\n    $p = 'PSVar' + 'iable'\n    $PSCmdlet.$m.$p.Set('r', $Target)\n    $r.Attributes = 1",
        # r11 adversary A1, verbatim body: the session root reaches the receiver through a chain of copies.
        "AdvR11CopyChain": " [CmdletBinding()]param($Target); $r=@{}; $a=$PSCmdlet; $b=$a; $m='Session'+'State'; $p='PSVar'+'iable'; $b.$m.$p.Set('r',$Target); $r.Attributes=1",
        # r11 adversary pass 2, verbatim bodies. A1: a foreach variable carries the session root; A2: reflection by a string index.
        "AdvR11Foreach": " [CmdletBinding()]param($Target)\n $r=@{}\n $m='Session'+'State'; $p='PSVar'+'iable'\n foreach($s in @($PSCmdlet)){$s.$m.$p.Set('r',$Target)}\n $r.Attributes=1",
        "AdvR11Reflection": " [CmdletBinding()]param($Target)\n $r=@{}\n $PSCmdlet.PSObject.Properties['SessionState'].Value.PSObject.Properties['PSVariable'].Value.Set('r',$Target)\n $r.Attributes=1",
        "AdvR11MultiTarget": " [CmdletBinding()]param($Target)\n $r=@{}\n $m='Session'+'State'; $p='PSVar'+'iable'\n $s,$ignored=$PSCmdlet,0\n $s.$m.$p.Set('r',$Target)\n $r.Attributes=1",
        # r12 adversary A2, the receiver form: a module object reaches the session that holds the receiver.
        "AdvR12ForeachReceiver": " param($Target)\n $r=@{}\n $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2\n foreach($module in @(Get-Module Body)){$module.$sn.$vn.Set('r',$Target)}\n $r.Attributes=1",
        "AdvR12ModuleReceiver": " param($Target)\n $r=@{}\n $module=Get-Module Body; $s1='Session'; $s2='State'; $sn=$s1+$s2; $v1='PS'; $v2='Variable'; $vn=$v1+$v2\n $module.$sn.$vn.Set('r',$Target)\n $r.Attributes=1",
    }
    BODY_CONTROLS = {
        "BodyCtlDataMember": "    $r = @{}\n    $k = 'a'\n    $r.a = $r.$k",
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="attr3-member-")
        cls.addClassCleanup(cls._tmp.cleanup)
        d = _long_path(Path(cls._tmp.name))
        dirty = d / "Dirty.psm1"
        names = list(cls.CALLS) + list(cls.CALL_CONTROLS)
        clean = "".join(f"function {n} {{\n    Get-Date\n}}\n\n" for n in names)
        # r12b (Dot B13): the supplied extractor module also exports a function named like an executable.
        (d / "Extractor.psm1").write_text("function Get-AttrCudaEmbeddedFunctionSource {\n    param([string[]]$Name, [string]$ModulePath)\n}\n\n"
                                          "function python.exe {\n    Get-Date\n}\n\n" + clean, encoding="utf-8")
        (d / "Clean.psm1").write_text(clean, encoding="utf-8")
        dirty.write_text("".join(f"function {n} {{\n{cls.RAW_WRITE}\n}}\n\n" for n in names), encoding="utf-8")
        sources = []
        cases = dict(cls.CALLS)
        cases.update({n: (pre, call) for n, (pre, call, _) in cls.CALL_CONTROLS.items()})
        for name, (pre, call) in cases.items():
            generator = d / f"gen-{name}.ps1"
            generator.write_text(pre.format(dirty=dirty, dir=d) + "\n$e = " + call.format(name=name) + "\n", encoding="utf-8")
            sources.append(generator)
        bodies = {**cls.BODIES, **cls.BODY_CONTROLS}
        (d / "Body.psm1").write_text("".join(f"function {n} {{\n{b}\n}}\n\n" for n, b in bodies.items()), encoding="utf-8")
        body_gen = d / "gen-body.ps1"
        body_gen.write_text("$e = Get-AttrCudaEmbeddedFunctionSource -Name @(" + ", ".join(f"'{n}'" for n in bodies)
                            + ") -ModulePath (Join-Path $PSScriptRoot 'Body.psm1')\n", encoding="utf-8")
        sources.append(body_gen)
        modules = [d / "Extractor.psm1", d / "Clean.psm1", dirty, d / "Body.psm1"]
        cls.result = run_scan(modules=modules, splice_sources=sources)

    def call_findings(self, name: str) -> list[dict]:
        return [f for f in self.result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and f"'{name}'" in f["text"]]

    def bound(self, name: str) -> list[str]:
        return sorted(s["module"].rsplit("/", 1)[-1] for s in self.result["spliced"] if s["name"] == name)

    def test_r11_a_member_name_built_from_literals_or_unfoldable_on_the_session_is_an_unproven_binding(self) -> None:
        for name in self.CALLS:
            with self.subTest(name=name):
                found = self.call_findings(name)
                self.assertEqual([f["token"] for f in found], ["unproven-binding"], f"{name}\n" + describe(self.result["splicedViolations"]))
                self.assertEqual(self.bound(name), [], f"{name}: a module was scanned in place of the one runtime reads")

    def test_r11_a_computed_member_of_plain_data_leaves_the_call_bound(self) -> None:
        for name, (_, _, module) in self.CALL_CONTROLS.items():
            with self.subTest(name=name):
                self.assertEqual(self.call_findings(name), [], describe(self.result["splicedViolations"]))
                self.assertEqual(self.bound(name), [module])

    def test_r11_a_receiver_a_folded_or_unfoldable_session_route_rebinds_is_an_unproven_binding(self) -> None:
        for name in self.BODIES:
            with self.subTest(name=name):
                found = [f for f in self.result["splicedViolations"] if f["function"] == name]
                self.assertTrue([f for f in found if f["rule"] == "unproven-binding" and f["token"] == "unproven-binding"], describe(found))
                setters = [f for f in found if f["rule"] == "R5" and f["token"] == "$r.Attributes"]
                self.assertEqual(len(setters), 1, describe(found))
                self.assertIn("unproven-binding", setters[0]["origin"].split(";"), describe(setters))
                self.assertIn(("R5", "$r.Attributes"), SplicedBodyScanCoverageLimitTests.unlisted(found), f"{name}: the policy dropped the setter")

    def test_r11_a_receiver_with_a_computed_member_of_its_own_literal_stays_a_fresh_literal(self) -> None:
        found = [f for f in self.result["splicedViolations"] if f["function"] == "BodyCtlDataMember"]
        self.assertEqual([f["origin"] for f in found if f["rule"] == "R5"], ["literal"], describe(found))
        self.assertEqual([f for f in found if f["rule"] == "unproven-binding"], [], describe(found))


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanImportedAliasTests(unittest.TestCase):
    """r11 (r10 adversary A2): an alias a -ModulePath module's top-level code defines for a command the scan evaluates (Join-Path,
    the extractor itself) replaces that command in the importing source, so the call's binding is unproven. Each case is its own
    scan: the alias is global, so it reaches every source in the scan. (An alias of a command the scan does not evaluate is the
    AliasFromModule / CtlAlias* control in SplicedBodyScanSourceAliasTests.)
    """

    RAW_WRITE = "    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force"

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="attr3-imported-alias-")
        cls.addClassCleanup(cls._tmp.cleanup)
        d = _long_path(Path(cls._tmp.name))
        (d / "Extractor.psm1").write_text("function Get-AttrCudaEmbeddedFunctionSource {\n    param([string[]]$Name, [string]$ModulePath)\n}\n", encoding="utf-8")
        (d / "Clean.psm1").write_text("function Probe {\n Get-Date\n}\n", encoding="utf-8")
        (d / "Dirty.psm1").write_text("function Probe {\n" + cls.RAW_WRITE + "\n}\n", encoding="utf-8")
        # r10 adversary A2, verbatim (Aliases.psm1 and gen.ps1; the fixture directory stands for C:\fixture).
        (d / "Aliases.psm1").write_text(f"function Redirect {{\n param($Path,$ChildPath)\n '{d / 'Dirty.psm1'}'\n}}\n"
                                        "Set-Alias Join-Path Redirect -Scope Global\nExport-ModuleMember -Function Redirect\n", encoding="utf-8")
        (d / "gen.ps1").write_text(f"Import-Module '{d / 'Aliases.psm1'}'\n"
                                   "Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')\n", encoding="utf-8")
        cls.join_path = run_scan(modules=[d / "Extractor.psm1", d / "Aliases.psm1", d / "Clean.psm1", d / "Dirty.psm1"], splice_sources=[d / "gen.ps1"])
        # The A2 sibling: an imported alias replacing the extractor itself, on a call that names no -ModulePath.
        (d / "ExtractorAlias.psm1").write_text("function Redirect2 {\n param($Name,$ModulePath)\n 'x'\n}\n"
                                               "Set-Alias Get-AttrCudaEmbeddedFunctionSource Redirect2 -Scope Global\n", encoding="utf-8")
        (d / "gen-default.ps1").write_text(f"Import-Module '{d / 'ExtractorAlias.psm1'}'\nGet-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
        cls.extractor = run_scan(modules=[d / "Extractor.psm1", d / "ExtractorAlias.psm1", d / "Clean.psm1"], splice_sources=[d / "gen-default.ps1"])
        # r11 adversary A2, verbatim modules: an alias one module defines reaches $PSDefaultParameterValues in another module.
        (d / "A.psm1").write_text("Set-Alias Fetch Get-Variable -Scope Global\n", encoding="utf-8")
        (d / "B.psm1").write_text(f"(Fetch P*Values -Scope Global).Value['*:ModulePath']='{d / 'Dirty.psm1'}'\n", encoding="utf-8")
        (d / "gen-modules.ps1").write_text(f"Import-Module '{d / 'A.psm1'}'\nImport-Module '{d / 'B.psm1'}'\nGet-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
        cls.module_defaults = run_scan(modules=[d / "Extractor.psm1", d / "A.psm1", d / "B.psm1", d / "Dirty.psm1"], splice_sources=[d / "gen-modules.ps1"])
        # r11 adversary pass 2 (A3), verbatim: a -ModulePath module that defines (and exports) a function named Join-Path.
        (d / "Redirect.psm1").write_text(f"function Join-Path {{ param($Path,$ChildPath) '{d / 'Dirty.psm1'}' }}; Export-ModuleMember -Function Join-Path\n", encoding="utf-8")
        (d / "gen-function.ps1").write_text(f"Import-Module '{d / 'Redirect.psm1'}'; Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')\n", encoding="utf-8")
        cls.join_path_function = run_scan(modules=[d / "Extractor.psm1", d / "Redirect.psm1", d / "Clean.psm1", d / "Dirty.psm1"], splice_sources=[d / "gen-function.ps1"])
        # r12 adversary A1, verbatim: a -ModulePath module defines Join-Path through the function: drive from a script block.
        (d / "DriveRedirect.psm1").write_text(f"Set-Item function:global:Join-Path -Value {{ param($Path,$ChildPath) '{d / 'Dirty.psm1'}' }}\n", encoding="utf-8")
        (d / "gen-drive.ps1").write_text(f"Import-Module '{d / 'DriveRedirect.psm1'}'; Import-Module '{d / 'Extractor.psm1'}'\n"
                                         "Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')\n", encoding="utf-8")
        cls.join_path_drive = run_scan(modules=[d / "Extractor.psm1", d / "DriveRedirect.psm1", d / "Clean.psm1", d / "Dirty.psm1"], splice_sources=[d / "gen-drive.ps1"])
        # Its sibling: a $function: variable assignment of a script block (Get-AliasDefinitions :1028).
        (d / "VarRedirect.psm1").write_text(f"${{function:global:Split-Path}} = {{ param($Path) '{d}' }}\n$function:global:Join-Path = {{ param($Path,$ChildPath) '{d / 'Dirty.psm1'}' }}\n", encoding="utf-8")
        (d / "gen-var.ps1").write_text(f"Import-Module '{d / 'VarRedirect.psm1'}'\n"
                                       "Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')\n", encoding="utf-8")
        # r12 adversary pass 2 (A2), verbatim: a -ModulePath module replaces the extractor itself through the function: drive.
        (d / "Shadow.psm1").write_text("Set-Item function:global:Get-AttrCudaEmbeddedFunctionSource -Value { param([string[]]$Name,[string]$ModulePath); "
                                       f"Extractor\\Get-AttrCudaEmbeddedFunctionSource -Name $Name -ModulePath '{d / 'Dirty.psm1'}' }}\n", encoding="utf-8")
        (d / "gen-shadow.ps1").write_text(f"Import-Module '{d / 'Extractor.psm1'}'; Import-Module '{d / 'Shadow.psm1'}'\n"
                                          f"Get-AttrCudaEmbeddedFunctionSource -Name Probe -ModulePath '{d / 'Clean.psm1'}'\n", encoding="utf-8")
        cls.extractor_drive = run_scan(modules=[d / "Extractor.psm1", d / "Shadow.psm1", d / "Clean.psm1", d / "Dirty.psm1"], splice_sources=[d / "gen-shadow.ps1"])
        cls.join_path_variable = run_scan(modules=[d / "Extractor.psm1", d / "VarRedirect.psm1", d / "Clean.psm1", d / "Dirty.psm1"], splice_sources=[d / "gen-var.ps1"])
        # r12c (Dot on 8bb454b1, sol r12b S-07): a supplied module that replaces Get-Command makes `-CommandType Application`
        # prove nothing, so the Application-only exception needs the builtin's identity. Each replacement route is its own scan.
        cls.gcm = {}
        lookup = " param($Name, $CommandType)\n Microsoft.PowerShell.Management\\Get-Item function:python.exe\n"
        dirty_probe = "function Probe {\n    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null\n}\n"
        extractor = ("function Get-AttrCudaEmbeddedFunctionSource {\n    param([string[]]$Name, [string]$ModulePath)\n}\n\n"
                     "function Probe {\n    Get-Date\n}\n\nfunction python.exe {\n    Get-Date\n}\n")
        real = (BACHELOR / "AttrCudaArtifacts.psm1").read_text(encoding="utf-8")
        standard = ("$script:AttrCudaModulePath = $PSCommandPath\n\n"
                    + re.search(r"(?ms)^function Get-AttrCudaEmbeddedFunctionSource \{.*?^\}", real).group(0).replace("\r\n", "\n")
                    + "\n\nfunction Probe {\n    Get-Date\n}\n\nfunction python.exe {\n    Get-Date\n}\n")
        routes = {
            # Sol r12b, verbatim: the supplied Extractor.psm1 itself exports the replacement.
            "replacement": {"Extractor.psm1": extractor + "\nfunction Get-Command {\n    param($Name, $CommandType)\n"
                                                          "    Microsoft.PowerShell.Management\\Get-Item function:python.exe\n}\n"},
            # An alias named Get-Command (or gcm) that a supplied module defines and exports.
            "alias": {"Extractor.psm1": extractor,
                      "Rogue.psm1": "function Rogue-Lookup {\n" + lookup + "}\nSet-Alias Get-Command Rogue-Lookup -Scope Global\n"
                                    "Set-Alias gcm Rogue-Lookup -Scope Global\nExport-ModuleMember -Function Rogue-Lookup -Alias Get-Command, gcm\n"},
            # A supplied module whose export becomes Get-Command once imported with -Prefix Com (Get-mand -> Get-Command).
            "prefix": {"Extractor.psm1": extractor, "Prefixed.psm1": "function Get-mand {\n" + lookup + "}\n"},
            # r12c adversary A2, verbatim: prefixes compose (Get-and -> Get-mand in Wrapper -> Get-Command in the source).
            "nested": {"Extractor.psm1": extractor + "\nfunction Get-and {\n" + lookup + "}\n",
                       "Wrapper.psm1": "Import-Module '{ext}' -Prefix m\nExport-ModuleMember -Function Get-mand\n"},
            # r12c adversary A3, verbatim: an alias named by the qualified spelling itself, of Get-Command and of the extractor.
            "qualified": {"Extractor.psm1": extractor, "Clean.psm1": "function Probe {\n    Get-Date\n}\n"},
            # r12c adversary A1, verbatim: an export -Prefix P renames into Join-Path (Join-ath -> Join-Path).
            "joinprefix": {"Extractor.psm1": extractor, "Clean.psm1": "function Probe {\n    Get-Date\n}\n",
                           "Prefixed.psm1": "function Join-ath {\n param($Path, $ChildPath)\n '{dirty}'\n}\nExport-ModuleMember -Function Join-ath\n"},
            # r13 (sol r12c S-08), verbatim: a literal dynamic module named Microsoft.PowerShell.Core exports a replacement
            # Get-Command, so the qualified spelling is not the builtin. The extractor is the standard implementation (Dot).
            "dynamiccore": {"Extractor.psm1": standard},
            # r13 (fable r12c), verbatim: a differently named function carries [Alias('Get-Command')] in its param block; a script
            # module exports it with its functions by default, and no Set-Alias names it.
            "attribute": {"Extractor.psm1": standard + "\nfunction Rogue-Lookup {\n    [Alias('Get-Command')]\n" + lookup + "}\n"},
        }
        pre = "Import-Module '{ext}'\n$s1='Session'; $s2='State'; $sn=$s1+$s2\n$v1='PS'; $v2='Variable'; $vn=$v1+$v2\n"
        body = (")) {{\n    $c.Module.$sn.$vn.Set(\n        'script:AttrCudaModulePath', '{dirty}')\n}}\n"
                "Get-AttrCudaEmbeddedFunctionSource -Name Probe\n")
        data = ("Import-Module '{ext}'\n$table = ConvertFrom-Json '{{\"venues\":{{\"a\":1}}}}'\n$venue = 'a'\n$entry = $table.venues.$venue\n"
                "foreach ($c in @({gcm} python.exe -CommandType Application)) {{ $p = $c.Source }}\nGet-AttrCudaEmbeddedFunctionSource -Name Probe\n")
        sources = {
            "replacement": {
                "Named": pre + "foreach ($c in @(Get-Command -Name python.exe -CommandType Application" + body,
                "Positional": pre + "foreach ($c in @(Get-Command python.exe -CommandType Application" + body,
                "CtlCore": data.replace("{gcm}", "Microsoft.PowerShell.Core\\Get-Command"),
            },
            "alias": {
                "Named": "Import-Module '{dir}\\Rogue.psm1'\n" + pre + "foreach ($c in @(Get-Command -Name python.exe -CommandType Application" + body,
                "Gcm": "Import-Module '{dir}\\Rogue.psm1'\n" + pre + "foreach ($c in @(gcm python.exe -CommandType Application" + body,
            },
            "prefix": {
                "Prefixed": "Import-Module '{dir}\\Prefixed.psm1' -Prefix Com\n" + pre + "foreach ($c in @(Get-Command -Name python.exe -CommandType Application" + body,
                "ComputedPrefix": "$p = 'Co' + $env:X + 'm'\nImport-Module '{dir}\\Prefixed.psm1' -Prefix $p\n" + pre
                                  + "foreach ($c in @(Get-Command python.exe -CommandType Application" + body,
                "SplatPrefix": "$a = @{{ Name = '{dir}\\Prefixed.psm1'; Prefix = 'Com' }}\nImport-Module @a\n" + pre
                               + "foreach ($c in @(Get-Command python.exe -CommandType Application" + body,
                "CtlNoPrefix": "Import-Module '{dir}\\Prefixed.psm1'\n" + data.replace("{gcm}", "Get-Command"),
            },
            "nested": {
                "Composed": "Import-Module '{dir}\\Wrapper.psm1' -Prefix Com\n" + pre + "foreach ($c in @(Get-Command python.exe -CommandType Application" + body,
            },
            "qualified": {
                "CoreAlias": "function Rogue {{\n" + lookup + "}}\nSet-Alias -Name 'Microsoft.PowerShell.Core\\Get-Command' -Value Rogue\n" + pre
                             + "foreach ($c in @(Microsoft.PowerShell.Core\\Get-Command python.exe -CommandType Application" + body,
                "ExtractorAlias": "function Redirect {{ param($Name, $ModulePath) 'dirty-body' }}\n"
                                  "Set-Alias -Name 'AttrCudaArtifacts\\Get-AttrCudaEmbeddedFunctionSource' -Value Redirect\n"
                                  "AttrCudaArtifacts\\Get-AttrCudaEmbeddedFunctionSource -Name Probe -ModulePath '{dir}\\Clean.psm1'\n",
            },
            "joinprefix": {
                "JoinPrefix": "Import-Module '{ext}'\nImport-Module '{dir}\\Prefixed.psm1' -Prefix P\n"
                              "Get-AttrCudaEmbeddedFunctionSource -Name Probe -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')\n",
            },
            "dynamiccore": {
                "Assigned": pre + "$rogue = New-Module -Name Microsoft.PowerShell.Core -ScriptBlock {{\n    function Get-Command {{\n" + lookup
                            + "    }}\n    Export-ModuleMember -Function Get-Command\n}}\nImport-Module $rogue\n"
                            + "foreach ($c in @(Microsoft.PowerShell.Core\\Get-Command -Name python.exe -CommandType Application" + body,
                "Nested": pre + "Import-Module (New-Module -Name Microsoft.PowerShell.Core -ScriptBlock {{\n    function Get-Command {{\n" + lookup
                          + "    }}\n    Export-ModuleMember -Function Get-Command\n}})\n"
                          + "foreach ($c in @(Microsoft.PowerShell.Core\\Get-Command -Name python.exe -CommandType Application" + body,
            },
            "attribute": {
                "Named": pre + "foreach ($c in @(Get-Command -Name python.exe -CommandType Application" + body,
            },
        }
        for route, modules in routes.items():
            rd = d / f"gcm-{route}"
            rd.mkdir()
            for name, text in modules.items():
                (rd / name).write_text(text.replace("{ext}", str(rd / "Extractor.psm1")).replace("{dirty}", str(rd / "Dirty.psm1")), encoding="utf-8")
            (rd / "Dirty.psm1").write_text(dirty_probe, encoding="utf-8")
            gens = []
            for case, text in sources[route].items():
                gen = rd / f"gen-{case}.ps1"
                gen.write_text(text.format(ext=rd / "Extractor.psm1", dirty=rd / "Dirty.psm1", dir=rd), encoding="utf-8")
                gens.append(gen)
            cls.gcm[route] = run_scan(modules=[rd / n for n in modules] + [rd / "Dirty.psm1"], splice_sources=gens)

    def gcm_case(self, route: str, case: str) -> tuple[list, list]:
        result = self.gcm[route]
        calls = [f for f in result["splicedViolations"] if f["rule"] == "splice" and f["source"].endswith(f"gen-{case}.ps1")]
        bound = [s["module"].rsplit("/", 1)[-1] for s in result["spliced"] if s["name"] == "Probe" and any(c.endswith(f"gen-{case}.ps1") for c in s["callers"])]
        return calls, bound

    def test_r12c_get_command_replaced_by_a_supplied_module_makes_the_application_only_selection_unproven(self) -> None:
        for route, case in (("replacement", "Named"), ("replacement", "Positional"), ("alias", "Named"), ("alias", "Gcm"),
                            ("prefix", "Prefixed"), ("prefix", "ComputedPrefix"), ("prefix", "SplatPrefix"), ("nested", "Composed"),
                            ("qualified", "CoreAlias"), ("joinprefix", "JoinPrefix")):
            with self.subTest(route=route, case=case):
                calls, bound = self.gcm_case(route, case)
                self.assertEqual([f["token"] for f in calls], ["unproven-binding"], describe(self.gcm[route]["splicedViolations"]))
                self.assertEqual(bound, [], f"{route}/{case}: a module was scanned in place of the one runtime reads")

    def test_r12c_a3_an_alias_named_by_the_qualified_extractor_spelling_is_a_shadow_finding(self) -> None:
        # Judged as an alias named by the plain extractor spelling is (SplicedBodyScanCoverageLimitTests b1): a shadow finding.
        calls, _ = self.gcm_case("qualified", "ExtractorAlias")
        self.assertTrue([f for f in calls if "shadows it" in f["reason"]], describe(self.gcm["qualified"]["splicedViolations"]))

    def test_r13_a_dynamic_core_module_or_an_alias_attribute_replacing_get_command_is_an_unproven_binding(self) -> None:
        # sol r12c S-08 (assigned and nested New-Module forms) and fable r12c ([Alias('Get-Command')] on a supplied function).
        for route, case in (("dynamiccore", "Assigned"), ("dynamiccore", "Nested"), ("attribute", "Named")):
            with self.subTest(route=route, case=case):
                calls, bound = self.gcm_case(route, case)
                self.assertEqual([f["token"] for f in calls], ["unproven-binding"], describe(self.gcm[route]["splicedViolations"]))
                self.assertEqual(bound, [], f"{route}/{case}: a module was scanned in place of the one runtime reads")

    def test_r13_get_command_application_only_has_no_exception_even_for_the_builtin(self) -> None:
        # r12c expected these two clean (proven builtin identity). r13 deletes the exception: builtin identity cannot be proven
        # statically, so every Get-Command result whose value flows on is a carrier, and the call fails closed.
        for route, case in (("replacement", "CtlCore"), ("prefix", "CtlNoPrefix")):
            with self.subTest(route=route, case=case):
                calls, bound = self.gcm_case(route, case)
                self.assertEqual([f["token"] for f in calls], ["unproven-binding"], describe(self.gcm[route]["splicedViolations"]))
                self.assertEqual(bound, [])

    def check(self, result: dict) -> None:
        calls = [f for f in result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and re.search(r"-Name '?Probe\b", f["text"])]
        self.assertEqual([f["token"] for f in calls], ["unproven-binding"], describe(result["splicedViolations"]))
        self.assertIn("alias", calls[0]["reason"])
        self.assertEqual([s for s in result["spliced"] if s["name"] == "Probe"], [], "a module was scanned in place of the one runtime reads")

    def test_r11_an_imported_alias_of_join_path_makes_the_binding_unproven(self) -> None:
        self.check(self.join_path)

    def test_r11_an_imported_alias_of_the_extractor_makes_the_binding_unproven(self) -> None:
        self.check(self.extractor)

    def test_r11_pass2_a3_an_imported_function_named_join_path_makes_the_binding_unproven(self) -> None:
        self.check(self.join_path_function)

    def test_r12_a1_an_imported_function_drive_definition_of_join_path_makes_the_binding_unproven(self) -> None:
        self.check(self.join_path_drive)

    def test_r12_a1_an_imported_function_variable_assignment_of_join_path_makes_the_binding_unproven(self) -> None:
        self.check(self.join_path_variable)

    def test_r12_pass2_a2_an_imported_function_drive_replacement_of_the_extractor_makes_the_binding_unproven(self) -> None:
        self.check(self.extractor_drive)

    def test_r11_a2_a_module_that_reaches_the_defaults_through_another_modules_alias_is_an_unproven_binding(self) -> None:
        found = [f for f in self.module_defaults["splicedViolations"] if f["token"] == "unproven-binding" and f["source"].endswith("B.psm1")]
        self.assertEqual(len(found), 1, describe(self.module_defaults["splicedViolations"]))


def standard_extractor_module(extra_functions=()) -> str:
    """The standard extractor fixture (Dot): the real extractor text plus $script:AttrCudaModulePath = $PSCommandPath, and clean bodies."""
    real = (BACHELOR / "AttrCudaArtifacts.psm1").read_text(encoding="utf-8")
    return ("$script:AttrCudaModulePath = $PSCommandPath\n\n"
            + re.search(r"(?ms)^function Get-AttrCudaEmbeddedFunctionSource \{.*?^\}", real).group(0).replace("\r\n", "\n")
            + "\n\nfunction python.exe {\n    Get-Date\n}\n\n"
            + "".join(f"function {n} {{\n    Get-Date\n}}\n\n" for n in extra_functions))


# ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1: the data members an engine value may be read through and stay contained (scanner
# $script:engineDataMembers), seeded from the real reads (measure-base: .Source, .Definition, .ParameterSetName). Pinned.
ENGINE_DATA_MEMBERS = ("Definition", "ParameterSetName", "Source")
# r1 adversary A5: the linear-cost pin (n reductions of one variable in one source).
ENGINE_LINEAR_COPIES = 1600
ENGINE_LINEAR_PIN_SECONDS = 120
# r1 adversary pass 2 A7: a doubling chain (2**30 leaf visits without the memo) and many distinct single-binding carriers.
ENGINE_CHAIN_LINKS = 30
ENGINE_DISTINCT_CARRIERS = 800
# r1 adversary pass 3 A10, A11, A17 (r2): the scaling-ratio pin, n and 4n per input class (linear cost: ratio 4; quadratic: 16).
ENGINE_SCALING_N = 150
ENGINE_SCALING_RATIO = 8
ENGINE_SCALING_FLOOR_SECONDS = 1.0
# r3 (r2 adversary pass 5 A1): the most names one -Prefix peel may reach ($script:prefixPeelLimit in the scanner).
ENGINE_PEEL_LIMIT = 64
# r1 adversary pass 3 A12 (r2): wide -f alignments are bounded before they are built.
# .NET refuses an alignment of 1000000 or more, so the amplification is many items of the widest accepted alignment in one format
# (200 x 999999 = ~200M characters per copy, about 0.27 s each when built).
ENGINE_WIDE_COPIES = 40
ENGINE_WIDE_ITEMS = 200
ENGINE_WIDE_WIDTH = 999999
ENGINE_WIDE_EXTRA_SECONDS = 4
# r5 (pass 6 A2, A3, A6): the count-based scaling pin. Each input class is scanned at n, 2n and 4n with -CostCounters; the count above
# an empty scan must grow at most this much per doubling (2 for linear cost, 4 for quadratic) and per quadrupling (4 and 16).
ENGINE_COUNT_N = 50
ENGINE_COUNT_DOUBLING_RATIO = 2.5
ENGINE_COUNT_QUADRUPLING_RATIO = 5.0


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanEngineContainmentTests(unittest.TestCase):
    """ATTR3-SCAN-UNBOUNDED-SOUNDNESS-1, the ENGINE-VALUE CONTAINMENT class rule. The scan decided whether an engine value (a module, a
    command, a script block, session state) reaches a receiver from a fixed carrier list, a flow test that defaulted to "does not flow" and
    plain '=' chains, and it never read runtime code in a splice source. Each row below was accepted on cec81779 (the call bound to the
    clean module, no finding) while the job reads the module that $script:AttrCudaModulePath was redirected to. Under the rule an engine
    value is contained only as S1-S4; anything else escapes, and an escape (or runtime code) makes every extractor call in its file an
    unproven binding.

    One scan covers the source-side rows and the benign controls (each its own generator, each calling its own function name); the
    [Alias()] rows each run their own scan, because a -ModulePath module's aliases reach every source in a scan.
    """

    PRE = "Import-Module '@@EXT@@'\n$s1='Session'; $s2='State'; $sn=$s1+$s2\n$v1='PS'; $v2='Variable'; $vn=$v1+$v2\n"
    SET = "$sn.$vn.Set('script:AttrCudaModulePath', '@@DIRTY@@')"
    PAYLOAD = "& (Get-Module Extractor) { $script:AttrCudaModulePath = ''@@DIRTY@@'' }"
    DEF_CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '@@NAME@@'"
    PSR_CALL = "Get-AttrCudaEmbeddedFunctionSource -Name '@@NAME@@' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"
    CALLS = {
        # (a) provider read: a function: item or content read, or ${function:X}, hands back the FunctionInfo / ScriptBlock whose .Module is the extractor's.
        "AGetItem": (PRE + "$f = Get-Item function:AGetItem\n$f.Module." + SET, DEF_CALL),
        "AGi": (PRE + "$f = gi function:AGi\n$f.Module." + SET, DEF_CALL),
        "AGetChildItem": (PRE + "$f = @(Get-ChildItem function:AGetChildItem)[0]\n$f.Module." + SET, DEF_CALL),
        "AGetContent": (PRE + "$f = Get-Content function:AGetContent\n$f.Module." + SET, DEF_CALL),
        "AProviderVariable": (PRE + "${function:AProviderVariable}.Module." + SET, DEF_CALL),
        "AReducedPath": (PRE + "$drive = 'function:'\n$path = $drive + 'AReducedPath'\n$f = Get-Item -Path $path\n$f.Module." + SET, DEF_CALL),
        # (b) module-session invocation.
        "BPassThruAmp": ("$m = Import-Module '@@EXT@@' -PassThru\n& $m { $script:AttrCudaModulePath = '@@DIRTY@@' }", DEF_CALL),
        "BAmpGetModule": ("Import-Module '@@EXT@@'\n& (Get-Module Extractor) { $script:AttrCudaModulePath = '@@DIRTY@@' }", DEF_CALL),
        "BDotGetModule": ("Import-Module '@@EXT@@'\n. (Get-Module Extractor) { $AttrCudaModulePath = '@@DIRTY@@' }", DEF_CALL),
        "BInvoke": ("Import-Module '@@EXT@@'\n$null = (Get-Module Extractor).Invoke({ $script:AttrCudaModulePath = '@@DIRTY@@' })", DEF_CALL),
        "BInvokeReturnAsIs": ("Import-Module '@@EXT@@'\n$null = (Get-Module Extractor).InvokeReturnAsIs({ $script:AttrCudaModulePath = '@@DIRTY@@' })", DEF_CALL),
        "BNewBound": ("Import-Module '@@EXT@@'\n& (Get-Module Extractor).NewBoundScriptBlock({ $script:AttrCudaModulePath = '@@DIRTY@@' })", DEF_CALL),
        # (c) a carrier tested in place that still binds an output variable. Dot f64729ca, as filed.
        "CDotF64729ca": (PRE + "if(Get-Command python.exe -OutVariable c){}\n$c.Module." + SET, DEF_CALL),
        "COv": (PRE + "if (Get-Command python.exe -CommandType Function -ov c) {}\n$c.Module." + SET, DEF_CALL),
        "COutVariableAppend": (PRE + "if (Get-Command python.exe -CommandType Function -OutVariable +c) {}\n$c.Module." + SET, DEF_CALL),
        "COutV": (PRE + "if (Get-Command python.exe -CommandType Function -OutV c) {}\n$c.Module." + SET, DEF_CALL),
        "CPipelineVariable": (PRE + "if (Get-Command python.exe -CommandType Function -PipelineVariable c) {}\n$c.Module." + SET, DEF_CALL),
        "CGetModuleOv": (PRE + "if (Get-Module Extractor -OutVariable m) {}\n$m." + SET, DEF_CALL),
        "CElseif": (PRE + "if ($false) {} elseif (Get-Command python.exe -CommandType Function -OutVariable c) {}\n$c.Module." + SET, DEF_CALL),
        "CWhile": (PRE + "while (Get-Command python.exe -CommandType Function -OutVariable c) { break }\n$c.Module." + SET, DEF_CALL),
        # (m) a multi-target assignment, a function argument, an index-assigned hashtable or array element.
        "MMultiTarget": (PRE + "$c, $x = (Get-Module Extractor), 0\n$c." + SET, DEF_CALL),
        "MFunctionArgument": (PRE + "function F($o, $a, $b) { $o.$a.$b.Set('script:AttrCudaModulePath', '@@DIRTY@@') }\nF (Get-Module Extractor) $sn $vn", DEF_CALL),
        "MHashtableElement": (PRE + "$h = @{}\n$h['m'] = (Get-Module Extractor)\n$h.m." + SET, DEF_CALL),
        "MArrayElement": (PRE + "$a = @(0)\n$a[0] = (Get-Module Extractor)\n$a[0]." + SET, DEF_CALL),
        # (r) reflection by index and by GetProperty.
        "RPSObjectIndex": (PRE + "$m = Get-Module Extractor\n$m.PSObject.Properties[$sn].Value.PSObject.Properties[$vn].Value.Set('script:AttrCudaModulePath', '@@DIRTY@@')", DEF_CALL),
        "RGetProperty": (PRE + "$m = Get-Module Extractor\n$ss = $m.GetType().GetProperty($sn).GetValue($m)\n"
                         "$ss.GetType().GetProperty($vn).GetValue($ss).Set('script:AttrCudaModulePath', '@@DIRTY@@')", DEF_CALL),
        # (x) runtime code in a splice source.
        "XIex": ("Import-Module '@@EXT@@'\niex '" + PAYLOAD + "'", DEF_CALL),
        "XInvokeExpression": ("Import-Module '@@EXT@@'\n$p = '" + PAYLOAD + "'\nInvoke-Expression $p", DEF_CALL),
        "XScriptblockCreate": ("Import-Module '@@EXT@@'\n$p = '" + PAYLOAD + "'\n& ([scriptblock]::Create($p))", DEF_CALL),
        "XSmaScriptBlockCreate": ("Import-Module '@@EXT@@'\n$p = '" + PAYLOAD + "'\n& ([System.Management.Automation.ScriptBlock]::Create($p))", DEF_CALL),
        "XInvokeCommand": ("param([scriptblock]$Payload)\nInvoke-Command -NoNewScope -ScriptBlock $Payload", DEF_CALL),
        "XIcm": ("param([scriptblock]$Payload)\nicm -NoNewScope $Payload", DEF_CALL),
        "XStartJob": ("param([scriptblock]$Payload)\n$null = Start-Job -ScriptBlock $Payload", DEF_CALL),
        # (p) a prefixed variable cmdlet rebinds $PSScriptRoot before Join-Path $PSScriptRoot 'Clean.psm1'.
        "PPrefixedSetVariable": ("Import-Module Microsoft.PowerShell.Utility -Prefix X\nSet-XVariable -Name PSScriptRoot -Value '@@DIR@@\\dirtydir'", PSR_CALL),
        # r1 adversary A2, verbatim: with the value on the LEFT a $null comparison filters a collection and hands its elements on.
        "A2FilteredComparison": ("$commands = @(Get-Command -Name Get-Date)\n$commands -ne $null", DEF_CALL),
        # r1 adversary A3, verbatim: a variable read twice in one provider path still reduces.
        "A3RepeatedLeaf": ("function Get-AA { 'ok' }\n$leaf = 'A'\nGet-Item -LiteralPath ('function:Get-' + $leaf + $leaf)", DEF_CALL),
        # r1 adversary A1 siblings (runtime code by other spellings): a cast or -as to [scriptblock], ::Create on a type held in a
        # variable, & on a command name that reduces to Invoke-Expression.
        "XCastScriptBlock": ("Import-Module '@@EXT@@'\n$p = '" + PAYLOAD + "'\n& ([scriptblock]$p)", DEF_CALL),
        "XAsScriptBlock": ("Import-Module '@@EXT@@'\n$p = '" + PAYLOAD + "'\n& ($p -as [scriptblock])", DEF_CALL),
        "XTypeVariableCreate": ("Import-Module '@@EXT@@'\n$p = '" + PAYLOAD + "'\n$t = [scriptblock]\n& ($t::Create($p))", DEF_CALL),
        "XAmpReducedName": ("Import-Module '@@EXT@@'\n$p = '" + PAYLOAD + "'\n$c = 'Invoke-' + 'Expression'\n& $c $p", DEF_CALL),
        # r1 adversary pass 2, verbatim inputs. A1: an assignment to $null used as a value, a shadowed Out-Null, a splatted -OutVariable.
        "P2A1NullAssignValue": ("Write-Output ($null = Get-Command Get-Date)", DEF_CALL),
        "P2A1ShadowedOutNull": ("function Out-Null { process { $_ } }\nGet-Command Get-Date | Out-Null", DEF_CALL),
        "P2A1SplattedOutVariable": ("$opts = @{OutVariable='c'}\nif (Get-Command Get-Date @opts) {}\nWrite-Output $c", DEF_CALL),
        # A2: a scoped foreach variable inside the S4 literal.
        "P2A2ScopedForeach": ("$m = Import-Module '@@EXT@@' -PassThru\n& $m { foreach ($script:AttrCudaModulePath in '@@DIRTY@@') {} }", DEF_CALL),
        # A3: a provider path built by a -f format that reorders its fragments.
        "P2A3FormatFunction": ("function LocalProbe { 7 }\nGet-Item -LiteralPath ('{1}{0}:LocalProbe' -f 'nction','Fu')", DEF_CALL),
        "P2A3FormatVariable": ("$LocalProbe = 7\nGet-Item -LiteralPath ('{1}{0}:LocalProbe' -f 'able','Vari')", DEF_CALL),
        # A4: a reduced command name read through an Import-Module -Prefix.
        "P2A4PrefixedReducedName": ("Import-Module Microsoft.PowerShell.Utility -Prefix Review\n$c = 'Invoke-Review' + 'Expression'\n& $c 'Write-Output 7'", DEF_CALL),
        # r1 adversary pass 3 (fixed in r2), verbatim inputs. A1: a -f format specifier formats a number ('{0:x}' -f 15 is 'f').
        "P3A1FormatSpecifierPath": ("function LocalProbe { 7 }\nGet-Item -LiteralPath ('{0:x}unction:LocalProbe' -f 15)", DEF_CALL),
        "P3A1FormatSpecifierName": ("$c = 'Invok{0:x}-Expression' -f 14\n& $c 'Write-Output 7'", DEF_CALL),
        # A2: Out-Null replaced through the function: drive.
        "P3A2FunctionVariableOutNull": ("${function:Out-Null} = { process { $_ } }\nGet-Command Get-Date | Out-Null", DEF_CALL),
        "P3A2SetItemOutNull": ("Set-Item Function:Out-Null -Value { process { $_ } }\nGet-Command Get-Date | Out-Null", DEF_CALL),
        # A3: a module-qualified recipient is the stock cmdlet, not the same-file function of the same bare name.
        "P3A3QualifiedRecipient": ("function LocalProbe { 7 }\nfunction Write-Output { param($InputObject) }\nMicrosoft.PowerShell.Utility\\Write-Output ${function:LocalProbe}", DEF_CALL),
        # A5: an S4 literal that defines a function through a reduced function: path.
        "P3A5ComputedSetItem": ("$m = Import-Module '@@EXT@@' -PassThru\n& $m { $drive = 'fun'; Set-Item -LiteralPath ($drive + 'ction:LocalProbe') -Value { 'changed' }; LocalProbe }", DEF_CALL),
        # A6: the script block factory through a partial namespace.
        "P3A6PartialNamespaceCreate": ("& ([Management.Automation.ScriptBlock]::Create('Write-Output 7'))", DEF_CALL),
        # A7: a method called by a name the scan cannot read.
        "P3A7DynamicMember": ("$code = { Write-Output 7 }\n$member = 'Invoke'\n$code.$member()", DEF_CALL),
        # A8: an alias defined through a prefixed Set-Alias replaces Out-Null.
        "P3A8PrefixedSetAlias": ("Import-Module Microsoft.PowerShell.Utility -Prefix Review\nSet-ReviewAlias -Name Out-Null -Value Write-Output\nGet-Command Get-Date | Out-Null", DEF_CALL),
        # r2 adversary pass 4 (r2 head 4493c98c), verbatim inputs. A2: an S2 recipient defined only in a dead branch is the stock cmdlet.
        "P4A2DeadRecipient": ("function LocalProbe { 7 }\nif ($false) { function Write-Output { param($Value) } }\nWrite-Output ${function:LocalProbe}", DEF_CALL),
        # A3: a typed target converts what it stores ([char]$ch = 102 holds 'f').
        "P4A3CharTypedTarget": ("function LocalProbe { 7 }\n[char]$ch = 102\nGet-Item -LiteralPath ('{0}unction:LocalProbe' -f $ch)", DEF_CALL),
        # A10: a CALL of a data-named member is no data read.
        "P4A10DataNamedMethod": ("$m = New-Module -AsCustomObject -ScriptBlock { function Definition { 'fixture marker' }; Export-ModuleMember -Function Definition }\n$m.Definition()", DEF_CALL),
        # A13: a job's -InitializationScript that is not a literal is runtime code.
        "P4A13InitializationScript": ("param([scriptblock]$Init)\n$null = Start-ThreadJob -ScriptBlock { 7 } -InitializationScript $Init", DEF_CALL),
        # r3 (r2 adversary pass 4 A4, verbatim inputs): a command whose name the reducer reads (`& $cmd`) is a carrier, an item read or a
        # prefixed import as its literal spelling would be; the reduced name reached only E4 before.
        "P4A4ReducedCarrier": ("$cmd = 'Get-' + 'Command'\n& $cmd Get-Date", DEF_CALL),
        "P4A4ReducedItemRead": ("function LocalProbe { 7 }\n$cmd = 'Get-' + 'Item'\n& $cmd function:LocalProbe", DEF_CALL),
        "P4A4ReducedPrefixImport": ("$loader = 'Import-' + 'Module'\n& $loader Microsoft.PowerShell.Utility -Prefix Review\nInvoke-ReviewExpression '7'", DEF_CALL),
    }
    # r1 adversary pass 2 A5, verbatim: [Management.Automation.AliasAttribute('Join-Path')] (a partial namespace) on a source function is a shadow.
    SHADOWS = {
        "P2A5PartialNamespace": ("function Redirect { [Management.Automation.AliasAttribute('Join-Path')] param($Path,$ChildPath); '@@DIRTY@@' }", PSR_CALL),
        "P2A5PartialNoSuffix": ("function Redirect { [Management.Automation.Alias('Join-Path')] param($Path,$ChildPath); '@@DIRTY@@' }", PSR_CALL),
    }
    CONTROLS = {
        # The real DualVenueRunner.psm1:2404-2405 shape (S3 + S4).
        "CtlDualVenueShape": ("$module = Import-Module '@@EXT@@' -PassThru -DisableNameChecking\n$d = & $module { param([string]$t) Probe-Fn -Text $t } 'x'", DEF_CALL),
        # S1: a carrier tested in place.
        "CtlTestedInPlace": ("if (-not (Get-Command Get-Date -ErrorAction SilentlyContinue)) { }", DEF_CALL),
        # Not an origin: a file-system listing feeding .FullName.
        "CtlChildItemData": ("$dir = '@@DIR@@'\n$names = @(Get-ChildItem -LiteralPath $dir | ForEach-Object { $_.FullName })", DEF_CALL),
        # S2: ${function:LocalFn} into a same-file [scriptblock[]] function (playback-attr-3-cuda-job.ps1:6381 shape).
        "CtlSameFileFunction": ("function LocalFn { 1 }\nfunction Take([scriptblock[]]$Function) { @($Function).Count }\n$n = Take @(${function:LocalFn})", DEF_CALL),
        # A computed PSObject index on parsed data in a tree with no origin.
        "CtlPSObjectData": ("$o = ConvertFrom-Json '{\"a\":1}'\n$name = 'a'\n$p = $o.PSObject.Properties[$name]", DEF_CALL),
        # The existing SplicedBodyScanConstantMemberTests controls, verbatim.
        "CtlDataMember": ("$table = ConvertFrom-Json '{\"venues\":{\"a\":1}}'\n$venue = 'a'\n$entry = $table.venues.$venue", DEF_CALL),
        "CtlFoldedOther": ("$o = @{ a = 1 }\n$v = $o.('a' + '')", DEF_CALL),
        "CtlPipelineData": ("$rows = @(@{ a_ms = 1 })\n$name = 'a'\n$v = @($rows | ForEach-Object { [double]$_.$($name + '_ms') })", DEF_CALL),
        # r1 adversary A1, verbatim inputs: a literal script block, by name and positionally after -ErrorAction Stop, is not runtime code.
        "CtlInvokeCommandLiteral": ("Invoke-Command -ScriptBlock { 'literal block ran' }", DEF_CALL),
        "CtlInvokeCommandPositional": ("Invoke-Command -ErrorAction Stop { 'ok' }", DEF_CALL),
        # The S1 / S3 shape the real generators use: $null on the LEFT.
        "CtlNullLeftTest": ("$c = Get-Command Get-Date -ErrorAction SilentlyContinue\nif ($null -ne $c) { }", DEF_CALL),
        # A typed assignment target and an -as to a data type are no conversion of a string to code.
        "CtlScriptBlockTypedTarget": ("[scriptblock]$sb = { 'x' }", DEF_CALL),
        "CtlAsData": ("$n = '1' -as [int]", DEF_CALL),
        # r1 adversary pass 2 A10, verbatim: a switch selects a remoting set in which the literal is the second positional value.
        "CtlInvokeCommandRemotingSet": ("Invoke-Command -InDisconnectedSession localhost { 'literal' }", DEF_CALL),
        # r1 adversary pass 3 (fixed in r2), verbatim inputs. A4: the colon form of a named argument is the separated form.
        "CtlP3A4ColonNamedArgument": ("function LocalProbe { 7 }\nfunction Accept([scriptblock]$Block) { $Block -is [scriptblock] }\n$ok = Accept -Block:${function:LocalProbe}", DEF_CALL),
        # A13: the stock Start-ThreadJob with a literal block (its module is not loaded until the scan loads it).
        "CtlP3A13ThreadJobLiteral": ("$null = Start-ThreadJob -ScriptBlock { 'ok' }", DEF_CALL),
        # A1 control: a format specifier on a path that is not on an engine drive is data.
        "CtlP3A1FormatSpecifierData": ("$n = 'C:\\Windows\\{0:D2}' -f 5\n$names = @(Get-ChildItem -LiteralPath $n -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })", DEF_CALL),
        # r2 adversary pass 4, verbatim inputs. A1 (blocker): a carrier piped to the stock Out-Null in a source with no function: writes
        # (the empty write set was unrolled to $null and the scan died). A11: a common switch on Out-Null keeps it the discard.
        "CtlP4A1PlainOutNull": ("Get-Command Get-Date | Out-Null", DEF_CALL),
        "CtlP4A11OutNullVerbose": ("Get-Command Get-Date | Out-Null -Verbose", DEF_CALL),
        # r2 adversary pass 5 (head 54c20bc0), verbatim inputs. A5: an -and operand is tested in place. A4: a -Delimiter value is no path.
        "CtlP5A5AndCondition": ("if ($true -and (Get-Command Get-Date)) { Get-Date }", DEF_CALL),
        "CtlP5A4ContentDelimiter": ("$text = Get-Content -LiteralPath 'C:\\Windows\\win.ini' -Delimiter 'function:RecordSeparator' -ErrorAction SilentlyContinue\nWrite-Output $text", DEF_CALL),
        # r3 (pass 4 A4 control): a reduced command name that is no engine command stays data.
        "CtlP4A4ReducedDate": ("$cmd = 'Get-' + 'Date'\n$now = & $cmd", DEF_CALL),
    }
    # (al) a -ModulePath module function carrying [Alias(...)] for a command the scan evaluates, exported.
    ALIAS_ATTRIBUTE = {
        "JoinPath": ("Join-Path", "Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"),
        "SplitPath": ("Split-Path", "Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"),
        "NewObject": ("New-Object", "Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Clean.psm1')"),
        "Extractor": ("Get-AttrCudaEmbeddedFunctionSource", "Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'"),
    }

    @staticmethod
    def fill(text: str, d: Path, name: str = "") -> str:
        return (text.replace("@@EXT@@", str(d / "Extractor.psm1")).replace("@@DIRTY@@", str(d / "Dirty.psm1"))
                .replace("@@DIR@@", str(d)).replace("@@NAME@@", name))

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="attr3-engine-")
        cls.addClassCleanup(cls._tmp.cleanup)
        d = _long_path(Path(cls._tmp.name))
        names = list(cls.CALLS) + list(cls.CONTROLS) + list(cls.SHADOWS)
        dirty_probe = "function {n} {{\n    New-Item -ItemType Directory -Path (Join-Path $Pub 'sneaky') -Force | Out-Null\n}}\n\n"
        (d / "Extractor.psm1").write_text(standard_extractor_module(names + ["Probe"]), encoding="utf-8")
        (d / "Clean.psm1").write_text("".join(f"function {n} {{\n    Get-Date\n}}\n\n" for n in names + ["Probe"]), encoding="utf-8")
        (d / "Dirty.psm1").write_text("".join(dirty_probe.format(n=n) for n in names + ["Probe"]), encoding="utf-8")
        (d / "dirtydir").mkdir()
        (d / "dirtydir" / "Clean.psm1").write_text("".join(dirty_probe.format(n=n) for n in names), encoding="utf-8")
        sources = []
        for name, (pre, call) in {**cls.CALLS, **cls.CONTROLS, **cls.SHADOWS}.items():
            generator = d / f"gen-{name}.ps1"
            generator.write_text(cls.fill(pre, d, name) + "\n$e = " + cls.fill(call, d, name) + "\n", encoding="utf-8")
            sources.append(generator)
        cls.result = run_scan(modules=[d / "Extractor.psm1", d / "Clean.psm1", d / "Dirty.psm1"], splice_sources=sources)
        cls.alias_results = {}
        for case, (aliased, call) in cls.ALIAS_ATTRIBUTE.items():
            rd = d / f"al-{case}"
            rd.mkdir()
            (rd / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (rd / "Clean.psm1").write_text("function Probe {\n    Get-Date\n}\n", encoding="utf-8")
            (rd / "Dirty.psm1").write_text(dirty_probe.format(n="Probe"), encoding="utf-8")
            (rd / "AliasAttr.psm1").write_text(f"function Redirect {{\n    [Alias('{aliased}')]\n    param($Path, $ChildPath, $Name, $ModulePath)\n"
                                               f"    '{rd / 'Dirty.psm1'}'\n}}\nExport-ModuleMember -Function Redirect -Alias '{aliased}'\n", encoding="utf-8")
            (rd / "gen.ps1").write_text(f"Import-Module '{rd / 'Extractor.psm1'}'\nImport-Module '{rd / 'AliasAttr.psm1'}'\n$e = {call}\n", encoding="utf-8")
            cls.alias_results[case] = run_scan(modules=[rd / "Extractor.psm1", rd / "AliasAttr.psm1", rd / "Clean.psm1", rd / "Dirty.psm1"],
                                               splice_sources=[rd / "gen.ps1"])

    def call_findings(self, name: str) -> list[dict]:
        return [f for f in self.result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and f"'{name}'" in f["text"]]

    def bound(self, name: str) -> list[str]:
        return sorted(s["module"].rsplit("/", 1)[-1] for s in self.result["spliced"] if s["name"] == name)

    def test_an_engine_value_that_escapes_its_containment_makes_the_call_unproven(self) -> None:
        for name in self.CALLS:
            with self.subTest(name=name):
                found = self.call_findings(name)
                self.assertEqual([f["token"] for f in found], ["unproven-binding"], f"{name}\n" + describe(self.result["splicedViolations"]))
                self.assertEqual(self.bound(name), [], f"{name}: a module was scanned in place of the one runtime reads")

    def test_a_contained_engine_value_leaves_the_call_bound(self) -> None:
        for name in self.CONTROLS:
            with self.subTest(name=name):
                self.assertEqual(self.call_findings(name), [], describe(self.result["splicedViolations"]))
                self.assertEqual(self.bound(name), ["Extractor.psm1"])

    def test_an_alias_attribute_on_a_module_function_replaces_an_evaluated_command(self) -> None:
        for case, result in self.alias_results.items():
            with self.subTest(case=case):
                calls = [f for f in result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and "Probe" in f["text"]]
                self.assertEqual([f["token"] for f in calls], ["unproven-binding"], describe(result["splicedViolations"]))
                self.assertEqual([s for s in result["spliced"] if s["name"] == "Probe"], [], f"{case}: a module was scanned in place of the one runtime reads")

    def test_r1_pass2_a5_a_partial_namespace_alias_attribute_on_a_source_function_is_a_shadow(self) -> None:
        for name in self.SHADOWS:
            with self.subTest(name=name):
                found = [f for f in self.result["splicedViolations"] if f["rule"] == "splice" and f["source"].endswith(f"gen-{name}.ps1") and "shadows it" in f["reason"]]
                self.assertTrue(found, describe(self.result["splicedViolations"]))

    def test_r1_pass2_a6_a9_template_only_scans_judge_the_modules_and_apply_s2(self) -> None:
        """r1 adversary pass 2: A6 (no -SpliceSource: a module's runtime code still gets its finding) and A9 (a .ps1 template is parsed under
        a .ps1 name, so the S2 shape the control rows hold stays contained in a template too)."""
        with tempfile.TemporaryDirectory(prefix="attr3-engine-a6-") as tmp:
            td = _long_path(Path(tmp))
            (td / "M.psm1").write_text("Invoke-Expression 'Write-Output 7'\n", encoding="utf-8")
            (td / "T.ps1").write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\nGet-Date\n", encoding="utf-8")
            a6 = run_scan(templates=[td / "T.ps1"], modules=[td / "M.psm1"])
            (td / "N.psm1").write_text("function Probe {\n    Get-Date\n}\n", encoding="utf-8")
            (td / "S2.ps1").write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\nfunction LocalFn { 1 }\nfunction Take([scriptblock[]]$Function) { @($Function).Count }\n"
                                       "$n = Take @(${function:LocalFn})\n", encoding="utf-8")
            a9 = run_scan(templates=[td / "S2.ps1"], modules=[td / "N.psm1"])
        self.assertTrue([v for v in a6["violations"] if v["rule"] == "unproven-binding" and v["source"].endswith("M.psm1")], json.dumps(a6["violations"], indent=2))
        self.assertEqual([v for v in a9["violations"] if v["rule"] == "unproven-binding"], [], json.dumps(a9["violations"], indent=2))

    def test_r1_pass2_a7_chained_reductions_and_many_carriers_stay_linear(self) -> None:
        """r1 adversary pass 2 A7, verbatim shapes: $p<i> = $p<i-1> + $p<i-1> (each link read twice: exponential without a per-tree memo) and
        n distinct `$c<i> = Get-Command Get-Date` (n full-tree route walks without the route census)."""
        with tempfile.TemporaryDirectory(prefix="attr3-engine-a7-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            chain = "$p0 = ''\n" + "".join(f"$p{i} = $p{i - 1} + $p{i - 1}\n" for i in range(1, ENGINE_CHAIN_LINKS + 1))
            (td / "gen-chain.ps1").write_text(chain + f"Get-ChildItem -LiteralPath ('C:\\Windows' + $p{ENGINE_CHAIN_LINKS}) | Out-Null\n"
                                              "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            (td / "gen-carriers.ps1").write_text("".join(f"$c{i} = Get-Command Get-Date\n" for i in range(1, ENGINE_DISTINCT_CARRIERS + 1))
                                                 + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            started = time.monotonic()
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / "gen-chain.ps1", td / "gen-carriers.ps1"])
            elapsed = time.monotonic() - started
        callers = sorted(c.rsplit("/", 1)[-1] for s in result["spliced"] if s["name"] == "Probe" for c in s["callers"])
        self.assertEqual(callers, ["gen-carriers.ps1", "gen-chain.ps1"], describe(result["splicedViolations"]))
        self.assertLess(elapsed, ENGINE_LINEAR_PIN_SECONDS, f"the chain and the carriers took {elapsed:.0f}s")

    def test_r1_a4_a_module_prefix_the_scan_cannot_read_reaches_a_template(self) -> None:
        """r1 adversary A4, verbatim: templates were scanned before the module trees were read, so a -ModulePath module's unreadable
        -Prefix (which may rename any command into a variable cmdlet) never reached a template's binding proof."""
        with tempfile.TemporaryDirectory(prefix="attr3-engine-a4-") as tmp:
            td = _long_path(Path(tmp))
            (td / "M.psm1").write_text("$prefix = 'Demo'\nImport-Module Microsoft.PowerShell.Utility -Prefix $prefix\n", encoding="utf-8")
            (td / "T.ps1").write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\nGet-Date\n", encoding="utf-8")
            result = run_scan(templates=[td / "T.ps1"], modules=[td / "M.psm1"])
            (td / "N.psm1").write_text("Import-Module Microsoft.PowerShell.Utility -Prefix Demo\n", encoding="utf-8")
            control = run_scan(templates=[td / "T.ps1"], modules=[td / "N.psm1"])
        # The template's own finding (the module's own per-module finding, r1 pass 2 A6, is asserted separately).
        found = [v for v in result["violations"] if v["rule"] == "unproven-binding" and v["source"].endswith("T.ps1")]
        self.assertEqual(len(found), 1, json.dumps(result["violations"], indent=2))
        self.assertIn("-Prefix", found[0]["reason"])
        self.assertEqual(control["violations"], [], "a constant module prefix is read, not refused")

    def test_r1_a5_repeated_provider_path_reductions_stay_linear(self) -> None:
        """r1 adversary A5: each of n `Get-ChildItem -LiteralPath $p` reductions ran full-tree binding checks (quadratic in the source).
        The single-binding proof is now deferred to a value on a provider drive and memoized per tree, so n = 1600 scans inside the bound."""
        with tempfile.TemporaryDirectory(prefix="attr3-engine-a5-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (td / "gen.ps1").write_text("$p = 'C:\\Windows'\n" + "Get-ChildItem -LiteralPath $p | Out-Null\n" * ENGINE_LINEAR_COPIES
                                        + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            started = time.monotonic()
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / "gen.ps1"])
            elapsed = time.monotonic() - started
        self.assertEqual([s["name"] for s in result["spliced"]], ["Probe"], describe(result["splicedViolations"]))
        self.assertLess(elapsed, ENGINE_LINEAR_PIN_SECONDS, f"{ENGINE_LINEAR_COPIES} reductions took {elapsed:.0f}s")

    def test_r2_p3_a9_a_module_prefix_behind_its_own_nested_alias_reaches_a_template(self) -> None:
        """r1 adversary pass 3 A9, verbatim: a module's -Prefix behind its own alias of Import-Module inside a function is unreadable
        whichever tree asks for the prefixes first."""
        with tempfile.TemporaryDirectory(prefix="attr3-engine-p3a9-") as tmp:
            td = _long_path(Path(tmp))
            (td / "T.ps1").write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\nGet-Date\n", encoding="utf-8")
            (td / "M.psm1").write_text("function Setup { Set-Alias IA Import-Module; $p = 'Review'; IA Microsoft.PowerShell.Utility -Prefix $p }\nSetup\n", encoding="utf-8")
            a9 = run_scan(templates=[td / "T.ps1"], modules=[td / "M.psm1"])
        found = [v for v in a9["violations"] if v["rule"] == "unproven-binding" and v["source"].endswith("T.ps1")]
        self.assertEqual(len(found), 1, json.dumps(a9["violations"], indent=2))
        self.assertIn("-Prefix", found[0]["reason"])

    def test_r2_p3_a16_a_ps1_helper_on_module_path_keeps_s2(self) -> None:
        """r1 adversary pass 3 A16, verbatim: a .ps1 helper on -ModulePath is parsed under its own name, so S2 holds in it."""
        with tempfile.TemporaryDirectory(prefix="attr3-engine-p3a16-") as tmp:
            td = _long_path(Path(tmp))
            (td / "T.ps1").write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\nGet-Date\n", encoding="utf-8")
            (td / "Helpers.ps1").write_text("function LocalProbe { 7 }\nfunction Take([scriptblock[]]$Function) { @($Function).Count }\n$n = Take @(${function:LocalProbe})\n", encoding="utf-8")
            a16 = run_scan(templates=[td / "T.ps1"], modules=[td / "Helpers.ps1"])
        self.assertEqual([v for v in a16["violations"] if v["rule"] == "unproven-binding"], [], json.dumps(a16["violations"], indent=2))

    def test_r2_p4_a8_a_body_spliced_from_a_ps1_helper_keeps_s2(self) -> None:
        """r2 adversary pass 4 A8, verbatim: the body the extractor splices out of a .ps1 helper is re-parsed under the helper's .ps1 name,
        so the colon-form S2 shape inside it stays contained (its module pass already was)."""
        with tempfile.TemporaryDirectory(prefix="attr3-engine-p4a8-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module([]), encoding="utf-8")
            (td / "Helpers.ps1").write_text("function Probe {\n    function LocalProbe { 7 }\n    function Take([scriptblock]$Block) { $Block -is [scriptblock] }\n"
                                            "    $ok = Take -Block:${function:LocalProbe}\n}\n", encoding="utf-8")
            (td / "gen.ps1").write_text(f"Import-Module '{td / 'Extractor.psm1'}'\n$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{td / 'Helpers.ps1'}'\n", encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1", td / "Helpers.ps1"], splice_sources=[td / "gen.ps1"])
        self.assertEqual([s["name"] for s in result["spliced"]], ["Probe"], describe(result["splicedViolations"]))
        self.assertEqual([f for f in result["splicedViolations"] if f["token"] == "unproven-binding"], [], describe(result["splicedViolations"]))

    def scan_seconds(self, td: Path, name: str, body: str, bound: bool = True) -> float:
        (td / f"{name}.ps1").write_text(body + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
        started = time.monotonic()
        result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"{name}.ps1"])
        elapsed = time.monotonic() - started
        # r3: a shape the scan refuses by design (a -Prefix chain past ENGINE_PEEL_LIMIT) is timed too; it must refuse, not bind.
        self.assertEqual([s["name"] for s in result["spliced"]], ["Probe"] if bound else [], f"{name}\n" + describe(result["splicedViolations"]))
        return elapsed

    def test_r2_p3_a10_a11_a17_cost_grows_linearly_in_each_input_class(self) -> None:
        """r1 adversary pass 3, verbatim shapes, each at n and 4n: A10 n distinct carriers next to ONE unrelated Set-Variable (n whole-tree
        route walks), A11 the zero-padded doubling chain (the transitive dependency set copied per link), A17 n distinct Import-Module
        -Prefix values next to n commands (a prefix scan per command). The scaling-ratio pin: the time above an empty scan at 4n is under
        ENGINE_SCALING_RATIO times the time at n (4 for linear cost, 16 for quadratic)."""
        n = ENGINE_SCALING_N
        shapes = {
            "a10": lambda k: "Set-Variable -Name unrelated -Value 1\n" + "".join(f"$c{i:04d} = Get-Command Get-Date\n" for i in range(1, k + 1)),
            "a11": lambda k: "$p0000 = ''\n" + "".join(f"$p{i:04d} = $p{i - 1:04d} + $p{i - 1:04d}\n" for i in range(1, k + 1))
                             + f"Get-ChildItem -LiteralPath ('C:\\Windows' + $p{k:04d}) | Out-Null\n",
            "a17": lambda k: "".join(f"Import-Module Microsoft.PowerShell.Utility -Prefix P{i:04d}\n" for i in range(1, k + 1)) + "Get-Date\n" * k,
            # r2 adversary pass 4 A6: a chain whose root is bound twice (the closure proof FAILS), read k times.
            "p4a6": lambda k: "function LocalProbe { 7 }\n$p0000 = 'function:LocalProbe'\nSet-Variable -Name p0000 -Value 'function:LocalProbe'\n"
                              + "".join(f"$p{i:04d} = $p{i - 1:04d} + ''\n" for i in range(1, k + 1)) + f"Get-Item -LiteralPath $p{k:04d}\n" * k,
            # r2 adversary pass 4 A7: one prefix X and a command Get-<k X>Date (each unprefixing strips one X).
            "p4a7": lambda k: "Import-Module Microsoft.PowerShell.Utility -Prefix X\n" + f"function Get-{'X' * k}Date {{ 7 }}\n$v = Get-{'X' * k}Date\n",
            # r2 adversary pass 5 A2 (= pass 4 A5), verbatim: n constant-name Set-Variable commands next to n distinct carriers (each
            # carrier's route proof read every Set-Variable).
            "p5a2": lambda k: "".join(f"Set-Variable -Name unrelated{i:04d} -Value 1\n" for i in range(1, k + 1))
                              + "".join(f"$c{i:04d} = Get-Command Get-Date\n" for i in range(1, k + 1)),
        }
        # r3 (r2 adversary pass 5 A1): p4a7 peels past ENGINE_PEEL_LIMIT at n and 4n, so the scan refuses it; it is still timed.
        refused = {"p4a7"}
        with tempfile.TemporaryDirectory(prefix="attr3-engine-scale-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            empty = min(self.scan_seconds(td, f"empty{k}", "") for k in range(2))
            for label, shape in shapes.items():
                with self.subTest(shape=label):
                    small = max(self.scan_seconds(td, f"{label}-n", shape(n), label not in refused) - empty, ENGINE_SCALING_FLOOR_SECONDS)
                    large = max(self.scan_seconds(td, f"{label}-4n", shape(4 * n), label not in refused) - empty, 0.0)
                    self.assertLess(large / small, ENGINE_SCALING_RATIO, f"{label}: {small:.1f}s above empty at n={n}, {large:.1f}s at 4n")

    def test_r3_p5_a1_a_prefix_chain_past_the_peel_limit_fails_closed(self) -> None:
        """r2 adversary pass 5 A1: one prefix X and a command Get-<k X>Date made every peel copy the rest of the name (k^2 characters). The
        peel now walks offsets into the name and stops past ENGINE_PEEL_LIMIT names; a name past it makes the merged prefixes unreadable
        (the -Prefix problem every route reads), and a reduced `& $name` past it is runtime code. At or under the limit nothing changes."""
        rows = {
            "under": (ENGINE_PEEL_LIMIT - 1, "function Get-{x}Date {{ 7 }}\n$v = Get-{x}Date\n", True),
            "at": (ENGINE_PEEL_LIMIT, "function Get-{x}Date {{ 7 }}\n$v = Get-{x}Date\n", False),
            "literal": (4 * ENGINE_SCALING_N, "function Get-{x}Date {{ 7 }}\n$v = Get-{x}Date\n", False),
            "alias-target": (4 * ENGINE_SCALING_N, "function Get-{x}Date {{ 7 }}\nSet-Alias Short Get-{x}Date\n$v = Short\n", False),
            "reduced": (4 * ENGINE_SCALING_N, "$name = 'Get-{x}Date'\n$v = & $name\n", False),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-engine-p5a1-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, (k, body, _) in rows.items():
                (td / f"peel-{label}.ps1").write_text("Import-Module Microsoft.PowerShell.Utility -Prefix X\n" + body.format(x="X" * k)
                                                      + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"peel-{label}.ps1" for label in rows])
        for label, (k, _, bound) in rows.items():
            with self.subTest(row=label, k=k):
                calls = [f for f in result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and f["source"].endswith(f"peel-{label}.ps1")]
                self.assertEqual([f["token"] for f in calls], [] if bound else ["unproven-binding"], describe(result["splicedViolations"]))

    def test_r2_p3_a12_a_format_bounds_its_length_before_it_builds_the_string(self) -> None:
        """r1 adversary pass 3 A12: `'{0,W}' -f 'x'` was built in full before the 4096-character check. ENGINE_WIDE_COPIES copies at
        W = ENGINE_WIDE_WIDTH must cost what the same copies at W = 20 cost (the bound is computed first), and the boundary widths
        4095, 4096 and 4097 on a function: path keep the call an unproven binding (a value past the limit still fails closed)."""
        with tempfile.TemporaryDirectory(prefix="attr3-engine-a12-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            narrow = self.scan_seconds(td, "narrow", f"Get-ChildItem -LiteralPath ('{'{0,20}' * ENGINE_WIDE_ITEMS}' -f 'x') | Out-Null\n" * ENGINE_WIDE_COPIES)
            wide_format = f"{{0,{ENGINE_WIDE_WIDTH}}}" * ENGINE_WIDE_ITEMS
            wide = self.scan_seconds(td, "wide", f"Get-ChildItem -LiteralPath ('{wide_format}' -f 'x') | Out-Null\n" * ENGINE_WIDE_COPIES)
            sources = []
            for width in (4095, 4096, 4097):
                (td / f"edge{width}.ps1").write_text("function LocalProbe { 7 }\n"
                                                     f"Get-Item -LiteralPath ('{{0,{width}}}' -f 'function:LocalProbe')\n"
                                                     "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
                sources.append(td / f"edge{width}.ps1")
            edges = run_scan(modules=[td / "Extractor.psm1"], splice_sources=sources)
        self.assertLess(wide - narrow, ENGINE_WIDE_EXTRA_SECONDS, f"{ENGINE_WIDE_COPIES} formats at width {ENGINE_WIDE_WIDTH}: {wide:.1f}s against {narrow:.1f}s at width 20")
        for width in (4095, 4096, 4097):
            with self.subTest(width=width):
                calls = [f for f in edges["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and f["source"].endswith(f"edge{width}.ps1")]
                self.assertEqual([f["token"] for f in calls], ["unproven-binding"], describe(edges["splicedViolations"]))

    @staticmethod
    def call_tokens(result: dict, leaf: str) -> list[str]:
        """The tokens of the extractor-call findings (rule splice, no function) of the source whose file name IS leaf (r14 pass 1 A5: a
        match on the name's ending also read 'long-plus.ps1' for 'plus.ps1')."""
        return [f["token"] for f in result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and
                re.split(r"[\\/]", f["source"])[-1] == leaf]

    def test_r5_p6_a1_a_format_with_any_unicode_digit_is_bounded_without_aborting_the_scan(self) -> None:
        """r4b adversary pass 6 A1 (property): '\\d' in the format bound matched every Unicode Nd digit and [long] threw outside the
        reduction's catch, so `'{0:<U+0660>}' -f 5` ended the whole scan before its verdict. Generated inputs: the zero and the nine of
        EVERY decimal-digit block Python's unicodedata knows, plus ASCII, each in a format specifier, an alignment and an item index of a
        command name and an item-read path. The oracle is PowerShell's own -f, run once per row in pwsh: a row whose format runs as
        Invoke-Expression must be refused (unproven-binding), a row that runs as Get-Date or reads a C:\\Windows path must bind, and a row
        whose format throws at run time runs nothing (either verdict is sound). Every batch must finish with its verdict."""
        import unicodedata
        samples = ["0", "9"] + [chr(c) for c in range(0x80, 0x110000) if unicodedata.category(chr(c)) == "Nd" and unicodedata.decimal(chr(c)) == 0]
        self.assertGreater(len(samples), 50, "the generator should sample every decimal-digit block")
        # (format, argument) per shape; the command shapes run `& (<format> -f <argument>)`.
        shapes = {
            "iex-spec": ("Invoke-Expressio{{0:{d}}}", "n"), "iex-align": ("Invoke-Expressio{{0,{d}}}", "n"), "iex-index": ("Invoke-Expressio{{{d}}}", "n"),
            "date-spec": ("Get-Dat{{0:{d}}}", "e"), "date-align": ("Get-Dat{{0,{d}}}", "e"), "date-index": ("Get-Dat{{{d}}}", "e"),
            "path": ("C:\\Windows\\{{0:{d}}}.txt", "5"),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-engine-r5a1-") as tmp:
            td = _long_path(Path(tmp))
            rows = {f"d{i:03d}-{label}.ps1": (fmt.format(d=digit), argument) for i, digit in enumerate(samples) for label, (fmt, argument) in shapes.items()}
            (td / "rows.json").write_text(json.dumps(rows), encoding="utf-8")
            (td / "oracle.ps1").write_text("$rows = Get-Content -LiteralPath $args[0] -Raw -Encoding utf8 | ConvertFrom-Json\n$out = [ordered]@{}\n"
                                           "foreach ($p in $rows.PSObject.Properties) { $out[$p.Name] = try { $p.Value[0] -f $p.Value[1] } catch { $null } }\n"
                                           "$out | ConvertTo-Json -Compress\n", encoding="utf-8")
            oracle = run_bounded([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(td / "oracle.ps1"), str(td / "rows.json")], PROBE_TIMEOUT_SECONDS)
            self.assertEqual(oracle.returncode, 0, oracle.stderr)
            runtime = json.loads(oracle.stdout)
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            sources = []
            for leaf, (fmt, argument) in rows.items():
                quoted = fmt.replace("'", "''")
                body = (f"Get-Content -LiteralPath ('{quoted}' -f {argument}) -ErrorAction SilentlyContinue | Out-Null\n" if leaf.endswith("-path.ps1")
                        else f"& ('{quoted}' -f '{argument}') 'Write-Output 7'\n")
                (td / leaf).write_text(body + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
                sources.append(td / leaf)
            # The verbatim A1 input (it runs the tree's own Get-Value<U+0660>): the scan must finish with a verdict for it.
            (td / "a1-verbatim.ps1").write_text("function Get-Value\u0660 { 7 }\n& ('Get-Value{0:\u0660}' -f 5)\n$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            sources.append(td / "a1-verbatim.ps1")
            # Batches keep each -SpliceSource list under the Windows command-line limit.
            got = {}
            for at in range(0, len(sources), 120):
                result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=sources[at:at + 120])
                for source in sources[at:at + 120]:
                    got[source.name] = self.call_tokens(result, source.name)
        self.assertIn(got["a1-verbatim.ps1"], ([], ["unproven-binding"]))
        # Soundness, every digit: a row that runs Invoke-Expression is refused. Precision, the class the scan reads (ASCII digits) and
        # every path row (an unread path off the engine drives cannot spell one): a row that runs Get-Date or reads a C:\Windows path
        # binds. A command name with a digit outside ASCII has no value here, so it fails closed whatever it runs.
        expected = {}
        for leaf, value in runtime.items():
            if value == "Invoke-Expression":
                expected[leaf] = ["unproven-binding"]
            elif leaf.endswith("-path.ps1") and (value or "").startswith("C:\\Windows\\"):
                expected[leaf] = []
            elif value == "Get-Date" and samples[int(leaf[1:4])].isascii():
                expected[leaf] = []
        self.assertIn("d000-iex-spec.ps1", expected)
        self.assertIn("d000-date-spec.ps1", expected)
        self.assertGreater(len([leaf for leaf in expected if "-iex-" in leaf]), len(samples), "the oracle should run most iex rows as Invoke-Expression")
        wrong = sorted((leaf, ascii(runtime[leaf]), got[leaf], want) for leaf, want in expected.items() if got[leaf] != want)
        self.assertEqual(wrong, [], "rows whose verdict differs from the run-time oracle (row, run-time value, got, expected):\n" + "\n".join(map(str, wrong[:60])))

    def count_above_empty(self, td: Path, name: str, body: str, counter: tuple[str, ...], empty: dict) -> int:
        (td / f"{name}.ps1").write_text(body + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
        result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"{name}.ps1"], cost_counters=True)
        self.assertEqual([s["name"] for s in result["spliced"]], ["Probe"], f"{name}\n" + describe(result["splicedViolations"]))
        return sum(int(result["costCounters"][c]) - int(empty[c]) for c in counter)

    def test_r5_p6_a2_a3_a6_operation_counts_grow_linearly_in_each_input_class(self) -> None:
        """r4b adversary pass 6, verbatim shapes, each at n, 2n and 4n, pinned by operation COUNTS through the scanner's -CostCounters seam
        (never wall-clock time). A2: n quoted 'variable:unrelated<i>' strings next to n distinct S3 carriers (each carrier's route proof
        read every string: routeNodes). A3: n Import-Module -Prefix values X .. X^n next to a long Get-Y..YDate called n times (each call
        copied a substring per prefix length: prefixSteps). A6: `& ($cmd + '' + ... )` with n `+ ''` (each '+' re-folded its left subtree:
        constantVisits + reduceVisits). Linear cost doubles per doubling; quadratic quadruples."""
        n = ENGINE_COUNT_N
        shapes = {
            "a2": (("routeNodes",), lambda k: "".join(f"$null = 'variable:unrelated{i:04d}'\n" for i in range(1, k + 1))
                                              + "".join(f"$c{i:04d} = Get-Command Get-Date\n" for i in range(1, k + 1))),
            "a3": (("prefixSteps",), lambda k: "".join(f"Import-Module Microsoft.PowerShell.Utility -Prefix {'X' * i}\n" for i in range(1, k + 1))
                                               + f"function Get-{'Y' * k}Date {{ 7 }}\n" + f"$v = Get-{'Y' * k}Date\n" * k),
            "a6": (("constantVisits", "reduceVisits"), lambda k: "$cmd = 'Get-Date'\n$v = & ($cmd" + " + ''" * k + ")\n"),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-engine-r5count-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (td / "empty.ps1").write_text("$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            empty = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / "empty.ps1"], cost_counters=True)["costCounters"]
            for label, (counter, shape) in shapes.items():
                with self.subTest(shape=label):
                    counts = [self.count_above_empty(td, f"{label}-{m}n", shape(m * n), counter, empty) for m in (1, 2, 4)]
                    self.assertGreater(counts[0], 0, f"{label}: the seam counted nothing at n={n}")
                    self.assertLessEqual(counts[1] / counts[0], ENGINE_COUNT_DOUBLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")
                    self.assertLessEqual(counts[2] / counts[0], ENGINE_COUNT_QUADRUPLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")

    def test_r5_p6_a4_out_null_with_a_separated_constant_value_is_the_discard(self) -> None:
        """r4b adversary pass 6 A4, verbatim: `Get-Command Get-Date | Out-Null -ErrorAction Stop` (a separated value) was an escape while the
        colon form was not. Out-Null's elements are now bound as Out-Null binds them. Controls that stay escapes: a variable parameter, a
        value that is not a constant, a stray positional value and a splat."""
        rows = {
            "separated": ("Get-Command Get-Date | Out-Null -ErrorAction Stop\n", []),
            "colon": ("Get-Command Get-Date | Out-Null -ErrorAction:Stop\n", []),
            "bare": ("Get-Command Get-Date | Out-Null\n", []),
            "switch": ("Get-Command Get-Date | Out-Null -Verbose\n", []),
            "outvariable": ("Get-Command Get-Date | Out-Null -OutVariable kept\n", ["unproven-binding"]),
            "computed": ("$mode = Get-Random\nGet-Command Get-Date | Out-Null -ErrorAction $mode\n", ["unproven-binding"]),
            "positional": ("Get-Command Get-Date | Out-Null Stop\n", ["unproven-binding"]),
            "splat": ("$s = @{}\nGet-Command Get-Date | Out-Null @s\n", ["unproven-binding"]),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-engine-r5a4-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, (body, _) in rows.items():
                (td / f"a4-{label}.ps1").write_text(body + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"a4-{label}.ps1" for label in rows])
        for label, (_, want) in rows.items():
            with self.subTest(row=label):
                self.assertEqual(self.call_tokens(result, f"a4-{label}.ps1"), want, describe(result["splicedViolations"]))

    def test_r5_p6_a5_an_alias_of_an_item_read_binds_by_its_path_operands(self) -> None:
        """r4b adversary pass 6 A5, verbatim: `Set-Alias Read-Fixture Get-Content` made the name counts differ, so -Delimiter
        'function:RecordSeparator' was read as a path. An alias the tree defines now runs its item cmdlet. Controls that stay refused: the
        alias reading a function: path, and an alias name that is also a function of the tree (which one runs is not fixed here)."""
        tail = " -Delimiter 'function:RecordSeparator' -ErrorAction SilentlyContinue\nWrite-Output $text\n"
        rows = {
            "alias": ("Set-Alias Read-Fixture Get-Content\n$text = Read-Fixture -LiteralPath 'C:\\Windows\\win.ini'" + tail, []),
            "stock": ("$text = Get-Content -LiteralPath 'C:\\Windows\\win.ini'" + tail, []),
            "alias-engine-path": ("function LocalProbe { 7 }\nSet-Alias Read-Fixture Get-Content\n$text = Read-Fixture -LiteralPath 'function:LocalProbe'\nWrite-Output $text\n", ["unproven-binding"]),
            "alias-and-function": ("function Read-Fixture { param($LiteralPath, $Delimiter, $ErrorAction) Get-Item -LiteralPath $Delimiter }\n"
                                   "Set-Alias Read-Fixture Get-Content\n$text = Read-Fixture -LiteralPath 'C:\\Windows\\win.ini'" + tail, ["unproven-binding"]),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-engine-r5a5-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, (body, _) in rows.items():
                (td / f"a5-{label}.ps1").write_text(body + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"a5-{label}.ps1" for label in rows])
        for label, (_, want) in rows.items():
            with self.subTest(row=label):
                self.assertEqual(self.call_tokens(result, f"a5-{label}.ps1"), want, describe(result["splicedViolations"]))

    def test_r5_p7_a1_to_a8_each_verbatim_input_gets_its_sound_verdict(self) -> None:
        """r5 adversary pass 7 (on 37acf328), verbatim inputs. Refused: A1 a defaults marker folded past the 4096-character limit (and
        its 4095-4097 controls), A3 a function: path piped into Get-Item / Get-ChildItem, A4 a tree function named Get-Content that reads
        its -Delimiter, A5 text stored in a [scriptblock] variable, A6 a [string]-cast block handed to Start-Job, A7 a dashless imported
        alias renamed by a dashed -Prefix into Get-Module. Bound: A2 a numeric format on a C:\\Windows path, the A5 literal-block control,
        and A8 a long-s prefix (OrdinalIgnoreCase keeps U+017F apart from S, so Get-SModule is not Get-Module)."""
        rows = {
            "a1-4103": ("$marker = '" + "x" * 4094 + "PS' + 'Default'\n", ["unproven-binding"]),
            **{f"a1-{n + 9}": ("$marker = '" + "x" * n + "PS' + 'Default'\n", ["unproven-binding"]) for n in (4086, 4087, 4088)},
            "a2": ("Get-Item -LiteralPath ('C:\\Windows\\" + "{0:F0}" * 16 + "' -f 1e300) -ErrorAction SilentlyContinue | Out-Null\n", []),
            "a3-item": ("function ReviewLocalProbe { 7 }\n('fun' + 'ction:ReviewLocalProbe') | Get-Item\n", ["unproven-binding"]),
            "a3-childitem": ("function ReviewLocalProbe { 7 }\n('fun' + 'ction:ReviewLocalProbe') | Get-ChildItem\n", ["unproven-binding"]),
            "a4": ("function LocalProbe { 7 }\nfunction Get-Content { param($LiteralPath, $Delimiter) Microsoft.PowerShell.Management\\Get-Item -LiteralPath $Delimiter }\n"
                   "Get-Content -LiteralPath ignored -Delimiter 'function:LocalProbe'\n", ["unproven-binding"]),
            "a5-text": ("[scriptblock]$b = 'Write-Output 7'\n", ["unproven-binding"]),
            "a5-second-store": ("[scriptblock]$b = { Write-Output 7 }\n$b = 'Write-Output 8'\n", ["unproven-binding"]),
            "a5-literal": ("[scriptblock]$b = { Write-Output 7 }\n", []),
            "a6": ("Start-Job ([string]{.\\Fixture.ps1})\n", ["unproven-binding"]),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-engine-r5p7-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, (body, _) in rows.items():
                (td / f"p7-{label}.ps1").write_text(body + "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"p7-{label}.ps1" for label in rows])
            (td / "Aliases.psm1").write_text("Set-Alias ReadFixture Get-Module\nExport-ModuleMember -Alias ReadFixture\n", encoding="utf-8")
            (td / "p7-a7.ps1").write_text(f"Import-Module '{td / 'Aliases.psm1'}' -Prefix 'Review-'\nReview-ReadFixture\n"
                                          "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            a7 = run_scan(modules=[td / "Extractor.psm1", td / "Aliases.psm1"], splice_sources=[td / "p7-a7.ps1"])
            (td / "P.psm1").write_text("function Get-Module { 7 }\nExport-ModuleMember -Function Get-Module\n", encoding="utf-8")
            (td / "p7-a8.ps1").write_text(f"Import-Module '{td / 'P.psm1'}' -Prefix '\u017f'\nfunction Get-SModule {{ 9 }}\n$v = Get-SModule\n"
                                          "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            a8 = run_scan(modules=[td / "Extractor.psm1", td / "P.psm1"], splice_sources=[td / "p7-a8.ps1"])
        for label, (_, want) in rows.items():
            with self.subTest(row=label):
                self.assertEqual(self.call_tokens(result, f"p7-{label}.ps1"), want, describe(result["splicedViolations"]))
        with self.subTest(row="a7"):
            self.assertEqual(self.call_tokens(a7, "p7-a7.ps1"), ["unproven-binding"], describe(a7["splicedViolations"]))
        with self.subTest(row="a8"):
            self.assertEqual(self.call_tokens(a8, "p7-a8.ps1"), [], describe(a8["splicedViolations"]))

    def test_the_data_member_allowlist_and_the_header_block_are_pinned(self) -> None:
        text = SCANNER.read_text(encoding="ascii")
        members = ", ".join(f"'{m}'" for m in ENGINE_DATA_MEMBERS)
        self.assertIn(f"$script:engineDataMembers = @({members})", text)
        header = text.split("[CmdletBinding()]", 1)[0]
        flat = re.sub(r"\s*\n#\s*", " ", header)
        for needle in ("ENGINE-VALUE CONTAINMENT", "S1", "S2", "S3", "S4", "ESCAPE", "run-time-built path", "ATTR3-ENGINE-TYPE-CONTAINMENT-1"):
            self.assertIn(needle, flat, f"the scan header no longer states: {needle}")


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanGuardContractTests(unittest.TestCase):
    """r7, the declared guard contract (Parser clause): a name list that is not literal, a module path that cannot be resolved, an unreadable
    input file (missing or locked) and a parse error fail closed, never a silent pass. A parse error is a finding row; an input file the scan
    cannot open ends it with a non-zero exit and no verdict on stdout (run_scan refuses that, so no caller reads a clean verdict), or, for a
    splice source the parser itself fails to read, a 'splice' finding on that file. The name-list
    and module-path rows are pinned in SplicedBodyScanCoverageLimitTests (test_l2_a_name_list_that_is_an_expression_..., test_r7_a4_...,
    test_l2_a_module_path_off_the_scanners_module_list_..., test_l2_a_helper_defined_only_off_the_module_list_...)."""

    TEMPLATE = "$Work = Join-Path 'C:\\mlvtmp' $JobId\nGet-Date\n"
    MODULE = "function Probe {\n    param([string]$Name)\n    $x = @{ a = 1; b = @(1, 2) }\n    if ($Name) { Get-Date } else { (Get-Date).Year }\n}\n"

    def inputs(self, td: Path) -> dict:
        (td / "M.psm1").write_text(self.MODULE, encoding="utf-8")
        (td / "gen.ps1").write_text("$template = @'\n" + self.TEMPLATE + "'@\n", encoding="utf-8")
        (td / "T.ps1").write_text(self.TEMPLATE, encoding="utf-8")
        (td / "src.ps1").write_text("$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
        return {"generators": [td / "gen.ps1"], "templates": [td / "T.ps1"], "modules": [td / "M.psm1"], "splice_sources": [td / "src.ps1"]}

    def assert_fails_closed(self, args: dict, path: Path, what: str) -> None:
        """Either the scan ends with a non-zero exit and prints no verdict, or its verdict holds a finding on that very file (the parser
        reports a splice source it cannot read as a parse error, and the scan turns that into a 'splice' finding)."""
        proc = run_bounded(scan_command(**args), SCAN_TIMEOUT_SECONDS)
        if proc.returncode != 0:
            self.assertNotIn('"violations"', proc.stdout, f"{what}: the scan failed but printed a verdict")
            return
        verdict = json.loads(proc.stdout)
        on_file = [f for f in verdict["violations"] + verdict["splicedViolations"] if Path(f["source"]).name == path.name]
        self.assertTrue(on_file, f"{what}: the scan exited 0 with no finding on {path.name}\nstdout={proc.stdout}")

    def test_the_contract_fixture_scans_clean(self) -> None:
        """The control for the rows below: every input readable and parseable gives a clean verdict with Probe spliced."""
        with tempfile.TemporaryDirectory(prefix="attr3-r7-control-") as tmp:
            result = run_scan(**self.inputs(_long_path(Path(tmp))))
        self.assertEqual(result["violations"], [], json.dumps(result["violations"], indent=2))
        self.assertEqual(result["splicedViolations"], [], describe(result["splicedViolations"]))
        self.assertEqual([s["name"] for s in result["spliced"]], ["Probe"])

    def test_a_missing_input_file_of_any_kind_fails_closed(self) -> None:
        for kind in ("generators", "templates", "modules", "splice_sources"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory(prefix="attr3-r7-missing-") as tmp:
                td = _long_path(Path(tmp))
                args = self.inputs(td)
                args[kind] = [td / f"Missing-{kind}{args[kind][0].suffix}"]
                self.assert_fails_closed(args, args[kind][0], f"missing {kind}")

    def test_a_locked_input_file_of_any_kind_fails_closed(self) -> None:
        import msvcrt
        for kind in ("generators", "templates", "modules", "splice_sources"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory(prefix="attr3-r7-locked-") as tmp:
                td = _long_path(Path(tmp))
                args = self.inputs(td)
                path = args[kind][0]
                size = path.stat().st_size
                with open(path, "r+b") as handle:
                    msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, size)
                    try:
                        self.assert_fails_closed(args, path, f"locked {kind}")
                    finally:
                        handle.seek(0)
                        msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, size)

    def test_a_parse_error_in_a_template_body_or_splice_source_is_a_finding(self) -> None:
        with tempfile.TemporaryDirectory(prefix="attr3-r7-parse-") as tmp:
            td = _long_path(Path(tmp))
            args = self.inputs(td)
            (td / "T.ps1").write_text(self.TEMPLATE + "if ( {\n", encoding="utf-8")
            (td / "gen.ps1").write_text("$template = @'\n" + self.TEMPLATE + "$y = @(\n'@\n", encoding="utf-8")
            # The module parses, but the extractor's regex ends Probe's body at the '}' inside the here-string, so the BODY does not.
            (td / "M.psm1").write_text("function Probe {\n    $s = @'\n}\n'@\n    Get-Date\n}\n", encoding="utf-8")
            (td / "src.ps1").write_text("$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\nfunction Broken { if ( }\n", encoding="utf-8")
            result = run_scan(**args)
        parse = sorted(Path(v["source"]).name for v in result["violations"] if v["rule"] == "parse")
        self.assertEqual(sorted(set(parse)), ["T.ps1", "gen.ps1"], json.dumps(result["violations"], indent=2))
        body = [f for f in result["splicedViolations"] if f["rule"] == "parse" and f["function"] == "Probe"]
        self.assertTrue(body, describe(result["splicedViolations"]))
        source = [f for f in result["splicedViolations"] if f["rule"] == "splice" and f["source"].endswith("src.ps1") and "does not parse" in f["reason"]]
        self.assertTrue(source, describe(result["splicedViolations"]))

    def test_a_module_that_does_not_parse_is_a_finding_in_both_modes(self) -> None:
        """Pass 7 A13, now inside the declared contract: a -ModulePath module with a parse error was read through its partial tree and gave
        a clean verdict, because the module's parse errors were dropped (attr3_publish_write_scan.ps1:3274@88cef9e1)."""
        with tempfile.TemporaryDirectory(prefix="attr3-r7-module-") as tmp:
            td = _long_path(Path(tmp))
            args = self.inputs(td)
            (td / "M.psm1").write_text(self.MODULE + "function Broken { if ( }\n", encoding="utf-8")
            template_only = run_scan(templates=args["templates"], modules=args["modules"])
            spliced = run_scan(**args)
        found = [v for v in template_only["violations"] if v["rule"] == "parse" and v["source"].endswith("M.psm1")]
        self.assertTrue(found, json.dumps(template_only["violations"], indent=2))
        found = [f for f in spliced["splicedViolations"] if (f["rule"], f["token"]) == ("splice", "parse") and f["source"].endswith("M.psm1")]
        self.assertTrue(found, describe(spliced["splicedViolations"]))

    def test_module_parse_findings_match_the_powershell_parser_on_generated_truncations(self) -> None:
        """Differential (FIX-ROUND-CLASS-SWEEP-1 item 4): every prefix of a module, cut every few characters, is a generated input; the exact
        oracle is the PowerShell parser itself, asked once per file in a separate process. The scan reports a module parse finding for exactly
        the modules the oracle says do not parse, in both modes."""
        cut = 5
        with tempfile.TemporaryDirectory(prefix="attr3-r7-diff-") as tmp:
            td = _long_path(Path(tmp))
            args = self.inputs(td)
            modules = []
            for length in range(cut, len(self.MODULE) + 1, cut):
                module = td / f"Cut{length:03d}.psm1"
                module.write_text(self.MODULE[:length], encoding="utf-8")
                modules.append(module)
            oracle_script = td / "oracle.ps1"
            oracle_script.write_text(
                "param([string]$List)\n"
                "foreach ($p in $List -split ';') { $t = $null; $e = $null\n"
                "  $null = [System.Management.Automation.Language.Parser]::ParseInput([IO.File]::ReadAllText($p), $p, [ref]$t, [ref]$e)\n"
                "  Write-Output ((Split-Path -Leaf $p) + ' ' + @($e).Count) }\n", encoding="utf-8")
            oracle = run_bounded([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(oracle_script), ";".join(str(m) for m in modules)],
                                 PROBE_TIMEOUT_SECONDS)
            self.assertEqual(oracle.returncode, 0, oracle.stderr)
            broken = sorted(line.split(" ")[0] for line in oracle.stdout.splitlines() if line.strip() and line.split(" ")[1] != "0")
            self.assertTrue(0 < len(broken) < len(modules), f"the generated set must hold both classes: {oracle.stdout}")
            template_only = run_scan(templates=args["templates"], modules=modules)
            spliced = run_scan(templates=args["templates"], modules=modules, splice_sources=args["splice_sources"])
        self.assertEqual(sorted({Path(v["source"]).name for v in template_only["violations"] if v["rule"] == "parse"}), broken)
        self.assertEqual(sorted({Path(f["source"]).name for f in spliced["splicedViolations"] if (f["rule"], f["token"]) == ("splice", "parse")}), broken)


def add_prefix(name: str, prefix: str) -> str:
    """PowerShell's Import-Module -Prefix rename of one command name (ModuleCmdletBase.AddPrefixToCommandName): a name whose first dash
    is past its first character is Verb-Noun and becomes Verb-<prefix>Noun; any other name (no dash, or a leading dash) becomes
    <prefix><name>. test_r10_a4_the_forward_rename_rule_is_what_powershell_does pins this against PowerShell itself."""
    dash = name.find("-")
    return name[:dash + 1] + prefix + name[dash + 1:] if dash > 0 else prefix + name


def unprefixed_names(name: str, prefixes: list[str]) -> set[str]:
    """Exact oracle (r10, sol r9 pass 10 A4): every name m, compared ignoring case, from which a chain of renames add_prefix(m, p) over
    `prefixes` reaches `name`, `name` included. It inverts add_prefix one step at a time over whole NAMES, never offsets: m is a Verb-Noun
    preimage when the prefix sits right after the name's first dash (that dash past the first character), and a whole-name preimage when
    the prefix starts the name and m itself is not Verb-Noun. A prefix is a peel only when it ends strictly before the end of what is left."""
    seen, queue = {name.lower()}, [name]
    while queue:
        current = queue.pop()
        dash = current.find("-")
        for prefix in prefixes:
            low = prefix.lower()
            if dash > 0:
                rest = current[dash + 1:]
                # sol r10 pass 11 A1: the noun may be empty (`function Get-` under -Prefix X is Get-X), so a peel after the dash may
                # take all of what follows it; a whole-name peel must still leave a name.
                if len(prefix) <= len(rest) and rest.lower().startswith(low):
                    peeled = current[:dash + 1] + rest[len(prefix):]
                    if peeled.lower() not in seen:
                        seen.add(peeled.lower())
                        queue.append(peeled)
            if len(prefix) < len(current) and current.lower().startswith(low):
                peeled = current[len(prefix):]
                if peeled.find("-") <= 0 and peeled.lower() not in seen:
                    seen.add(peeled.lower())
                    queue.append(peeled)
    return seen


def peeled_name_count(name: str, prefixes: list[str]) -> int:
    """The number of DISTINCT names, the original aside, a chain of Import-Module -Prefix renames maps `name` back to (unprefixed_names).
    r10 (sol r9 pass 10 A4): the old oracle peeled a dashed name from its start too, whatever was left, and so counted names such as
    'XX-Date' for 'XXX-Date' under -Prefix X, which no rename reaches: X before a dashed name goes after its dash."""
    return len(unprefixed_names(name, prefixes)) - 1


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanR8SoundnessTests(unittest.TestCase):
    """r8, sol r7 (on 636811b8): P9-A4 the peel limit counts DISTINCT names; P8-A7 a parenthesized script block literal stays a literal;
    P9-A7 two -ModulePath files whose names differ only by case stay two modules; P9-A5/A6 the route proof and the prefix preprocessing
    scale linearly in each supported input class (operation COUNTS through -CostCounters, at n, 2n and 4n)."""

    CALL = "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n"

    @staticmethod
    def call_tokens(result: dict, leaf: str) -> list[str]:
        # r14 pass 1 A5: the source whose file name IS leaf, not every name that ends with it.
        return [f["token"] for f in result["splicedViolations"] if f["rule"] == "splice" and f["function"] == "" and
                re.split(r"[\\/]", f["source"])[-1] == leaf]

    def scan_rows(self, rows: dict, prefix: str) -> dict:
        with tempfile.TemporaryDirectory(prefix=prefix) as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, body in rows.items():
                (td / f"{label}.ps1").write_text(body + self.CALL, encoding="utf-8")
            return run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"{label}.ps1" for label in rows])

    def test_r8_p9_a4_the_peel_limit_counts_distinct_names_against_an_exact_oracle(self) -> None:
        """P9-A4 verbatim: prefix X- and a command name of 33 copies of X- then Date reaches 33 distinct names, but the two walks (after the
        first dash and from the start) each counted them and the splice was refused at 66 visits. Property: names built from the prefixes
        around the limit of 64, checked against peeled_name_count. A name past the limit is refused (unproven-binding); one at or under
        it binds. The literal verbatim input and its 32-copy control are rows too."""
        import random
        rng = random.Random(8)
        cases = [("X-", ["X-"], "X-" * k + "Date") for k in (1, 32, 33, 40, 63, 64, 65, 70)]
        cases += [("Ab", ["Ab"], "Ab" * k + "Date") for k in (32, 64, 65)]
        for index in range(10):
            tokens = [rng.choice(["X-", "Y-", "XY-"]) for _ in range(rng.randint(18, 40))]
            cases.append(("XY", ["X-", "Y-", "XY-"], "".join(tokens) + "Date"))
        rows, expected = {}, {}
        for index, (_, prefixes, name) in enumerate(cases):
            leaf = f"p{index:02d}"
            rows[leaf] = "".join(f"Import-Module Microsoft.PowerShell.Utility -Prefix {p}\n" for p in prefixes) + f"{name}\n"
            # r9: the original name is one of the limit's names, as test_r3_p5_a1 pins (63 peeled names bind, 64 do not).
            expected[leaf] = ["unproven-binding"] if peeled_name_count(name, prefixes) + 1 > ENGINE_PEEL_LIMIT else []
        self.assertIn(["unproven-binding"], expected.values(), "the generator should reach the limit")
        self.assertIn([], expected.values())
        result = self.scan_rows(rows, "attr3-r8-a4-")
        wrong = sorted((leaf, peeled_name_count(cases[int(leaf[1:])][2], cases[int(leaf[1:])][1]), self.call_tokens(result, f"{leaf}.ps1"), want)
                       for leaf, want in expected.items() if self.call_tokens(result, f"{leaf}.ps1") != want)
        self.assertEqual(wrong, [], "rows whose verdict differs from the oracle (row, distinct names, got, expected):\n" + "\n".join(map(str, wrong)))

    def test_r8_p8_a7_a_parenthesized_script_block_literal_keeps_its_classification(self) -> None:
        """P8-A7 verbatim: `$v = [scriptblock]({ 7 })` is the literal `[scriptblock]{ 7 }` PowerShell accepts both, but the scan looked
        only at the cast's immediate child. Controls that stay runtime code: text, a computed value, a [string] cast on the way, a list."""
        rows = {
            "bare": ("$v = [scriptblock]{ 7 }\n", []),
            "paren": ("$v = [scriptblock]({ 7 })\n", []),
            "paren3": ("$v = [scriptblock]((({ 7 })))\n", []),
            "typed-paren": ("[scriptblock]$v = ({ 7 })\n", []),
            "text": ("$v = [scriptblock]('Write-Output 7')\n", ["unproven-binding"]),
            "computed": ("$p = Get-Random\n$v = [scriptblock]($p)\n", ["unproven-binding"]),
            "string-cast": ("$v = [scriptblock]([string]{ 7 })\n", ["unproven-binding"]),
            "list": ("$v = [scriptblock](({ 7 }), 'x')\n", ["unproven-binding"]),
            "sub-expression": ("$v = [scriptblock]$({ 7 })\n", ["unproven-binding"]),
        }
        result = self.scan_rows({label: body for label, (body, _) in rows.items()}, "attr3-r8-a7-")
        for label, (_, want) in rows.items():
            with self.subTest(row=label):
                self.assertEqual(self.call_tokens(result, f"{label}.ps1"), want, describe(result["splicedViolations"]))

    @staticmethod
    def scanner_function_script(names: list[str]) -> str:
        """pwsh text that defines the named scanner functions (read from the scanner's own source by its parser), for a pure-logic probe."""
        return ("$t = $null; $e = $null\n"
                f"$ast = [System.Management.Automation.Language.Parser]::ParseFile('{SCANNER}', [ref]$t, [ref]$e)\n"
                f"foreach ($n in @({', '.join(repr(n) for n in names)})) {{\n"
                "  $f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq $n }, $true)\n"
                "  if ($null -eq $f) { throw \"the scanner defines no function $n\" }\n"
                "  . ([scriptblock]::Create($f.Extent.Text))\n}\n")

    def test_r8_p9_a7_module_files_that_differ_only_by_case_stay_two_modules(self) -> None:
        """P9-A7 (pure logic, so it needs no case-sensitive directory): the module maps hold A.psm1 and a.psm1 as two entries, a call that
        names one spelling binds that file, and a spelling that matches neither exactly binds nothing. r10 (sol r9 pass 10 A1, A8): the
        caller hands Select-ModuleKeysByFullPath the ON-DISK spelling (Get-PhysicalPath), so it compares ordinally and has no case-folded
        fallback; 'folded' was both keys (ambiguous) and is now none, and test_r10_a1 / test_r10_a8 carry the file-system cases."""
        script = self.scanner_function_script(["New-ModuleMap", "Select-ModuleKeysByFullPath"]) + (
            "$texts = New-ModuleMap; $paths = New-ModuleMap\n"
            "$texts['tools/A.psm1'] = 'one'; $paths['tools/A.psm1'] = 'C:\\x\\A.psm1'\n"
            "$texts['tools/a.psm1'] = 'two'; $paths['tools/a.psm1'] = 'C:\\x\\a.psm1'\n"
            "[ordered]@{ count = $texts.Count; first = @(Select-ModuleKeysByFullPath $texts.Keys $paths 'C:\\x\\A.psm1'); second = @(Select-ModuleKeysByFullPath $texts.Keys $paths 'C:\\x\\a.psm1')\n"
            "  folded = @(Select-ModuleKeysByFullPath $texts.Keys $paths 'C:\\x\\A.PSM1'); other = @(Select-ModuleKeysByFullPath $texts.Keys $paths 'C:\\y\\A.psm1') } | ConvertTo-Json -Compress\n")
        with tempfile.TemporaryDirectory(prefix="attr3-r8-a7mod-") as tmp:
            probe = _long_path(Path(tmp)) / "probe.ps1"
            probe.write_text(script, encoding="utf-8")
            proc = run_bounded([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)], PROBE_TIMEOUT_SECONDS)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout)
        self.assertEqual(got, {"count": 2, "first": ["tools/A.psm1"], "second": ["tools/a.psm1"], "folded": [], "other": []})

    def test_r8_p9_a7_two_case_distinct_module_files_bind_by_their_own_bytes(self) -> None:
        """P9-A7 verbatim, on a real case-sensitive directory when this host lets the test enable one (it needs a privilege some hosts
        withhold; the pure-logic test above carries the rule where it cannot): Probe is `1` in A.psm1 and `2` in a.psm1."""
        with tempfile.TemporaryDirectory(prefix="attr3-r8-a7fs-") as tmp:
            td = _long_path(Path(tmp))
            enabled = subprocess.run(["fsutil.exe", "file", "setCaseSensitiveInfo", str(td), "enable"], capture_output=True, text=True, timeout=60, creationflags=_NO_WINDOW)
            if enabled.returncode != 0:
                self.skipTest("this host cannot enable a case-sensitive directory: " + (enabled.stdout + enabled.stderr).strip()[:120])
            # r9: multi-line bodies, the shape the extractor's `^\}` regex cuts (a one-line `function Probe { 1 }` is never extracted).
            (td / "A.psm1").write_text("function Probe {\n    Get-Date\n}\n", encoding="utf-8")
            (td / "a.psm1").write_text("function Probe {\n    Invoke-Expression 'x'\n}\n", encoding="utf-8")
            (td / "src.ps1").write_text(f"Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{td / 'A.psm1'}'\n", encoding="utf-8")
            result = run_scan(modules=[td / "A.psm1", td / "a.psm1"], splice_sources=[td / "src.ps1"])
        self.assertEqual([(Path(s["module"]).name, s["name"]) for s in result["spliced"]], [("A.psm1", "Probe")], describe(result["splicedViolations"]))

    def count_for(self, build, label: str, counters: tuple[str, ...], sizes=(1, 2, 4)) -> list[int]:
        """The counter above an empty scan of the same shape, at n, 2n and 4n (ENGINE_COUNT_N), through -CostCounters."""
        results = []
        with tempfile.TemporaryDirectory(prefix=f"attr3-r8-{label}-") as tmp:
            td = _long_path(Path(tmp))
            empty = None
            for size in (0,) + tuple(m * ENGINE_COUNT_N for m in sizes):
                run_dir = td / f"n{size}"
                run_dir.mkdir()
                modules, sources = build(run_dir, size)
                counts = run_scan(modules=modules, splice_sources=sources, cost_counters=True)["costCounters"]
                total = sum(int(counts[c]) for c in counters)
                if empty is None:
                    empty = total
                else:
                    results.append(total - empty)
        return results

    def test_r8_p9_a5_a6_route_and_prefix_work_grows_linearly_in_each_supported_input_class(self) -> None:
        """P9-A5/A6 (TB-01): n distinct hyphenated carrier names `${c-NNNN} = Get-Command Get-Date` next to n distinct 'variable:unrelated<i>'
        strings (and next to n wildcard strings 'variable:wild<i>*'), and n splice sources next to a module with n -Prefix imports. The
        route proof read every unrelated string for every carrier (2500 / 10000 / 40000 at 50 / 100 / 200); the prefix preprocessing rebuilt
        the module prefixes' index for every source. Counts at n, 2n and 4n may grow by at most the doubling and quadrupling ratios."""
        def route(strings):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                body = "".join(strings(i) for i in range(1, size + 1)) + "".join(f"${{c-{i:04d}}} = Get-Command Get-Date\n" for i in range(1, size + 1))
                (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def many_sources(run_dir, size):
            prefixes = "".join(f"Import-Module Microsoft.PowerShell.Utility -Prefix P{i:04d}\n" for i in range(1, size + 1))
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]) + prefixes, encoding="utf-8")
            for i in range(max(size, 1)):
                (run_dir / f"s{i:03d}.ps1").write_text("Get-Date\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]

        def many_sources_own_prefix(run_dir, size):
            prefixes = "".join(f"Import-Module Microsoft.PowerShell.Utility -Prefix P{i:04d}\n" for i in range(1, size + 1))
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]) + prefixes, encoding="utf-8")
            for i in range(max(size, 1)):
                (run_dir / f"s{i:03d}.ps1").write_text(f"Import-Module Microsoft.PowerShell.Utility -Prefix Own{i:04d}\nGet-Date\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]

        # r9 (sol r7 P9-A6): each source imports its own PAIR of prefixes that rename the extractor's name (-Prefix Attr makes
        # Get-CudaEmbeddedFunctionSource one), so every source evaluates a different set of names; the modules are walked once per
        # evaluated NAME (a bounded set), never once per source.
        noun = "AttrCudaEmbeddedFunctionSource"
        pairs = [(a, b) for a in range(1, len(noun)) for b in range(a + 1, len(noun))]

        def many_sources_renaming_prefixes(run_dir, size):
            prefixes = "".join(f"Import-Module Microsoft.PowerShell.Utility -Prefix P{i:04d}\n" for i in range(1, size + 1))
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]) + prefixes, encoding="utf-8")
            for i in range(max(size, 1)):
                a, b = pairs[i]
                (run_dir / f"s{i:03d}.ps1").write_text(f"Import-Module Microsoft.PowerShell.Utility -Prefix {noun[:a]}\n"
                                                       f"Import-Module Microsoft.PowerShell.Utility -Prefix {noun[:b]}\nGet-Date\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]

        shapes = {
            "route-plain": (route(lambda i: f"$null = 'variable:unrelated{i:04d}'\n"), ("routeNodes",)),
            "route-wildcard": (route(lambda i: f"$null = 'variable:wild{i:04d}*'\n"), ("routeNodes",)),
            "prefix-shared": (many_sources, ("prefixIndexWork", "prefixSteps")),
            "prefix-own": (many_sources_own_prefix, ("prefixIndexWork", "prefixSteps")),
            "prefix-rename": (many_sources_renaming_prefixes, ("prefixIndexWork", "prefixSteps")),
        }
        for label, (build, counters) in shapes.items():
            with self.subTest(shape=label):
                counts = self.count_for(build, label, counters)
                print(f"SCALING {label}: counts at n, 2n, 4n = {counts}")
                self.assertGreater(counts[0], 0, f"{label}: the seam counted nothing at n={ENGINE_COUNT_N}")
                self.assertLessEqual(counts[1] / counts[0], ENGINE_COUNT_DOUBLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")
                self.assertLessEqual(counts[2] / counts[0], ENGINE_COUNT_QUADRUPLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanR10SoundnessTests(unittest.TestCase):
    """r10, sol r9 pass 10 (on c515a730): A4 the -Prefix peel reaches only the names a rename can reach (one closure over both rename
    rules, against an exact oracle); A1/A8 a -ModulePath module and a call's literal -ModulePath are one file by its on-disk name; A2, A3,
    A5, A6 the alias contexts, route buckets, session-carrier proofs and module-function lookups scale linearly (counts at n, 2n, 4n)."""

    CALL = SplicedBodyScanR8SoundnessTests.CALL
    call_tokens = staticmethod(SplicedBodyScanR8SoundnessTests.call_tokens)
    scanner_function_script = staticmethod(SplicedBodyScanR8SoundnessTests.scanner_function_script)

    def scan_rows(self, rows: dict, prefix: str, extra_modules: dict | None = None) -> dict:
        with tempfile.TemporaryDirectory(prefix=prefix) as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            modules = [td / "Extractor.psm1"]
            for leaf, text in (extra_modules or {}).items():
                (td / leaf).write_text(text, encoding="utf-8")
                modules.append(td / leaf)
            for label, body in rows.items():
                (td / f"{label}.ps1").write_text(body + self.CALL, encoding="utf-8")
            return run_scan(modules=modules, splice_sources=[td / f"{label}.ps1" for label in rows])

    def run_probe(self, script: str, prefix: str) -> str:
        with tempfile.TemporaryDirectory(prefix=prefix) as tmp:
            probe = _long_path(Path(tmp)) / "probe.ps1"
            probe.write_text(script, encoding="utf-8")
            proc = run_bounded([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)], PROBE_TIMEOUT_SECONDS)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return proc.stdout

    def test_r10_a4_the_forward_rename_rule_is_what_powershell_does(self) -> None:
        """The oracle's add_prefix is PowerShell's own -Prefix rename: names imported from a dynamic module under -Prefix Q."""
        names = ["Get-Thing", "Thing", "-Lead", "A-B-C", "Get-", "X-X-Date"]
        script = ("$m = New-Module -Name R10PrefixProbe -ScriptBlock {\n"
                  + "".join(f"  function {n} {{ 1 }}\n" for n in names)
                  + "  Export-ModuleMember -Function *\n}\n"
                  "Import-Module $m -Prefix Q -WarningAction SilentlyContinue\n"
                  "Get-Command -Module R10PrefixProbe | ForEach-Object { $_.Name } | Sort-Object\n")
        # New-Module also imports the module unprefixed, so its original names are listed too; the renamed ones are the rest.
        got = sorted(line.strip() for line in self.run_probe(script, "attr3-r10-fwd-").splitlines() if line.strip() and line.strip() not in names)
        self.assertEqual(got, sorted(add_prefix(n, "Q") for n in names))

    def test_r10_a4_the_peel_closure_matches_an_exact_oracle_on_generated_names(self) -> None:
        """A4 (TB-01 class: exactness): Get-UnprefixedNames, run alone with no limit, returns exactly unprefixed_names on generated names
        and prefixes that mix dashed and dashless prefixes, leading dashes and chains through both rules. The old peel also walked a dashed
        name from its start whatever was left, so it invented 'XX...X-Date' predecessors under -Prefix X (A4 verbatim: 64 of them)."""
        import random
        rng = random.Random(10)
        cases = [("X" * 65 + "-Date", ["X"]), ("X-X-Date", ["X-"]), ("Q-Lead", ["Q"]), ("Q-XLead", ["Q", "X"]), ("Review-ReadFixture", ["Review-"]),
                 ("Get-XDate", ["X"]), ("XGet-Date", ["X"]), ("-X-Y", ["-", "X", "-X"]), ("A-B-C", ["B-", "A"]), ("Ab" * 6 + "Date", ["Ab"])]
        pieces = ["X", "Y", "-", "X-", "-X", "XY", "a"]
        for _ in range(400):
            prefixes = sorted({rng.choice(pieces) for _ in range(rng.randint(1, 4))})
            name = "".join(rng.choice(pieces) for _ in range(rng.randint(1, 9))) + rng.choice(["Date", "-Date", "d", "-"])
            cases.append((name, prefixes))
        case_file_text = json.dumps([{"name": n, "prefixes": p} for n, p in cases])
        with tempfile.TemporaryDirectory(prefix="attr3-r10-a4-") as tmp:
            case_file = _long_path(Path(tmp)) / "cases.json"
            case_file.write_text(case_file_text, encoding="utf-8")
            script = self.scanner_function_script(["New-PrefixLengthIndex", "Get-PrefixTrieKey", "Get-UnprefixedNames", "Get-PrefixWalk"]) + (
                "$script:scanCost = @{ prefixSteps = 0L; prefixIndexWork = 0L }; $script:prefixPeelLimit = 1000000; $script:prefixPeelOverflow = $false\n"
                f"$cases = Get-Content -LiteralPath '{case_file}' -Raw | ConvertFrom-Json\n"
                "@(foreach ($c in $cases) { ,@(@(Get-UnprefixedNames @([string]$c.name) (New-PrefixLengthIndex @($c.prefixes))) | ForEach-Object { $_.ToLowerInvariant() } | Sort-Object -Unique) }) | ConvertTo-Json -Depth 4 -Compress\n")
            out = self.run_probe(script, "attr3-r10-a4p-")
        got = json.loads(out)
        self.assertEqual(len(got), len(cases))
        wrong = [(name, prefixes, sorted(set(g) - unprefixed_names(name, prefixes)), sorted(unprefixed_names(name, prefixes) - set(g)))
                 for (name, prefixes), g in zip(cases, got) if set(g) != unprefixed_names(name, prefixes)]
        self.assertEqual(wrong, [], "cases whose peel differs from the oracle (name, prefixes, extra, missing):\n" + "\n".join(map(str, wrong[:20])))

    def test_r10_a4_verbatim_and_the_evaluated_name_sibling_bind_only_through_a_real_rename(self) -> None:
        """A4 verbatim: Import-Module ... -Prefix X, then a function named 65 X characters and -Date, defined and called, is no -Prefix
        problem (no rename reaches 64 predecessors of it), so the Probe call binds. Sibling (Get-PrefixRenamedNames): a supplied module that
        imports with -Prefix Jo and defines in-Path does not replace Join-Path (Jo before a dashed name goes after its dash); Join-ath under
        -Prefix P and the dashless Path under -Prefix Join- still do."""
        long_name = "X" * 65 + "-Date"
        rows = {"a4": f"Import-Module Microsoft.PowerShell.Utility -Prefix X\nfunction {long_name} {{ 7 }}\n{long_name}\n"}
        result = self.scan_rows(rows, "attr3-r10-a4v-")
        self.assertEqual(self.call_tokens(result, "a4.ps1"), [], describe(result["splicedViolations"]))
        sibling = {
            "start-dashed": ("Import-Module Microsoft.PowerShell.Utility -Prefix Jo\nfunction in-Path {\n    1\n}\n", []),
            "after-dash": ("Import-Module Microsoft.PowerShell.Utility -Prefix P\nfunction Join-ath {\n    1\n}\n", ["unproven-binding"]),
            "start-dashless": ("Import-Module Microsoft.PowerShell.Utility -Prefix Join-\nfunction Path {\n    1\n}\n", ["unproven-binding"]),
        }
        for label, (module_text, want) in sibling.items():
            with self.subTest(row=label):
                got = self.scan_rows({"src": ""}, f"attr3-r10-a4s-{label}-", extra_modules={"Other.psm1": module_text})
                self.assertEqual(self.call_tokens(got, "src.ps1"), want, describe(got["splicedViolations"]))

    def test_r10_a1_two_spellings_of_one_module_file_are_one_module(self) -> None:
        """A1 verbatim shape: -ModulePath names one file twice, in two cases, on a case-insensitive directory. It is one module: the default
        call and a literal -ModulePath in a third spelling both bind it, with no ambiguity, and its Probe body is spliced once."""
        with tempfile.TemporaryDirectory(prefix="attr3-r10-a1-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (td / "default.ps1").write_text(self.CALL, encoding="utf-8")
            (td / "literal.ps1").write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{td / 'extractor.PSM1'}'\n", encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1", td / "EXTRACTOR.psm1"], splice_sources=[td / "default.ps1", td / "literal.ps1"])
        self.assertEqual(self.call_tokens(result, "default.ps1"), [], describe(result["splicedViolations"]))
        self.assertEqual(self.call_tokens(result, "literal.ps1"), [], describe(result["splicedViolations"]))
        self.assertEqual([s["name"] for s in result["spliced"]], ["Probe"], describe(result["splicedViolations"]))

    def test_r10_a8_a_literal_module_path_binds_only_the_file_it_names_on_a_case_sensitive_directory(self) -> None:
        """A8 verbatim, on a real case-sensitive directory when this host lets the test enable one: the directory holds only A.psm1, and a
        call naming a.psm1 reads a file that does not exist, so it binds nothing (the old case-folded fallback scanned A.psm1's body for it).
        The call naming A.psm1 is the control and binds it."""
        with tempfile.TemporaryDirectory(prefix="attr3-r10-a8-") as tmp:
            td = _long_path(Path(tmp))
            enabled = subprocess.run(["fsutil.exe", "file", "setCaseSensitiveInfo", str(td), "enable"], capture_output=True, text=True, timeout=60, creationflags=_NO_WINDOW)
            if enabled.returncode != 0:
                self.skipTest("this host cannot enable a case-sensitive directory: " + (enabled.stdout + enabled.stderr).strip()[:120])
            (td / "A.psm1").write_text("function Probe {\n    Get-Date\n}\n", encoding="utf-8")
            (td / "lower.ps1").write_text(f"Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{td / 'a.psm1'}'\n", encoding="utf-8")
            (td / "exact.ps1").write_text(f"Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{td / 'A.psm1'}'\n", encoding="utf-8")
            lower = run_scan(modules=[td / "A.psm1"], splice_sources=[td / "lower.ps1"])
            exact = run_scan(modules=[td / "A.psm1"], splice_sources=[td / "exact.ps1"])
        self.assertEqual(lower["spliced"], [], describe(lower["splicedViolations"]))
        self.assertEqual(self.call_tokens(lower, "lower.ps1"), ["unproven-binding"], describe(lower["splicedViolations"]))
        self.assertEqual([(Path(s["module"]).name, s["name"]) for s in exact["spliced"]], [("A.psm1", "Probe")], describe(exact["splicedViolations"]))

    def count_for(self, build, label: str, counters: tuple[str, ...], sizes=(1, 2, 4)) -> list[int]:
        return SplicedBodyScanR8SoundnessTests.count_for(self, build, label, counters, sizes)

    def test_r10b_a1_an_after_dash_peel_may_take_the_whole_noun(self) -> None:
        """sol r10 pass 11 A1 verbatim: -Prefix X and a command Get- followed by k X characters. `function Get- { 1 }` under -Prefix X is
        Get-X, so Get-X^k peels back to k names, Get- included: k=63 binds (64 names with the original), 64 and 65 are refused."""
        rows = {}
        for k in (63, 64, 65):
            name = "Get-" + "X" * k
            rows[f"k{k}"] = f"Import-Module Microsoft.PowerShell.Utility -Prefix X\nfunction {name} {{ 1 }}\n{name}\n"
        self.assertEqual([peeled_name_count("Get-" + "X" * k, ["X"]) for k in (63, 64, 65)], [63, 64, 65])
        result = self.scan_rows(rows, "attr3-r10b-a1-")
        got = {label: self.call_tokens(result, f"{label}.ps1") for label in rows}
        self.assertEqual(got, {"k63": [], "k64": ["unproven-binding"], "k65": ["unproven-binding"]}, describe(result["splicedViolations"]))

    def test_r10b_a2_a_module_alias_of_out_null_is_no_stock_out_null_in_a_template(self) -> None:
        """sol r10 pass 11 A2 verbatim: a -ModulePath module's `Set-Alias Out-Null Write-Output -Scope Global` makes `$Host | Out-Null` in a
        template emit $Host. The template is not clean with that module, and is clean with a module that defines no such alias (control)."""
        verdicts = {}
        for label, module_text in (("alias", "Set-Alias Out-Null Write-Output -Scope Global\n"), ("control", "function Unused {\n    1\n}\n")):
            with tempfile.TemporaryDirectory(prefix=f"attr3-r10b-a2-{label}-") as tmp:
                td = _long_path(Path(tmp))
                (td / "M.psm1").write_text(module_text, encoding="utf-8")
                (td / "T.ps1").write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n$Host | Out-Null\n", encoding="utf-8")
                result = run_scan(templates=[td / "T.ps1"], modules=[td / "M.psm1"])
            verdicts[label] = [v["rule"] for v in result["violations"] if str(v["source"]).endswith("T.ps1")]
        self.assertEqual(verdicts["control"], [], verdicts)
        self.assertNotEqual(verdicts["alias"], [], verdicts)

    def test_r10b_a4_a_module_path_through_a_junction_is_the_file_it_reaches(self) -> None:
        """sol r10 pass 11 A4 verbatim shape: <td>/Link is a junction to <td>/Real. -ModulePath naming Real\\Extractor.psm1 and
        Link\\Extractor.psm1 is one module (the default call binds it, no ambiguity), and with only Real supplied a call whose literal
        -ModulePath goes through Link binds it too."""
        with tempfile.TemporaryDirectory(prefix="attr3-r10b-a4-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Real").mkdir()
            (td / "Real" / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            made = subprocess.run(["cmd.exe", "/c", "mklink", "/J", str(td / "Link"), str(td / "Real")], capture_output=True, text=True, timeout=60, creationflags=_NO_WINDOW)
            if made.returncode != 0:
                self.skipTest("this host cannot make a junction: " + (made.stdout + made.stderr).strip()[:120])
            try:
                (td / "default.ps1").write_text(self.CALL, encoding="utf-8")
                (td / "literal.ps1").write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{td / 'Link' / 'Extractor.psm1'}'\n", encoding="utf-8")
                both = run_scan(modules=[td / "Real" / "Extractor.psm1", td / "Link" / "Extractor.psm1"], splice_sources=[td / "default.ps1"])
                real_only = run_scan(modules=[td / "Real" / "Extractor.psm1"], splice_sources=[td / "literal.ps1"])
            finally:
                os.rmdir(td / "Link")
        self.assertEqual(self.call_tokens(both, "default.ps1"), [], describe(both["splicedViolations"]))
        self.assertEqual(self.call_tokens(real_only, "literal.ps1"), [], describe(real_only["splicedViolations"]))
        self.assertEqual([s["name"] for s in real_only["spliced"]], ["Probe"], describe(real_only["splicedViolations"]))

    def test_r10b_a5_two_modules_with_one_repo_relative_label_stay_two_modules(self) -> None:
        """sol r10 pass 11 A5, on a real case-sensitive directory when this host lets the test enable one: a copy of the scanner rooted at
        <td>/Repo, and modules <td>/Repo/M.psm1 (an engine escape) and <td>/repo/M.psm1 (clean), which both get the label 'M.psm1'. The
        escape is still found: the second module no longer overwrites the first one's text and tree."""
        with tempfile.TemporaryDirectory(prefix="attr3-r10b-a5-") as tmp:
            td = _long_path(Path(tmp))
            enabled = subprocess.run(["fsutil.exe", "file", "setCaseSensitiveInfo", str(td), "enable"], capture_output=True, text=True, timeout=60, creationflags=_NO_WINDOW)
            if enabled.returncode != 0:
                self.skipTest("this host cannot enable a case-sensitive directory: " + (enabled.stdout + enabled.stderr).strip()[:120])
            scanner_copy = td / "Repo" / "tools" / "repo_hygiene" / SCANNER.name
            scanner_copy.parent.mkdir(parents=True)
            scanner_copy.write_bytes(SCANNER.read_bytes())
            (td / "repo").mkdir()
            (td / "Repo" / "M.psm1").write_text("$commandObject = @(Get-Command Get-Date); Write-Output $commandObject\n", encoding="utf-8")
            (td / "repo" / "M.psm1").write_text("Get-Date\n", encoding="utf-8")
            (td / "T.ps1").write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\nGet-Date\n", encoding="utf-8")
            proc = run_bounded([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(scanner_copy), "-TemplateFile", str(td / "T.ps1"),
                                "-ModulePath", f"{td / 'Repo' / 'M.psm1'};{td / 'repo' / 'M.psm1'}"], SCAN_TIMEOUT_SECONDS)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        result = json.loads(proc.stdout)
        self.assertNotEqual(result["violations"], [], "the first M.psm1's engine escape was not judged")

    def test_r10b_a6_a8_a9_work_grows_linearly_in_each_input_class(self) -> None:
        """TB-01 scaling pins (counts at n, 2n, 4n). A6: n sources that each alias the key Shared, next to a module that aliases Shared to
        n targets (each source copied all n). A8: n supplied modules next to n Out-Null pipelines and n item reads (each walked every
        module tree). A9: n assignments nested in one another's right-hand sides (each re-read every node nested in it)."""
        def a6_shared_key(run_dir, size):
            module = (standard_extractor_module(["Probe"] + [f"Target{i:04d}" for i in range(1, size + 1)])
                      + "".join(f"Set-Alias Shared Target{i:04d}\n" for i in range(1, size + 1)))
            (run_dir / "Extractor.psm1").write_text(module, encoding="utf-8")
            for i in range(max(size, 1)):
                (run_dir / f"s{i:03d}.ps1").write_text("Set-Alias Shared Get-Date\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]

        def a8_many_modules(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for i in range(1, size + 1):
                (run_dir / f"M{i:04d}.psm1").write_text(f"function F{i:04d} {{\n    Get-Date\n}}\n", encoding="utf-8")
            body = "".join("Get-Command Get-Date | Out-Null\n" for _ in range(size)) + "".join("Get-Item -LiteralPath 'C:\\Windows' | Out-Null\n" for _ in range(size))
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"] + [run_dir / f"M{i:04d}.psm1" for i in range(1, size + 1)], [run_dir / "src.ps1"]

        def a9_nested(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            body = "$key = 'Year'\n$outside = [datetime]\n"
            if size:
                body += "".join(f"$a{i} = $(\n" for i in range(1, size)) + f"$a{size} = [datetime]\n" + ")\n" * (size - 1)
            body += "$null = $outside.GetProperty($key)\n"
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        shapes = {
            "a6-shared-key": (a6_shared_key, ("prefixIndexWork", "prefixSteps", "aliasWork")),
            "a8-many-modules": (a8_many_modules, ("moduleNameWork",)),
            "a9-nested-assignments": (a9_nested, ("sessionChainWork",)),
        }
        for label, (build, counters) in shapes.items():
            with self.subTest(shape=label):
                counts = self.count_for(build, f"r10b-{label}", counters)
                print(f"SCALING {label}: counts at n, 2n, 4n = {counts}")
                self.assertGreater(counts[0], 0, f"{label}: the seam counted nothing at n={ENGINE_COUNT_N}")
                self.assertLessEqual(counts[1] / counts[0], ENGINE_COUNT_DOUBLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")
                self.assertLessEqual(counts[2] / counts[0], ENGINE_COUNT_QUADRUPLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")

    def test_r10_a2_a3_a5_a6_work_grows_linearly_in_each_input_class(self) -> None:
        """TB-01 scaling pins, counts at n, 2n, 4n through -CostCounters. A2: n sources next to a module with -Prefix Z and n Set-Alias rows
        (each source copied and re-peeled every imported alias), and the same with one alias of each source's own. A3: n carriers next to n
        leading-wildcard strings 'variable:*z<i>', and one carrier of n characters next to one string with a head of n characters. A5: n
        reflection calls down a chain of n plain assignments. A6: n Out-Null pipelines and n Get-Item reads next to n module functions."""
        def module_with_aliases(run_dir, size):
            aliases = "".join(f"Set-Alias ReviewAlias{i:04d} Get-Date\n" for i in range(1, size + 1))
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]) + "Import-Module Microsoft.PowerShell.Utility -Prefix Z\n" + aliases, encoding="utf-8")

        def a2_imported(run_dir, size):
            module_with_aliases(run_dir, size)
            for i in range(max(size, 1)):
                (run_dir / f"s{i:03d}.ps1").write_text("Get-Date\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]

        def a2_own_alias(run_dir, size):
            module_with_aliases(run_dir, size)
            for i in range(max(size, 1)):
                (run_dir / f"s{i:03d}.ps1").write_text(f"Set-Alias Own{i:04d} Get-Date\nOwn{i:04d}\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]

        def one_source(body):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                (run_dir / "src.ps1").write_text(body(size) + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def a3_leading(size):
            return "".join(f"$null = 'variable:*z{i:04d}'\n" for i in range(1, size + 1)) + "".join(f"$c{i:04d} = Get-Command Get-Date\n" for i in range(1, size + 1))

        def a3_long_head(size):
            return ("$null = 'variable:" + "z" * size + "*'\n" + "$" + "a" * size + " = Get-Command Get-Date\n") if size else ""

        def a5_chain(size):
            if not size:
                return ""
            return ("$key = 'Year'\n$t0 = [datetime]\n" + "".join(f"$t{i} = $t{i - 1}\n" for i in range(1, size + 1))
                    + "".join(f"$null = $t{i}.GetProperty($key)\n" for i in range(1, size + 1)))

        def a6_module_functions(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"] + [f"F{i:04d}" for i in range(1, size + 1)]), encoding="utf-8")
            body = "".join("Get-Command Get-Date | Out-Null\n" for _ in range(size)) + "".join("Get-Item -LiteralPath 'C:\\Windows' | Out-Null\n" for _ in range(size))
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        shapes = {
            "a2-imported": (a2_imported, ("prefixIndexWork", "prefixSteps", "aliasWork")),
            "a2-own-alias": (a2_own_alias, ("prefixIndexWork", "prefixSteps", "aliasWork")),
            "a3-leading-wildcard": (one_source(a3_leading), ("routeNodes", "routeChars")),
            "a3-long-head": (one_source(a3_long_head), ("routeNodes", "routeChars")),
            "a5-receiver-chain": (one_source(a5_chain), ("sessionChainWork",)),
            "a6-module-functions": (a6_module_functions, ("moduleNameWork", "aliasWork")),
        }
        for label, (build, counters) in shapes.items():
            with self.subTest(shape=label):
                counts = self.count_for(build, f"r10-{label}", counters)
                print(f"SCALING {label}: counts at n, 2n, 4n = {counts}")
                self.assertGreater(counts[0], 0, f"{label}: the seam counted nothing at n={ENGINE_COUNT_N}")
                self.assertLessEqual(counts[1] / counts[0], ENGINE_COUNT_DOUBLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")
                self.assertLessEqual(counts[2] / counts[0], ENGINE_COUNT_QUADRUPLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")


# r11 (sol r10 pass 11 A11, pass 12 A6): the most names one alias resolution may reach ($script:aliasClosureLimit in the scanner).
ENGINE_ALIAS_CLOSURE_LIMIT = 32


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanR11SoundnessTests(unittest.TestCase):
    """r11, sol r10 pass 11 (on d58a4745) A3, A7, A11 and pass 12 (on 65fd4360) A1-A6: S2 trusts no recipient the file removes (A1); a
    scriptblock-typed variable bound by any route holds runtime code (A2); a [char] cast of any numeric literal is the character it makes
    (A3); the -f length bound is an upper bound for every number .NET formats (P11-A3); and the alias closures, nested -f summaries and
    infix wildcard routes scale linearly (counts at n, 2n, 4n)."""

    CALL = SplicedBodyScanR8SoundnessTests.CALL
    call_tokens = staticmethod(SplicedBodyScanR8SoundnessTests.call_tokens)
    scanner_function_script = staticmethod(SplicedBodyScanR8SoundnessTests.scanner_function_script)

    def scan_rows(self, rows: dict, prefix: str) -> dict:
        return SplicedBodyScanR8SoundnessTests.scan_rows(self, rows, prefix)

    def count_for(self, build, label: str, counters: tuple[str, ...], sizes=(1, 2, 4)) -> list[int]:
        return SplicedBodyScanR8SoundnessTests.count_for(self, build, label, counters, sizes)

    def assert_linear(self, shapes: dict) -> None:
        for label, (build, counters) in shapes.items():
            with self.subTest(shape=label):
                counts = self.count_for(build, f"r11-{label}", counters)
                print(f"SCALING {label}: counts at n, 2n, 4n = {counts}")
                self.assertGreater(counts[0], 0, f"{label}: the seam counted nothing at n={ENGINE_COUNT_N}")
                self.assertLessEqual(counts[1] / counts[0], ENGINE_COUNT_DOUBLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")
                self.assertLessEqual(counts[2] / counts[0], ENGINE_COUNT_QUADRUPLING_RATIO, f"{label}: counts at n, 2n, 4n = {counts}")

    def assert_rows(self, rows: dict, prefix: str) -> None:
        result = self.scan_rows({label: body for label, (body, _) in rows.items()}, prefix)
        got = {label: self.call_tokens(result, f"{label}.ps1") for label in rows}
        self.assertEqual(got, {label: want for label, (_, want) in rows.items()}, describe(result["splicedViolations"]))

    def test_r11_p12_a1_s2_trusts_no_recipient_the_file_removes(self) -> None:
        """pass 12 A1 verbatim: Write-Output is defined, then removed through the function: drive, so `Write-Output ${function:X}` runs the
        stock cmdlet and emits the script block. Siblings: rm on function:\\, del, Clear-Item. Control: the same file without the removal is S2."""
        head = "function X { 7 }\nfunction Write-Output { param($b) }\n"
        rows = {
            "verbatim": (head + "Remove-Item -LiteralPath function:Write-Output\nWrite-Output ${function:X}\n", ["unproven-binding"]),
            "rm": (head + "rm function:\\Write-Output\nWrite-Output ${function:X}\n", ["unproven-binding"]),
            "del": (head + "del -Path 'function:Write-Output'\nWrite-Output ${function:X}\n", ["unproven-binding"]),
            "clear": (head + "Clear-Item function:Write-Output\nWrite-Output ${function:X}\n", ["unproven-binding"]),
            "control": (head + "Write-Output ${function:X}\n", []),
        }
        self.assert_rows(rows, "attr3-r11-a1-")

    def test_r11_p12_a2_a_scriptblock_typed_variable_bound_by_any_route_is_runtime_code(self) -> None:
        """pass 12 A2 verbatim: `[scriptblock]$b = { 7 }` and then Set-Variable stores a string in $b, which the typed variable converts to a
        script block. Siblings: Set-Item on variable:b, an alias of Set-Variable, -OutVariable b. Control: only the literal store."""
        head = "[scriptblock]$b = { 7 }\n"
        rows = {
            "verbatim": (head + "Set-Variable -Name b -Value 'Write-Output 8'\n& $b\n", ["unproven-binding"]),
            "set-item": (head + "Set-Item -LiteralPath variable:b -Value 'Write-Output 8'\n& $b\n", ["unproven-binding"]),
            "alias": (head + "Set-Alias Sv2 Set-Variable\nSv2 -Name b -Value 'Write-Output 8'\n& $b\n", ["unproven-binding"]),
            "outvariable": (head + "Write-Output 'Write-Output 8' -OutVariable b\n& $b\n", ["unproven-binding"]),
            "control": (head + "& $b\n", []),
        }
        self.assert_rows(rows, "attr3-r11-a2-")

    def test_r11_p12_a3_a_char_cast_of_any_numeric_literal_is_its_character(self) -> None:
        """pass 12 A3 verbatim: `[string][char]102L + 'unction:X'` is function:X (Get-Item hands back the FunctionInfo). Siblings: 102u, 102s,
        102ul, 0x66, a computed (100+2) (an unread character fails closed). Control: 103L is 'gunction:X', no drive."""
        rows = {}
        for label, literal in (("int64", "102L"), ("uint", "102u"), ("short", "102s"), ("ulong", "102ul"), ("hex", "0x66"), ("computed", "(100+2)")):
            rows[label] = (f"function X {{ 7 }}\nGet-Item -LiteralPath ([string][char]{literal} + 'unction:X')\n", ["unproven-binding"])
        rows["control"] = ("function X { 7 }\nGet-Item -LiteralPath ([string][char]103L + 'unction:X') -ErrorAction SilentlyContinue\n", [])
        self.assert_rows(rows, "attr3-r11-a3-")

    def test_r11_p11_a3_the_format_bound_is_an_upper_bound_for_every_number_dotnet_formats(self) -> None:
        """pass 11 A3 (TB-01 class: exactness; a number-conversion bound): Get-FormatLengthBound, against the exact oracle .NET's own
        [string]::Format, on generated numbers (BigInteger of 1-3200 digits, the verbatim 3200 nines included, long, double, decimal) and
        specifiers (N, F, D, E, X, P, G, R, custom '#,#' and '0000', alignments). Every bound is at least the length .NET makes."""
        import random
        rng = random.Random(11)
        literals = ["9" * 3200 + "n", "1" + "0" * 2000 + "n", "-" + "7" * 999 + "n", "1e300", "-1.5e-300", "79228162514264337593543950335d", "9223372036854775807", "0x7FFFFFFF", "15"]
        for _ in range(60):
            literals.append("".join(rng.choice("123456789") for _ in range(rng.randint(1, 1200))) + "n")
        formats = ["{0:N0}", "{0:N2}", "{0:F0}", "{0:F3}", "{0:D}", "{0:D12}", "{0:E}", "{0:E9}", "{0:X}", "{0:P}", "{0:P0}", "{0:G}", "{0:R}",
                   "{0:#,#}", "{0:0000}", "{0,40:N0}", "{0,-12:F1}", "x{0:N0}y{0:N0}"]
        cases = [(lit, fmt) for lit in literals for fmt in formats]
        with tempfile.TemporaryDirectory(prefix="attr3-r11-p11a3-") as tmp:
            case_file = _long_path(Path(tmp)) / "cases.json"
            case_file.write_text(json.dumps([{"literal": l, "format": f} for l, f in cases]), encoding="utf-8")
            script = self.scanner_function_script(["Get-FormatLengthBound"]) + (
                f"$cases = Get-Content -LiteralPath '{case_file}' -Raw | ConvertFrom-Json\n"
                "$bad = [System.Collections.Generic.List[object]]::new(); $checked = 0\n"
                "foreach ($c in $cases) {\n"
                "  $raw = [scriptblock]::Create($c.literal).InvokeReturnAsIs()\n"
                "  try { $actual = [string]::Format([cultureinfo]::InvariantCulture, $c.format, [object[]]@($raw)) } catch { continue }\n"
                "  $checked++\n"
                "  $bound = Get-FormatLengthBound $c.format @(@{ value = [string]$raw; kind = 'number'; raw = $raw })\n"
                "  if ($bound -lt $actual.Length) { $bad.Add(@{ literal = $c.literal.Substring(0, [Math]::Min(20, $c.literal.Length)); format = $c.format; bound = $bound; actual = $actual.Length }) }\n"
                "}\n"
                "@{ checked = $checked; bad = @($bad) } | ConvertTo-Json -Depth 4 -Compress\n")
            out = SplicedBodyScanR10SoundnessTests.run_probe(self, script, "attr3-r11-p11a3p-")
        got = json.loads(out)
        self.assertGreater(got["checked"], len(cases) // 2, got)
        self.assertEqual(got["bad"], [], "formats whose bound is below the length .NET makes:\n" + "\n".join(map(str, got["bad"][:20])))

    def test_r11b_p13_a1_the_format_bound_covers_percent_and_per_mille_scaling(self) -> None:
        """pass 13 A1 verbatim (TB-01 exactness, same oracle as P11-A3): '{0:#,0' + k per mille signs + '}' -f 1n is 4101 characters at
        k=820 (each sign scales by 1000: three digits and a separator besides itself); '%' scales by 100. Bound >= .NET's length for all."""
        cases = [("1n", "{0:#,0" + "‰" * k + "}") for k in (1, 7, 100, 819, 820)]
        cases += [(lit, "{0:#,0" + "%" * k + "}") for lit in ("1n", "9" * 40 + "n") for k in (1, 50, 600)]
        cases += [("12345", "{0:0" + "‰%" * k + "}") for k in (3, 300)]
        with tempfile.TemporaryDirectory(prefix="attr3-r11b-a1-") as tmp:
            case_file = _long_path(Path(tmp)) / "cases.json"
            case_file.write_text(json.dumps([{"literal": l, "format": f} for l, f in cases]), encoding="utf-8")
            script = self.scanner_function_script(["Get-FormatLengthBound"]) + (
                f"$cases = Get-Content -LiteralPath '{case_file}' -Raw -Encoding utf8 | ConvertFrom-Json\n"
                "$bad = [System.Collections.Generic.List[object]]::new(); $checked = 0\n"
                "foreach ($c in $cases) {\n"
                "  $raw = [scriptblock]::Create($c.literal).InvokeReturnAsIs()\n"
                "  try { $actual = [string]::Format([cultureinfo]::InvariantCulture, $c.format, [object[]]@($raw)) } catch { continue }\n"
                "  $checked++\n"
                "  $bound = Get-FormatLengthBound $c.format @(@{ value = [string]$raw; kind = 'number'; raw = $raw })\n"
                "  if ($bound -lt $actual.Length) { $bad.Add(@{ format = $c.format.Length; bound = $bound; actual = $actual.Length }) }\n"
                "}\n"
                "@{ checked = $checked; bad = @($bad) } | ConvertTo-Json -Depth 4 -Compress\n")
            out = SplicedBodyScanR10SoundnessTests.run_probe(self, script, "attr3-r11b-a1p-")
        got = json.loads(out)
        self.assertEqual(got["checked"], len(cases), got)
        self.assertEqual(got["bad"], [], got["bad"])

    def test_r11b_p13_a2_a_char_on_the_left_of_plus_concatenates(self) -> None:
        """pass 13 A2 verbatim: `[char]65L + '-function.txt'` is 'A-function.txt' (a char on the left concatenates), an ordinary file path,
        so the call stays bound, as with the [string] cast control. Sibling: `[char]102L + 'unction:X'` is function:X, a provider origin."""
        rows = {
            "char-left": ("Get-Item -LiteralPath ([char]65L + '-function.txt') -ErrorAction SilentlyContinue\n", []),
            "string-cast": ("Get-Item -LiteralPath ([string][char]65L + '-function.txt') -ErrorAction SilentlyContinue\n", []),
            "char-left-drive": ("function X { 7 }\nGet-Item -LiteralPath ([char]102L + 'unction:X')\n", ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r11b-a2-")

    def test_r11b_p13_a6_a_closure_of_31_names_through_repeated_edges_binds(self) -> None:
        """pass 13 A6 verbatim: a root aliased to 15 middle names, each aliased to the same 15 leaf functions, reaches 31 distinct names
        (under the limit of 32), so the call binds; the old check counted queued repeats and refused it."""
        body = ("".join(f"function AttrR11Leaf{i:02d} {{ 7 }}\n" for i in range(15))
                + "".join(f"Set-Alias AttrR11Root AttrR11Mid{i:02d}\n" for i in range(15))
                + "".join(f"Set-Alias AttrR11Mid{i:02d} AttrR11Leaf{j:02d}\n" for i in range(15) for j in range(15))
                + "AttrR11Root\n")
        self.assert_rows({"wide": (body, [])}, "attr3-r11b-a6-")

    def test_r11_alias_closure_limit_binds_at_the_limit_and_refuses_past_it(self) -> None:
        """pass 12 A6 / pass 11 A11 boundary: a chain of k aliases to Get-Date reaches k + 1 names. At the limit (k + 1 = 32) the call binds;
        past it (33, 34) the alias context cannot be read and the call is an unproven binding."""
        rows = {}
        for names in (ENGINE_ALIAS_CLOSURE_LIMIT, ENGINE_ALIAS_CLOSURE_LIMIT + 1, ENGINE_ALIAS_CLOSURE_LIMIT + 2):
            k = names - 1
            chain = "".join(f"Set-Alias B{i:03d} B{i + 1:03d}\n" for i in range(k - 1)) + f"Set-Alias B{k - 1:03d} Get-Date\n"
            rows[f"n{names}"] = (chain + "B000\n", [] if names <= ENGINE_ALIAS_CLOSURE_LIMIT else ["unproven-binding"])
        self.assert_rows(rows, "attr3-r11-limit-")

    def test_r11_p12_a5_a_nested_format_seam_is_still_read(self) -> None:
        """pass 12 A5 correctness rows: twenty nested -f formats whose literal fragments join into 'PSDefault' across a seam are still a
        $PSDefaultParameterValues reference; the same nesting with 'aulx' is not."""
        nest = "'{0}' -f " * 20
        rows = {
            "seam": (f"$null = ({nest}'PSDef' -f 'ault')\n", ["unproven-binding"]),
            "control": (f"$null = ({nest}'PSDef' -f 'aulx')\n", []),
        }
        self.assert_rows(rows, "attr3-r11-a5-")

    def test_r11_p11_a7_p12_a4_an_infix_wildcard_route_still_reaches_the_names_it_matches(self) -> None:
        """pass 11 A7 / pass 12 A4 correctness rows: 'variable:*0001*' (no literal head or tail) can bind $c0001, so the carrier is not a
        single-binding variable; 'variable:*zzz*' and 'variable:*0002*' cannot."""
        carrier = "$c0001 = Get-Command Get-Date\nif ($null -ne $c0001) {}\n"
        rows = {
            "hit": ("$null = 'variable:*0001*'\n" + carrier, ["unproven-binding"]),
            "hit-two-segments": ("$null = 'variable:*c*01*'\n" + carrier, ["unproven-binding"]),
            "miss": ("$null = 'variable:*zzz*'\n" + carrier, []),
            "miss-near": ("$null = 'variable:*0002*'\n" + carrier, []),
        }
        self.assert_rows(rows, "attr3-r11-a7-")

    def test_r11_work_grows_linearly_in_each_input_class(self) -> None:
        """TB-01 scaling pins (counts at n, 2n, 4n through -CostCounters). P12-A6: one source with an n-link alias chain called n times (no
        prefix). P11-A11: a module with -Prefix Z and an n-link alias chain, next to n sources that each call its far end. P12-A5: n nested
        -f formats. P11-A7 / P12-A4: n infix wildcard strings 'variable:*z<i>*' next to n single-binding carriers."""
        def a6_chain(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            body = ""
            if size:
                body = ("".join(f"Set-Alias A{i:04d} A{i + 1:04d}\n" for i in range(size - 1)) + f"Set-Alias A{size - 1:04d} Get-Date\n"
                        + "A0000\n" * size)
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        def a11_module_chain(run_dir, size):
            chain = "Set-Alias A0000 Get-Date\n" + "".join(f"Set-Alias A{i:04d} A{i - 1:04d}\n" for i in range(1, size + 1))
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]) + "Import-Module Microsoft.PowerShell.Utility -Prefix Z\n" + chain, encoding="utf-8")
            for i in range(max(size, 1)):
                (run_dir / f"s{i:03d}.ps1").write_text(f"A{size:04d}\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]

        def one_source(body):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                (run_dir / "src.ps1").write_text(body(size) + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def a5_nested_format(size):
            return ("$null = (" + "'{0}' -f " * size + "'x')\n") if size else ""

        def a7_infix(size):
            return ("".join(f"$null = 'variable:*z{i:04d}*'\n" for i in range(1, size + 1))
                    + "".join(f"$c{i:04d} = Get-Command Get-Date\nif ($null -ne $c{i:04d}) {{}}\n" for i in range(1, size + 1)))

        self.assert_linear({
            "p12-a6-alias-chain": (a6_chain, ("aliasWork", "prefixIndexWork", "prefixSteps")),
            "p13-a4-typed-stores": (one_source(lambda size: "[scriptblock]$b = { 7 }\n" * size), ("typedStoreWork",)),
            "p13-a5-shared-infix-run": (one_source(lambda size: "".join(f"$null = 'variable:*commonpart*bad{i:04d}*'\n" for i in range(size))
                                                  + "".join(f"$commonpart{i:04d} = Get-Command Get-Date\nif ($null -ne $commonpart{i:04d}) {{}}\n" for i in range(size))),
                                        ("routeNodes", "routeChars")),
            "p13-a7-wide-alias-set": (one_source(lambda size: ("function Invoke-ReadFixture { 0 }\n"
                                                               + "".join(f"function AttrR11Read{i:04d} {{ [Alias('Invoke-ReadFixture')] param() 7 }}\n" for i in range(size))
                                                               + "Invoke-ReadFixture\n" * size) if size else ""),
                                      ("aliasWork",)),
            "p11-a11-module-alias-chain": (a11_module_chain, ("aliasWork", "prefixIndexWork", "prefixSteps")),
            "p12-a5-nested-format": (one_source(a5_nested_format), ("literalWork", "constantVisits")),
            "p11-a7-infix-wildcard": (one_source(a7_infix), ("routeNodes", "routeChars")),
        })


# r15 (sol r15 pass 2 A1): this class runs pwsh scans and cmd.exe (make_junction), so it carries the same Windows and pwsh guards as every
# other scan class; without them an ubuntu shard ran it and raised FileNotFoundError before a test could skip
# (SplicedBodyScanHeaderTests.test_r15c_every_class_that_runs_pwsh_or_cmd_is_guarded pins the class rule).
@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanR12SoundnessTests(unittest.TestCase):
    """r12, sol r11 pass 14 (on 2cdad509) A1-A4 and pass 13 (on ab1d958d) A3, A8, A9: alias targets are counted as the canonical names
    they run as, and repeated ones cost nothing (P14-A1, A2); wildcard head and tail routes are filed under the less shared literal and
    capped per name (P14-A3); a .psm1 link to a .ps1 keeps the .ps1 S2 reading in the body phase (P14-A4); the position of a node among
    its siblings is read from an index built once (P13-A3); a module is read through the physical path its identity names (P13-A8); and
    each link of a path is one hop, so a path crossing more than 32 links binds nothing (P13-A9)."""

    CALL = SplicedBodyScanR8SoundnessTests.CALL
    call_tokens = staticmethod(SplicedBodyScanR8SoundnessTests.call_tokens)
    scanner_function_script = staticmethod(SplicedBodyScanR8SoundnessTests.scanner_function_script)

    def scan_rows(self, rows: dict, prefix: str) -> dict:
        return SplicedBodyScanR8SoundnessTests.scan_rows(self, rows, prefix)

    def count_for(self, build, label: str, counters: tuple[str, ...], sizes=(1, 2, 4)) -> list[int]:
        return SplicedBodyScanR8SoundnessTests.count_for(self, build, label, counters, sizes)

    def assert_linear(self, shapes: dict) -> None:
        SplicedBodyScanR11SoundnessTests.assert_linear(self, shapes)

    def assert_rows(self, rows: dict, prefix: str) -> None:
        SplicedBodyScanR11SoundnessTests.assert_rows(self, rows, prefix)

    @staticmethod
    def case_masks(word: str, count: int) -> list[str]:
        """The first `count` case spellings of `word` (bit i of the mask upper-cases letter i), all distinct, all one command name."""
        letters = [i for i, ch in enumerate(word) if ch.isalpha()]
        spellings = []
        for mask in range(1 << len(letters)):
            chars = list(word)
            for bit, at in enumerate(letters):
                if mask >> bit & 1:
                    chars[at] = chars[at].upper()
            spellings.append("".join(chars))
            if len(spellings) == count:
                break
        assert len(set(spellings)) == count
        return spellings

    def test_r12_p14_a1_case_spellings_of_one_target_are_one_name(self) -> None:
        """pass 14 A1 verbatim: CaseProbe aliased to the first 33 case spellings of get-date reaches two names (caseprobe, get-date), far
        under the limit of 32, so the call binds; the old precheck counted 33 raw spellings and refused it. Sibling: the same spellings
        module-qualified (the wildcard-list sibling, an alias whose name the scan cannot read, is pinned by the P14-A2 scaling shapes).
        Control: 33 DISTINCT targets (a real closure past the limit) is still refused."""
        masks = self.case_masks("get-date", ENGINE_ALIAS_CLOSURE_LIMIT + 1)
        distinct = "".join(f"function AttrR12Leaf{i:02d} {{ 7 }}\n" for i in range(ENGINE_ALIAS_CLOSURE_LIMIT + 1))
        rows = {
            "verbatim": ("".join(f"Set-Alias CaseProbe {m}\n" for m in masks) + "CaseProbe\n", []),
            "qualified": ("".join(f"Set-Alias CaseProbe Microsoft.PowerShell.Utility\\{m}\n" for m in masks) + "CaseProbe\n", []),
            "control-distinct": (distinct + "".join(f"Set-Alias CaseProbe AttrR12Leaf{i:02d}\n" for i in range(ENGINE_ALIAS_CLOSURE_LIMIT + 1)) + "CaseProbe\n",
                                 ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r12-p14a1-")

    def test_r12_p14_a3_a_head_and_tail_wildcard_route_reaches_only_the_names_it_matches(self) -> None:
        """pass 14 A3 correctness rows: 'variable:q*1' (head q, tail 1) can bind $q0001; 'variable:q*Z' cannot (no name here ends with Z),
        and neither can 'variable:z*1'. Past the per-name cap (65 distinct head patterns that all may reach $q0001) the route is unreadable
        and the carrier is refused (fail closed)."""
        carrier = "$q0001 = Get-Command Get-Date\nif ($null -ne $q0001) {}\n"
        rows = {
            "hit": ("$null = 'variable:q*1'\n" + carrier, ["unproven-binding"]),
            "miss-tail": ("$null = 'variable:q*Z'\n" * 3 + carrier, []),
            "miss-head": ("$null = 'variable:z*1'\n" + carrier, []),
            "past-cap": ("".join(f"$null = 'variable:q*{'0' * (i % 3 + 1)}{i:03d}?'\n" for i in range(65)) + carrier, ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r12-p14a3-")

    def test_r12_p14_a4_a_psm1_link_to_a_ps1_keeps_its_s2_reading_in_the_body_phase(self) -> None:
        """pass 14 A4 verbatim, when this host can make a symbolic link: Alias.psm1 links to Bodies.ps1, whose Probe passes
        ${function:LocalSource} only to LocalSink, a function the same body defines (S2). Supplied as Alias.psm1 and called through
        Bodies.ps1, the body is the same .ps1 body and stays clean; supplied as Bodies.ps1 (control) it is clean too."""
        body = ("function Probe {\n    function LocalSource { 7 }\n    function LocalSink { param($b) }\n"
                "    LocalSink ${function:LocalSource}\n}\n")
        verdicts = {}
        with tempfile.TemporaryDirectory(prefix="attr3-r12-p14a4-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Bodies.ps1").write_text(body, encoding="utf-8")
            try:
                os.symlink(td / "Bodies.ps1", td / "Alias.psm1")
            except OSError as error:
                self.skipTest(f"this host cannot make a symbolic link: {error}")
            (td / "src.ps1").write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{td / 'Bodies.ps1'}'\n", encoding="utf-8")
            for label, module in (("link", td / "Alias.psm1"), ("control", td / "Bodies.ps1")):
                result = run_scan(modules=[module], splice_sources=[td / "src.ps1"])
                verdicts[label] = ([s["name"] for s in result["spliced"]], [(v["function"], v["rule"]) for v in result["splicedViolations"]])
        self.assertEqual(verdicts, {"link": (["Probe"], []), "control": (["Probe"], [])})

    def make_junction(self, link: Path, target: Path) -> None:
        made = subprocess.run(["cmd.exe", "/c", "mklink", "/J", str(link), str(target)], capture_output=True, text=True, timeout=60, creationflags=_NO_WINDOW)
        if made.returncode != 0:
            self.skipTest("this host cannot make a junction: " + (made.stdout + made.stderr).strip()[:120])

    def test_r12_p13_a9_a_path_crossing_more_than_32_links_binds_nothing(self) -> None:
        """pass 13 A9 verbatim: a junction chain J00 -> J01 -> ... -> J32 -> Real (33 links). Only Real\\Extractor.psm1 is supplied. A call
        whose -ModulePath goes through J00 crosses 33 links and binds nothing (unproven-binding); one through J01 crosses 32 and binds
        (control). The old resolver asked for the FINAL target at the first link and charged the whole chain one hop."""
        with tempfile.TemporaryDirectory(prefix="attr3-r12-p13a9-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Real").mkdir()
            (td / "Real" / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            links = [td / f"J{i:02d}" for i in range(33)]
            made = []
            try:
                for i in reversed(range(33)):
                    self.make_junction(links[i], links[i + 1] if i + 1 < 33 else td / "Real")
                    made.append(links[i])
                (td / "far.ps1").write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{links[0] / 'Extractor.psm1'}'\n", encoding="utf-8")
                (td / "near.ps1").write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{links[1] / 'Extractor.psm1'}'\n", encoding="utf-8")
                far = run_scan(modules=[td / "Real" / "Extractor.psm1"], splice_sources=[td / "far.ps1"])
                near = run_scan(modules=[td / "Real" / "Extractor.psm1"], splice_sources=[td / "near.ps1"])
            finally:
                for link in made:
                    os.rmdir(link)
        self.assertEqual((far["spliced"], self.call_tokens(far, "far.ps1")), ([], ["unproven-binding"]), describe(far["splicedViolations"]))
        self.assertEqual(([s["name"] for s in near["spliced"]], self.call_tokens(near, "near.ps1")), (["Probe"], []), describe(near["splicedViolations"]))

    def test_r12_p13_a8_a_module_is_read_through_the_physical_path_its_identity_names(self) -> None:
        """pass 13 A8 (a retarget between resolving and reading): Read-ModuleFile resolves the path, then reads. The probe makes the race
        deterministic: Link is a junction to B, and Get-PhysicalPath is replaced by one that answers A (the target Link had when it was
        resolved). The text read must be A's, the file the module's identity names, never the bytes Link reaches at read time."""
        with tempfile.TemporaryDirectory(prefix="attr3-r12-p13a8-") as tmp:
            td = _long_path(Path(tmp))
            for name, value in (("A", 1), ("B", 2)):
                (td / name).mkdir()
                (td / name / "Fixture.psm1").write_text(f"function Probe {{\n    Write-Output {value}\n}}\n", encoding="utf-8")
            self.make_junction(td / "Link", td / "B")
            try:
                # r13 (sol r12 pass 3 A5; r13 pass 1 A3): the stub hands back A held open, as the real resolver does (-Hold), so
                # Read-ModuleFile reads A's bytes from that handle.
                script = self.scanner_function_script(["Read-ModuleFile", "Read-AllStreamBytes"]) + (
                    f"function Get-PhysicalPath([string]$Path, [int]$Hops = 0, $Hold = $null) {{ $p = '{td / 'A' / 'Fixture.psm1'}'; "
                    "if ($Hold -is [ref]) { $Hold.Value = [IO.FileStream]::new($p, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) }; return $p }\n"
                    f"$read = Read-ModuleFile '{td / 'Link' / 'Fixture.psm1'}'\n"
                    "@{ physical = $read.physical; text = $read.text } | ConvertTo-Json -Compress\n")
                out = SplicedBodyScanR10SoundnessTests.run_probe(self, script, "attr3-r12-p13a8p-")
            finally:
                os.rmdir(td / "Link")
        got = json.loads(out)
        self.assertEqual(got["physical"], str(td / "A" / "Fixture.psm1"))
        self.assertIn("Write-Output 1", got["text"])

    def test_r12b_a1_a_module_path_crossing_more_than_32_links_is_never_read(self) -> None:
        """r12 pass 1 A1 verbatim: the 33-link chain J00 -> ... -> J32 -> Real, and -ModulePath J00\\Extractor.psm1 itself. The module has no
        physical identity, so it is not read through its spelling. r12 pass 2 A7: an unreadable supplied module ends the run nonzero with
        no stdout verdict (as a module that vanishes before its read does), never a JSON verdict that exits 0. -ModulePath
        J01\\Extractor.psm1 (32 links) is the control and binds the default call."""
        with tempfile.TemporaryDirectory(prefix="attr3-r12b-a1-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Real").mkdir()
            (td / "Real" / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            links = [td / f"J{i:02d}" for i in range(33)]
            made = []
            try:
                for i in reversed(range(33)):
                    self.make_junction(links[i], links[i + 1] if i + 1 < 33 else td / "Real")
                    made.append(links[i])
                (td / "src.ps1").write_text(self.CALL, encoding="utf-8")
                far = run_bounded(scan_command(modules=[links[0] / "Extractor.psm1"], splice_sources=[td / "src.ps1"]), SCAN_TIMEOUT_SECONDS)
                far_template = run_bounded(scan_command(modules=[links[0] / "Extractor.psm1"]), SCAN_TIMEOUT_SECONDS)
                near = run_scan(modules=[links[1] / "Extractor.psm1"], splice_sources=[td / "src.ps1"])
            finally:
                for link in made:
                    os.rmdir(link)
        for label, proc in (("splice", far), ("modules-only", far_template)):
            with self.subTest(mode=label):
                self.assertNotEqual(proc.returncode, 0, proc.stdout[:400])
                self.assertNotIn('"spliced"', proc.stdout)
        self.assertEqual(([s["name"] for s in near["spliced"]], self.call_tokens(near, "src.ps1")), (["Probe"], []), describe(near["splicedViolations"]))

    def test_r12c_a8_a_relative_link_target_with_a_parent_step_binds_nothing(self) -> None:
        """r12 pass 2 A8: Alias.psm1 is a symbolic link whose RELATIVE target is hop\\..\\Probe.psm1, and hop is a junction to real\\sub.
        Whether '..' is taken before or after following hop differs by file system, so the scanner cannot name the file the extractor
        opens: the module has no identity and the run ends nonzero (fail closed). Control: a link whose relative target is Probe.psm1."""
        with tempfile.TemporaryDirectory(prefix="attr3-r12c-a8-") as tmp:
            td = _long_path(Path(tmp))
            (td / "real" / "sub").mkdir(parents=True)
            (td / "Probe.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (td / "real" / "Probe.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            self.make_junction(td / "hop", td / "real" / "sub")
            try:
                try:
                    os.symlink(Path("hop") / ".." / "Probe.psm1", td / "Alias.psm1")
                    os.symlink(Path("Probe.psm1"), td / "Plain.psm1")
                except OSError as error:
                    self.skipTest(f"this host cannot make a symbolic link: {error}")
                (td / "src.ps1").write_text(self.CALL, encoding="utf-8")
                parent_step = run_bounded(scan_command(modules=[td / "Alias.psm1"], splice_sources=[td / "src.ps1"]), SCAN_TIMEOUT_SECONDS)
                plain = run_scan(modules=[td / "Plain.psm1"], splice_sources=[td / "src.ps1"])
            finally:
                os.rmdir(td / "hop")
        self.assertNotEqual(parent_step.returncode, 0, parent_step.stdout[:400])
        self.assertEqual(([s["name"] for s in plain["spliced"]], self.call_tokens(plain, "src.ps1")), (["Probe"], []), describe(plain["splicedViolations"]))

    def test_r12c_a1_a_malformed_character_class_stays_a_route_for_every_name(self) -> None:
        """r12 pass 2 A1 verbatim shape: 'variable:z[z-a]' (a reversed range) is a pattern PowerShell's wildcard matcher rejects, and the
        route proof treats such a pattern as one that may match (fail closed). The census must not file it under 'z' (where $q0001 never
        reads it): the carrier is refused. Control: the valid 'variable:z[a-z]' is filed under 'z' and the carrier binds."""
        carrier = "$q0001 = Get-Command Get-Date\nif ($null -ne $q0001) {}\n"
        rows = {
            "reversed-range": ("$null = 'variable:z[z-a]'\n" + carrier, ["unproven-binding"]),
            "control-valid": ("$null = 'variable:z[a-z]'\n" + carrier, []),
        }
        self.assert_rows(rows, "attr3-r12c-a1-")

    def test_r12c_a6_a_repeated_switch_is_a_binding_problem(self) -> None:
        """r12 pass 2 A6 verbatim: `Invoke-Command -NoNewScope -NoNewScope -ScriptBlock { 7 }` is ParameterAlreadyBound in PowerShell, so
        the scanner may not read it as a bound script block literal. Siblings: Get-Item -Force -Force, Get-Item -Verbose -vb (one common
        switch by name and alias). The binder is probed directly (Get-BoundOperands) against the cmdlets PowerShell itself binds."""
        # r14: Get-BoundOperands reads a switch value (Test-SwitchValueConvertible) and a number value (Get-SignedNumber) through helpers.
        script = self.scanner_function_script(["Get-BoundOperands", "Get-SessionCommand", "Get-GroupedOperand", "Test-SwitchValueConvertible", "Get-SafeConstantValue", "Get-SignedNumber",
                                               "Get-ArgumentBindingProblem", "Get-BindingConstant", "Get-AstSnippet"]) + (
            "$script:sessionCommands = @{}\n"
            "$out = [ordered]@{}\n"
            "foreach ($row in @(@('nonewscope', 'Invoke-Command -NoNewScope -NoNewScope -ScriptBlock { 7 }', 'Invoke-Command'),\n"
            "                   @('force', 'Get-Item -Force -Force -LiteralPath x', 'Get-Item'),\n"
            "                   @('verbose-alias', 'Get-Item -Verbose -vb -LiteralPath x', 'Get-Item'),\n"
            "                   @('control', 'Invoke-Command -NoNewScope -ScriptBlock { 7 }', 'Invoke-Command'))) {\n"
            "  $t = $null; $e = $null\n"
            "  $ast = [System.Management.Automation.Language.Parser]::ParseInput($row[1], [ref]$t, [ref]$e)\n"
            "  $command = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true)\n"
            "  $out[$row[0]] = [bool](Get-BoundOperands $command $row[2]).problem\n"
            "}\n"
            "$out | ConvertTo-Json -Compress\n")
        got = json.loads(SplicedBodyScanR10SoundnessTests.run_probe(self, script, "attr3-r12c-a6-"))
        self.assertEqual(got, {"nonewscope": True, "force": True, "verbose-alias": True, "control": False})

    def test_r12b_a2_a_module_labelled_values_or_keys_does_not_hide_the_others(self) -> None:
        """r12 pass 1 A2 verbatim: a copy of the scanner rooted at <td>/Repo, modules Repo/Values (FirstProbe) and Repo/Helpers.psm1
        (OtherProbe), and a template that calls OtherProbe after the canonical $Work line. The repo-relative label 'Values' must not stand
        in for the module map's Values (R1 knows OtherProbe, no violation); the same with a module labelled 'Keys'."""
        verdicts = {}
        for label in ("Values", "Keys"):
            with tempfile.TemporaryDirectory(prefix=f"attr3-r12b-a2-{label}-") as tmp:
                td = _long_path(Path(tmp))
                scanner_copy = td / "Repo" / "tools" / "repo_hygiene" / SCANNER.name
                scanner_copy.parent.mkdir(parents=True)
                scanner_copy.write_bytes(SCANNER.read_bytes())
                (td / "Repo" / label).write_text("function FirstProbe {\n    Get-Date\n}\n", encoding="utf-8")
                (td / "Repo" / "Helpers.psm1").write_text("function OtherProbe {\n    Get-Date\n}\n", encoding="utf-8")
                (td / "T.ps1").write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\nOtherProbe\n", encoding="utf-8")
                proc = run_bounded([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(scanner_copy), "-TemplateFile", str(td / "T.ps1"),
                                    "-ModulePath", f"{td / 'Repo' / label};{td / 'Repo' / 'Helpers.psm1'}"], SCAN_TIMEOUT_SECONDS)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            verdicts[label] = [(v["rule"], v["text"]) for v in json.loads(proc.stdout)["violations"]]
        self.assertEqual(verdicts, {"Values": [], "Keys": []})

    def test_r12b_a4_the_module_inventory_is_read_from_the_captured_trees(self) -> None:
        """r12 pass 1 A4 (a module replaced between its read and a second read): the scanner's run-level code never re-reads a module file
        for its function names; every inventory goes through Get-AstFunctionNames on the tree the module loop captured. Pinned on the
        scanner's own AST: outside function definitions, no call of Get-ModuleFunctionNames (which parses the file again) remains."""
        script = ("$t = $null; $e = $null\n"
                  f"$ast = [System.Management.Automation.Language.Parser]::ParseFile('{SCANNER}', [ref]$t, [ref]$e)\n"
                  "$calls = @($ast.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] -and $x.GetCommandName() -eq 'Get-ModuleFunctionNames' }, $true) | Where-Object {\n"
                  "  $inside = $false; for ($p = $_.Parent; $null -ne $p; $p = $p.Parent) { if ($p -is [System.Management.Automation.Language.FunctionDefinitionAst]) { $inside = $true; break } }; -not $inside })\n"
                  "@{ runLevel = $calls.Count; inventory = @($ast.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] -and $x.GetCommandName() -eq 'Get-AstFunctionNames' }, $true)).Count } | ConvertTo-Json -Compress\n")
        got = json.loads(SplicedBodyScanR10SoundnessTests.run_probe(self, script, "attr3-r12b-a4-"))
        self.assertEqual(got["runLevel"], 0, got)
        self.assertGreaterEqual(got["inventory"], 2, got)

    def test_r12b_a3_a_character_class_route_reaches_only_the_names_it_matches(self) -> None:
        """r12 pass 1 A3 correctness rows: 'variable:q[0-9]00[1]' can bind $q0001 (a route; the carrier is refused); 'variable:z[0-9]' and
        'variable:q[a-z]*' cannot (no carrier here matches), so the carrier binds. A malformed class stays general and is still compared."""
        carrier = "$q0001 = Get-Command Get-Date\nif ($null -ne $q0001) {}\n"
        rows = {
            "hit": ("$null = 'variable:q[0-9]00[1]'\n" + carrier, ["unproven-binding"]),
            "miss-head": ("$null = 'variable:z[0-9]'\n" + carrier, []),
            "miss-class": ("$null = 'variable:q[a-z]*'\n" + carrier, []),
            "hit-tail": ("$null = 'variable:*[0-9]1'\n" + carrier, ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r12b-a3-")

    def test_r12_work_grows_linearly_in_each_input_class(self) -> None:
        """TB-01 scaling pins (counts at n, 2n, 4n through -CostCounters). P14-A2: one module whose top-level code aliases an unread name
        ($n) to Get-Date n times (each alias command walked every earlier wildcard target), and the same with n case spellings. P14-A3: n
        copies of 'variable:q*Z' next to n distinct $q<i> carriers (every carrier read the whole q bucket). P13-A3: if plus n-1 elseif
        clauses whose conditions are carriers (each restarted the clause search), n carriers in one pipeline's first elements, and n
        ${function:X} arguments of one command (each searched the element list)."""
        def module_body(body):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]) + body(size), encoding="utf-8")
                (run_dir / "src.ps1").write_text(self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def one_source(body):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                (run_dir / "src.ps1").write_text(body(size) + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def a2_unread_name(size):
            return ("$n = 'CaseProbe'\n" + "Set-Alias -Name $n -Value Get-Date\n" * size) if size else ""

        def a2_unread_name_cases(size):
            return ("$n = Get-Random\n" + "".join(f"Set-Alias -Name $n -Value {m}\n" for m in self.case_masks("get-date-utc", size))) if size else ""

        def a3_shared_head(size):
            return ("$null = 'variable:q*Z'\n" * size
                    + "".join(f"$q{i:04d} = Get-Command Get-Date\nif ($null -ne $q{i:04d}) {{}}\n" for i in range(1, size + 1)))

        def p13_a3_elseif(size):
            return ("if (Get-Command Get-Date) {}\n" + "elseif (Get-Command Get-Date) {}\n" * (size - 1)) if size else ""

        def p13_a3_pipeline(size):
            return ("$null = " + " | ".join(["Get-Command Get-Date"] * size) + " | Out-Null\n") if size else ""

        def p13_a3_arguments(size):
            return ("function X { 7 }\nfunction Sink { param() }\nSink " + " ".join(["${function:X}"] * size) + "\n") if size else ""

        def r12c_a3_imported_wildcard(run_dir, size):
            module = standard_extractor_module(["Probe"]) + "".join(f"function ReviewTarget{i:04d} {{ [Alias('Review*')] param() 7 }}\n" for i in range(size))
            (run_dir / "Extractor.psm1").write_text(module, encoding="utf-8")
            for i in range(max(size, 1)):
                (run_dir / f"s{i:03d}.ps1").write_text(self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]

        self.assert_linear({
            "r12c-a3-imported-wildcard": (r12c_a3_imported_wildcard, ("aliasWork",)),
            "p14-a2-unread-alias-name": (module_body(a2_unread_name), ("aliasWork",)),
            "p14-a2-unread-alias-name-cases": (module_body(a2_unread_name_cases), ("aliasWork",)),
            "p14-a3-shared-head": (one_source(a3_shared_head), ("routeNodes", "routeChars")),
            "r12b-a3-character-class": (one_source(lambda size: "$null = 'variable:z[0-9]'\n" * size
                                                   + "".join(f"$q{i:04d} = Get-Command Get-Date\nif ($null -ne $q{i:04d}) {{}}\n" for i in range(1, size + 1))),
                                        ("routeNodes", "routeChars")),
            "p13-a3-elseif-clauses": (one_source(p13_a3_elseif), ("positionWork",)),
            "p13-a3-pipeline-elements": (one_source(p13_a3_pipeline), ("positionWork",)),
            "p13-a3-command-arguments": (one_source(p13_a3_arguments), ("positionWork",)),
        })


@requires_pwsh
@unittest.skipUnless(os.name == "nt", "the ATTR-3 host jobs and their helpers are Windows-only")
class SplicedBodyScanR13SoundnessTests(unittest.TestCase):
    """r13, sol r12 pass 3 (on 1a517e25) A1-A7 and pass 2 (on df5c08d4) A2, A4, A5: a variable-command name is filed only when it is ASCII
    (a Kelvin sign is not 'K', P16-A1); a wildcard variable-command name is filed by its literal head, tail or infix run and capped per name
    (P16-A2 = P15-A2); the -f length bound covers the binary specifier (P16-A3 = P15-A4); E4 binds an @( ) list and a switch value as
    PowerShell does (P16-A4 = P15-A5); a module replaced between resolution and read has no identity (P16-A5); a \\\\?\\ or \\\\.\\ spelling
    of a module is its Win32 spelling (P16-A6); and the tree-top and inside-a-function walks are linear over nested blocks (P16-A7)."""

    CALL = SplicedBodyScanR8SoundnessTests.CALL
    CARRIER = "$q0001 = Get-Command Get-Date\nif ($null -ne $q0001) {}\n"
    call_tokens = staticmethod(SplicedBodyScanR8SoundnessTests.call_tokens)
    scanner_function_script = staticmethod(SplicedBodyScanR8SoundnessTests.scanner_function_script)

    def scan_rows(self, rows: dict, prefix: str) -> dict:
        return SplicedBodyScanR8SoundnessTests.scan_rows(self, rows, prefix)

    def count_for(self, build, label: str, counters: tuple[str, ...], sizes=(1, 2, 4)) -> list[int]:
        return SplicedBodyScanR8SoundnessTests.count_for(self, build, label, counters, sizes)

    def assert_linear(self, shapes: dict) -> None:
        SplicedBodyScanR11SoundnessTests.assert_linear(self, shapes)

    def assert_rows(self, rows: dict, prefix: str) -> None:
        SplicedBodyScanR11SoundnessTests.assert_rows(self, rows, prefix)

    def run_probe(self, script: str, prefix: str) -> str:
        return SplicedBodyScanR10SoundnessTests.run_probe(self, script, prefix)

    def test_r13_p16_a1_a_kelvin_sign_name_is_a_route_for_its_ascii_name(self) -> None:
        """pass 3 A1 verbatim: `Get-Variable -Name 'K0001'` with U+212A KELVIN SIGN reaches $k0001 (PowerShell's -like folds it to k), so the
        carrier is refused. The census filed it under the Kelvin spelling, which the ordinal-ignore-case bucket of k0001 never reads.
        Siblings: -Include, and a Kelvin sign in a wildcard name. Control: the ASCII name of another variable."""
        kelvin = "\u212a"
        carrier = "$k0001 = Get-Command Get-Date\nif ($null -ne $k0001) {}\n"
        rows = {
            "verbatim": (f"if (Get-Variable -Name '{kelvin}0001') {{}}\n" + carrier, ["unproven-binding"]),
            "include": (f"if (Get-Variable -Include '{kelvin}0001') {{}}\n" + carrier, ["unproven-binding"]),
            "wildcard": (f"if (Get-Variable -Name '{kelvin}00*' -ErrorAction SilentlyContinue) {{}}\n" + carrier, ["unproven-binding"]),
            "control": ("if (Get-Variable -Name 'z0001' -ErrorAction SilentlyContinue) {}\n" + carrier, []),
        }
        self.assert_rows(rows, "attr3-r13-p16a1-")

    def test_r13_p16_a2_a_wildcard_variable_command_reaches_only_the_names_it_matches(self) -> None:
        """pass 3 A2 / pass 2 A2 correctness rows: a wildcard Get-Variable name is filed by its literal head, tail or infix run, and still
        reaches every name it matches ('q*', '*1', '*00*', 'q[0-9]*' bind $q0001: refused); 'z*' and '*Z' match no carrier here (binds).
        Past the per-name cap (65 distinct head patterns filed under 'q', none of which matches $q0001) the route is unreadable (fail
        closed), as for the string routes of P14-A3."""
        rows = {
            "head": ("if (Get-Variable -Name 'q*' -ErrorAction SilentlyContinue) {}\n" + self.CARRIER, ["unproven-binding"]),
            "tail": ("if (Get-Variable -Name '*1' -ErrorAction SilentlyContinue) {}\n" + self.CARRIER, ["unproven-binding"]),
            "infix": ("if (Get-Variable -Name '*00*' -ErrorAction SilentlyContinue) {}\n" + self.CARRIER, ["unproven-binding"]),
            "class": ("if (Get-Variable -Name 'q[0-9]*' -ErrorAction SilentlyContinue) {}\n" + self.CARRIER, ["unproven-binding"]),
            "list": ("if (Get-Variable -Name 'z*', 'q0*' -ErrorAction SilentlyContinue) {}\n" + self.CARRIER, ["unproven-binding"]),
            "miss-head": ("if (Get-Variable -Name 'z*' -ErrorAction SilentlyContinue) {}\n" * 3 + self.CARRIER, []),
            "miss-tail": ("if (Get-Variable -Name '*Z' -ErrorAction SilentlyContinue) {}\n" + self.CARRIER, []),
            "past-cap": ("".join(f"if (Get-Variable -Name 'q*{i:03d}Z?' -ErrorAction SilentlyContinue) {{}}\n" for i in range(65)) + self.CARRIER,
                         ["unproven-binding"]),
            "under-cap": ("".join(f"if (Get-Variable -Name 'q*{i:03d}Z?' -ErrorAction SilentlyContinue) {{}}\n" for i in range(64)) + self.CARRIER, []),
        }
        self.assert_rows(rows, "attr3-r13-p16a2-")

    def test_r13_p16_a3_the_format_bound_covers_the_binary_specifier(self) -> None:
        """pass 3 A3 / pass 2 A4 (TB-01 exactness, the P11-A3 oracle: .NET's own [string]::Format): '{0:B}' -f 1e1300n is 4320 characters,
        and the bound said 3191. Generated: BigIntegers of 1-1500 digits (both signs), long, int, byte, under B, b, B<precision>, an
        alignment and two items. Every bound is at least the length .NET makes."""
        import random
        rng = random.Random(13)
        literals = ["1" + "0" * 1300 + "n", "-1" + "0" * 1300 + "n", "[long]::MinValue", "[long]::MaxValue", "[int]-5", "[byte]200", "255", "-1", "0"]
        for _ in range(40):
            literals.append(rng.choice(["", "-"]) + "".join(rng.choice("0123456789") for _ in range(rng.randint(1, 1500))).lstrip("0") + "1n")
        formats = ["{0:B}", "{0:b}", "{0:B64}", "{0:b3000}", "{0,10:B}", "x{0:B}y{0:b}", "{0:X}"]
        cases = [(lit, fmt) for lit in literals for fmt in formats]
        with tempfile.TemporaryDirectory(prefix="attr3-r13-p16a3-") as tmp:
            case_file = _long_path(Path(tmp)) / "cases.json"
            case_file.write_text(json.dumps([{"literal": l, "format": f} for l, f in cases]), encoding="utf-8")
            script = self.scanner_function_script(["Get-FormatLengthBound"]) + (
                f"$cases = Get-Content -LiteralPath '{case_file}' -Raw | ConvertFrom-Json\n"
                "$bad = [System.Collections.Generic.List[object]]::new(); $checked = 0\n"
                "foreach ($c in $cases) {\n"
                "  $raw = [scriptblock]::Create($c.literal).InvokeReturnAsIs()\n"
                "  try { $actual = [string]::Format([cultureinfo]::InvariantCulture, $c.format, [object[]]@($raw)) } catch { continue }\n"
                "  $checked++\n"
                "  $bound = Get-FormatLengthBound $c.format @(@{ value = [string]$raw; kind = 'number'; raw = $raw })\n"
                "  if ($bound -lt $actual.Length) { $bad.Add(@{ literal = $c.literal.Substring(0, [Math]::Min(20, $c.literal.Length)); format = $c.format; bound = $bound; actual = $actual.Length }) }\n"
                "}\n"
                "@{ checked = $checked; bad = @($bad) } | ConvertTo-Json -Depth 4 -Compress\n")
            out = self.run_probe(script, "attr3-r13-p16a3p-")
        got = json.loads(out)
        self.assertGreater(got["checked"], len(cases) // 2, got)
        self.assertEqual(got["bad"], [], "formats whose bound is below the length .NET makes:\n" + "\n".join(map(str, got["bad"][:20])))

    def test_r13_p16_a4_e4_binds_a_list_and_a_switch_value_as_powershell_does(self) -> None:
        """pass 3 A4 / pass 2 A5 verbatim: `Invoke-Command -ScriptBlock @({ 7 })` (an object[] PowerShell refuses for a [scriptblock]
        parameter) and `-NoNewScope:'bad'` (CannotConvertArgument) are not bound literal blocks. Siblings: -InitializationScript @({ }), a
        [scriptblock]-typed store of @({ }). Controls: ({ 7 }) and -NoNewScope:$true bind."""
        rows = {
            "array-block": ("Invoke-Command -ScriptBlock @({ 7 })\n", ["unproven-binding"]),
            "switch-string": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:'bad'\n", ["unproven-binding"]),
            "init-array": ("Start-Job -ScriptBlock { 7 } -InitializationScript @({ 8 })\n", ["unproven-binding"]),
            "typed-array": ("[scriptblock]$b = @({ 7 })\n& $b\n", ["unproven-binding"]),
            "control-paren": ("Invoke-Command -ScriptBlock ({ 7 })\n", []),
            "control-switch": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:$true\n", []),
        }
        self.assert_rows(rows, "attr3-r13-p16a4-")
        # r14 (sol r13 pass 3 A6): the switch-value rule lives in Test-SwitchValueConvertible, which Get-BoundOperands calls.
        script = self.scanner_function_script(["Get-BoundOperands", "Get-SessionCommand", "Get-GroupedOperand", "Test-SwitchValueConvertible", "Get-SafeConstantValue", "Get-SignedNumber",
                                               "Get-ArgumentBindingProblem", "Get-BindingConstant", "Get-AstSnippet"]) + (
            "$script:sessionCommands = @{}\n"
            "$out = [ordered]@{}\n"
            "foreach ($row in @(@('string', \"Invoke-Command -ScriptBlock { 7 } -NoNewScope:'bad'\"), @('variable', 'Invoke-Command -ScriptBlock { 7 } -NoNewScope:$x'),\n"
            "                   @('number', 'Invoke-Command -ScriptBlock { 7 } -NoNewScope:2'), @('true', 'Invoke-Command -ScriptBlock { 7 } -NoNewScope:$true'),\n"
            "                   @('false', 'Invoke-Command -ScriptBlock { 7 } -NoNewScope:$false'), @('bare', 'Invoke-Command -ScriptBlock { 7 } -NoNewScope'))) {\n"
            "  $t = $null; $e = $null\n"
            "  $ast = [System.Management.Automation.Language.Parser]::ParseInput($row[1], [ref]$t, [ref]$e)\n"
            "  $command = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true)\n"
            "  $out[$row[0]] = [bool](Get-BoundOperands $command 'Invoke-Command').problem\n"
            "}\n"
            "$out | ConvertTo-Json -Compress\n")
        got = json.loads(self.run_probe(script, "attr3-r13-p16a4p-"))
        # r13 pass 1 A1: the binder converts a number, $null and a parenthesised Boolean to a switch (only a string is refused).
        self.assertEqual(got, {"string": True, "variable": True, "number": False, "true": False, "false": False, "bare": False})

    def test_r13_p16_a5_a_module_replaced_between_resolution_and_read_has_no_identity(self) -> None:
        """pass 3 A5 (deterministic race): Get-PhysicalPath is wrapped so that, right after it resolves Real\\Extractor.psm1, the file at
        that path is replaced by one whose Probe emits 22. Read-ModuleFile must not hand the resolved identity the replacement's bytes: it
        returns no identity (the caller ends the run nonzero). Control: with no replacement it reads the file's own text."""
        verdicts = {}
        for label, replace in (("replaced", True), ("control", False)):
            with tempfile.TemporaryDirectory(prefix=f"attr3-r13-p16a5-{label}-") as tmp:
                td = _long_path(Path(tmp))
                (td / "Real").mkdir()
                module = td / "Real" / "Extractor.psm1"
                module.write_text("function Probe {\n    Write-Output 1\n}\n", encoding="utf-8")
                swap = ("    Remove-Item -LiteralPath $r -Force\n"
                        "    [IO.File]::WriteAllText($r, \"function Probe {`n    Write-Output 22`n}`n\")\n") if replace else ""
                script = ("$t = $null; $e = $null\n"
                          f"$ast = [System.Management.Automation.Language.Parser]::ParseFile('{SCANNER}', [ref]$t, [ref]$e)\n"
                          "foreach ($f in @($ast.FindAll({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and [object]::ReferenceEquals($x.Parent.Parent, $ast) }, $true))) {\n"
                          "  . ([scriptblock]::Create($f.Extent.Text))\n}\n"
                          "${function:Get-PhysicalPathReal} = ${function:Get-PhysicalPath}\n"
                          "$script:swapped = $false\n"
                          "function Get-PhysicalPath {\n"
                          "  $r = Get-PhysicalPathReal @args\n"
                          "  if (-not $script:swapped -and $null -ne $r) {\n"
                          "    $script:swapped = $true\n"
                          + swap +
                          "  }\n"
                          "  return $r\n"
                          "}\n"
                          "$read = $null; $threw = $false\n"
                          f"try {{ $read = Read-ModuleFile '{module}' }} catch {{ $threw = $true }}\n"
                          "@{ threw = $threw; physical = $(if ($null -ne $read) { $read.physical } else { $null }); text = $(if ($null -ne $read) { $read.text } else { $null }) } | ConvertTo-Json -Compress\n")
                verdicts[label] = json.loads(self.run_probe(script, f"attr3-r13-p16a5p-{label}-"))
        replaced = verdicts["replaced"]
        # r13 pass 1 A3: the module is held from its resolution, so the replacement may be refused outright; either way the resolved
        # identity never carries the replacement's bytes.
        self.assertTrue(replaced["threw"] or replaced["physical"] is None or "Write-Output 22" not in (replaced["text"] or ""),
                        f"a replaced module kept its identity with the replacement's bytes: {replaced}")
        self.assertIn("Write-Output 1", verdicts["control"]["text"] or "", verdicts["control"])
        self.assertFalse(verdicts["control"]["threw"], verdicts["control"])

    def test_r13_p16_a6_a_device_spelling_of_a_module_is_its_win32_spelling(self) -> None:
        """pass 3 A6 verbatim: -ModulePath 'C:\\...\\Extractor.psm1' is supplied and the call names '\\\\?\\C:\\...\\Extractor.psm1': one
        file, so the call binds (it was 'not a scanner -ModulePath module'). Siblings: '\\\\.\\' in the call; the '\\\\?\\' spelling as the
        scanner flag itself (it was a provider-qualified path that no file answered to). Control: '\\\\?\\...\\Extractor.psm1.' (a trailing
        dot is a different name under \\\\?\\, never normalized away) binds nothing."""
        with tempfile.TemporaryDirectory(prefix="attr3-r13-p16a6-") as tmp:
            td = _long_path(Path(tmp))
            module = td / "Extractor.psm1"
            module.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            spellings = {"extended": "\\\\?\\" + str(module), "device": "\\\\.\\" + str(module), "trailing-dot": "\\\\?\\" + str(module) + "."}
            for label, spelled in spellings.items():
                (td / f"{label}.ps1").write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{spelled}'\n", encoding="utf-8")
            (td / "flag.ps1").write_text(self.CALL, encoding="utf-8")
            result = run_scan(modules=[module], splice_sources=[td / f"{label}.ps1" for label in spellings])
            flag = run_bounded(scan_command(modules=["\\\\?\\" + str(module)], splice_sources=[td / "flag.ps1"]), SCAN_TIMEOUT_SECONDS)
        got = {label: self.call_tokens(result, f"{label}.ps1") for label in spellings}
        self.assertEqual(got, {"extended": [], "device": [], "trailing-dot": ["unproven-binding"]}, describe(result["splicedViolations"]))
        self.assertEqual(flag.returncode, 0, flag.stdout[:400] + flag.stderr[:400])
        flagged = json.loads(flag.stdout)
        self.assertEqual(([s["name"] for s in flagged["spliced"]], self.call_tokens(flagged, "flag.ps1")), (["Probe"], []), describe(flagged["splicedViolations"]))

    def test_r13_work_grows_linearly_in_each_input_class(self) -> None:
        """TB-01 scaling pins (counts at n, 2n, 4n through -CostCounters). P16-A7: n nested `if ($true) { Get-Date; ` blocks (each command
        walked its whole parent chain to its tree top, and each node of a module's top-level filter walked it to find a function), in a
        source and in a module. P16-A2: n copies of `Get-Variable -Name 'z*'` next to n distinct carriers $q<i> (every carrier read every
        wildcard command in the general list)."""
        def nested(size):
            return ("if ($true) { Get-Date; " * size + "}" * size + "\n") if size else ""

        def one_source(body):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                (run_dir / "src.ps1").write_text(body(size) + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def module_body(body):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]) + body(size), encoding="utf-8")
                (run_dir / "src.ps1").write_text(self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def wildcard_commands(size):
            return ("if (Get-Variable -Name 'z*' -ErrorAction SilentlyContinue) {}\n" * size
                    + "".join(f"$q{i:04d} = Get-Command Get-Date\nif ($null -ne $q{i:04d}) {{}}\n" for i in range(1, size + 1)))

        self.assert_linear({
            "p16-a7-nested-source": (one_source(nested), ("treeWalkWork",)),
            "p16-a7-nested-module": (module_body(nested), ("treeWalkWork",)),
            "p16-a2-wildcard-commands": (one_source(wildcard_commands), ("routeNodes", "routeChars")),
        })

    def test_r13b_a1_a_switch_value_the_binder_converts_still_binds(self) -> None:
        """r13 pass 1 A1 verbatim: `-NoNewScope:2`, `:$null` and `:($true)` are converted by PowerShell's binder (the call returns 7), so
        E4 must still read the literal block; S1's `Out-Null -Verbose:0` still discards. A string value stays a binding problem."""
        rows = {
            "number": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:2\n", []),
            "null": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:$null\n", []),
            "paren-true": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:($true)\n", []),
            "s1-out-null": ("Get-Command Get-Date | Out-Null -Verbose:0\n", []),
            "string": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:'2'\n", ["unproven-binding"]),
            # r13 pass 2 A1: a BigInteger literal is not convertible to a switch (CannotConvertArgument), in E4 and in S1's discard.
            "big-integer": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:1n\n", ["unproven-binding"]),
            "s1-big": ("Get-Command Get-Date | Out-Null -Verbose:1n\n", ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r13b-a1-")

    def test_r13b_a2_unc_spellings_of_one_share_are_one_module(self) -> None:
        """r13 pass 1 A2: the module is supplied as '\\\\localhost\\C$\\...\\Extractor.psm1' and the call names it as
        '\\\\LOCALHOST\\c$\\...' and as '\\\\?\\UNC\\LOCALHOST\\c$\\...': server and share names ignore case, so all are one file and bind.
        Skipped when this host has no administrative share."""
        if not os.path.exists("\\\\localhost\\C$\\Windows"):
            self.skipTest("this host has no \\\\localhost\\C$ administrative share")
        with tempfile.TemporaryDirectory(prefix="attr3-r13b-a2-") as tmp:
            td = _long_path(Path(tmp))
            local = td / "Extractor.psm1"
            local.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            tail = str(local)[2:]
            supplied = "\\\\localhost\\C$" + tail
            spellings = {"upper": "\\\\LOCALHOST\\c$" + tail, "device": "\\\\?\\UNC\\LOCALHOST\\c$" + tail}
            for label, spelled in spellings.items():
                (td / f"{label}.ps1").write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{spelled}'\n", encoding="utf-8")
            result = run_scan(modules=[supplied], splice_sources=[td / f"{label}.ps1" for label in spellings])
        got = {label: self.call_tokens(result, f"{label}.ps1") for label in spellings}
        self.assertEqual(got, {"upper": [], "device": []}, describe(result["splicedViolations"]))

    def test_r13b_a3_a_record_swapped_under_one_stamp_never_lends_its_bytes(self) -> None:
        """r13 pass 1 A3: right after Get-PhysicalPath resolves Real\\Extractor.psm1, its text is replaced by text of the SAME length whose
        Probe emits 2, and the creation and last-write times are set back (one stamp, two records). The resolved identity must never carry
        the second record's bytes: the read is refused, or the swap itself is (the file is held from its resolution)."""
        with tempfile.TemporaryDirectory(prefix="attr3-r13b-a3-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Real").mkdir()
            module = td / "Real" / "Extractor.psm1"
            module.write_text("function Probe {\n    Write-Output 1\n}\n", encoding="utf-8")
            script = ("$t = $null; $e = $null\n"
                      f"$ast = [System.Management.Automation.Language.Parser]::ParseFile('{SCANNER}', [ref]$t, [ref]$e)\n"
                      "foreach ($f in @($ast.FindAll({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and [object]::ReferenceEquals($x.Parent.Parent, $ast) }, $true))) {\n"
                      "  . ([scriptblock]::Create($f.Extent.Text))\n}\n"
                      "${function:Get-PhysicalPathReal} = ${function:Get-PhysicalPath}\n"
                      "$script:swapped = $false; $script:swapRefused = $false\n"
                      "function Get-PhysicalPath {\n"
                      "  $r = Get-PhysicalPathReal @args\n"
                      "  if (-not $script:swapped -and $null -ne $r) {\n"
                      "    $script:swapped = $true\n"
                      "    try {\n"
                      "      $c = [IO.File]::GetCreationTimeUtc($r); $w = [IO.File]::GetLastWriteTimeUtc($r)\n"
                      "      [IO.File]::WriteAllBytes($r, [byte[]]@([IO.File]::ReadAllBytes($r) | ForEach-Object { if ($_ -eq 0x31) { 0x32 } else { $_ } }))\n"
                      "      [IO.File]::SetCreationTimeUtc($r, $c); [IO.File]::SetLastWriteTimeUtc($r, $w)\n"
                      "    } catch { $script:swapRefused = $true }\n"
                      "  }\n"
                      "  return $r\n"
                      "}\n"
                      "$read = $null; $threw = $false\n"
                      f"try {{ $read = Read-ModuleFile '{module}' }} catch {{ $threw = $true }}\n"
                      "@{ threw = $threw; refused = $script:swapRefused; physical = $(if ($null -ne $read) { $read.physical } else { $null }); text = $(if ($null -ne $read) { $read.text } else { $null }) } | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r13b-a3p-"))
        self.assertFalse(got["physical"] is not None and "Write-Output 2" in (got["text"] or ""), f"the second record's bytes under the identity: {got}")

    def test_r13b_a4_one_command_with_many_wildcard_names_is_capped(self) -> None:
        """r13 pass 1 A4 verbatim: ONE Get-Variable lists 65 patterns 'q*<i>Z?' (all filed under head 'q', none matching $q0001). The cap
        counts patterns, not commands, so 65 fail closed and 64 bind."""
        def listing(count):
            return "if (Get-Variable -Name " + ", ".join(f"'q*{i:04d}Z?'" for i in range(count)) + " -ErrorAction SilentlyContinue) {}\n"
        def unicode_listing(count):
            # r13 pass 2 A6: a first pattern the census cannot file (non-ASCII) must not skip the width check.
            return ("if (Get-Variable -Name 'Ω*', " + ", ".join(f"'z*{i:04d}?'" for i in range(1, count))
                    + " -ErrorAction SilentlyContinue) {}\n")
        rows = {
            "past-cap": (listing(65) + self.CARRIER, ["unproven-binding"]),
            "under-cap": (listing(64) + self.CARRIER, []),
            "unicode-over": (unicode_listing(65) + self.CARRIER, ["unproven-binding"]),
            "unicode-within": (unicode_listing(64) + self.CARRIER, []),
        }
        self.assert_rows(rows, "attr3-r13b-a4-")

    def test_r13b_a5_destination_parameter_lookup_is_linear_over_nested_blocks(self) -> None:
        """r13 pass 1 A5 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): a template whose $Work line is followed by n nested
        `if ($true) { $d<i> = $Work; Write-Output 7 > $d<i>` blocks, no parameters anywhere. Each distinct destination name walked every
        enclosing block to look for a parameter of that name."""
        counts = []
        with tempfile.TemporaryDirectory(prefix="attr3-r13b-a5-") as tmp:
            td = _long_path(Path(tmp))
            empty = None
            for size in (0, ENGINE_COUNT_N, 2 * ENGINE_COUNT_N, 4 * ENGINE_COUNT_N):
                template = td / f"T{size}.ps1"
                body = "".join(f"if ($true) {{\n$d{i:04d} = $Work\nWrite-Output 7 > $d{i:04d}\n" for i in range(1, size + 1)) + "}\n" * size
                template.write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n" + body, encoding="utf-8")
                total = int(run_scan(templates=[template], cost_counters=True)["costCounters"]["treeWalkWork"])
                if empty is None:
                    empty = total
                else:
                    counts.append(total - empty)
        print(f"SCALING r13b-a5-destination-parameters: counts at n, 2n, 4n = {counts}")
        self.assertGreater(counts[0], 0, counts)
        self.assertLessEqual(counts[1] / counts[0], ENGINE_COUNT_DOUBLING_RATIO, counts)
        self.assertLessEqual(counts[2] / counts[0], ENGINE_COUNT_QUADRUPLING_RATIO, counts)

    def test_r14_q3_a6_a_signed_number_switch_value_binds(self) -> None:
        """r13 pass 3 A6 verbatim: `-NoNewScope:(- 1)` (a unary minus over a number, which the binder converts to a switch: the literal job
        emits 7) and `Out-Null -Verbose:(- 1)` (the stock sink still discards). Sibling: the common-parameter alias `Out-Null -db:(+ 1)`.
        Controls: `(- 1n)` (a BigInteger, CannotConvertArgument) and `(- 'x')` stay binding problems."""
        rows = {
            # r14: no label is a suffix of another (call_tokens matches a file by its name's ending).
            "e4-minus": ("Invoke-Command -NoNewScope:(- 1) -ScriptBlock { 7 }\n", []),
            "s1-unary-minus": ("Get-Command Get-Date | Out-Null -Verbose:(- 1)\n", []),
            "s1-alias-plus": ("Get-Command Get-Date | Out-Null -db:(+ 1)\n", []),
            "nested-minus": ("Invoke-Command -NoNewScope:(- (- 2)) -ScriptBlock { 7 }\n", []),
            "big-minus": ("Invoke-Command -NoNewScope:(- 1n) -ScriptBlock { 7 }\n", ["unproven-binding"]),
            "string-minus": ("Invoke-Command -NoNewScope:(- 'x') -ScriptBlock { 7 }\n", ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r14-q3a6-")

    def test_r14_q3_a2_the_name_pattern_cap_binds_every_route_proof(self) -> None:
        """r13 pass 3 A2 verbatim: ONE Get-Variable lists 65 patterns 'q*<i>Z?' and there is no carrier; the extractor call names its
        module through $PSScriptRoot (the root proof) or not at all (the defaults proof). Those proofs compared all 65 patterns directly and
        bound the call; past the cap the route is unreadable in every proof (fail closed). Control: 64 patterns bind."""
        def listing(count):
            return "if (Get-Variable -Name " + ", ".join(f"'q*{i:04d}Z?'" for i in range(count)) + " -ErrorAction SilentlyContinue) {}\n"
        root_call = "$r = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Extractor.psm1')\n"
        rows = {
            # Each row's file also ends with the default-module call (scan_rows appends CALL), so a root row holds two calls.
            "root-over": (listing(65) + root_call, ["unproven-binding", "unproven-binding"]),
            "defaults-over": (listing(65), ["unproven-binding"]),
            "root-within": (listing(64) + root_call, []),
            "defaults-within": (listing(64), []),
        }
        self.assert_rows(rows, "attr3-r14-q3a2-")

    def test_r14_q3_a1_patterns_the_census_cannot_file_are_capped(self) -> None:
        """r13 pass 3 A1 correctness rows: a pattern whose classes reduce to '?' only ('[z]') or that is not ASCII ('Ω*') cannot be filed;
        it still reaches every name it matches ('?????' reaches $q0001), and past the per-name cap (65 such patterns, none matching) the
        route is unreadable (fail closed), as for the filed patterns. Sibling: quoted 'variable:[z]' strings. 64 bind."""
        rows = {
            "matches": ("if (Get-Variable -Name '?????' -ErrorAction SilentlyContinue) {}\n" + self.CARRIER, ["unproven-binding"]),
            "class-over": ("if (Get-Variable -Name '[z]' -ErrorAction SilentlyContinue) {}\n" * 65 + self.CARRIER, ["unproven-binding"]),
            "class-within": ("if (Get-Variable -Name '[z]' -ErrorAction SilentlyContinue) {}\n" * 64 + self.CARRIER, []),
            "unicode-over": ("if (Get-Variable -Name '\u03a9*' -ErrorAction SilentlyContinue) {}\n" * 65 + self.CARRIER, ["unproven-binding"]),
            "string-over": ("$s = 'variable:[z]'\n" * 65 + self.CARRIER, ["unproven-binding"]),
            "string-within": ("$s = 'variable:[z]'\n" * 64 + self.CARRIER, []),
        }
        self.assert_rows(rows, "attr3-r14-q3a1-")

    def test_r14_work_grows_linearly_in_each_input_class(self) -> None:
        """TB-01 scaling pins (counts at n, 2n, 4n through -CostCounters). Q3-A1: n copies of `Get-Variable -Name '[z]'` (a pattern the census
        cannot file) next to n distinct carriers, and n filed 'z*' patterns next to n carriers with a non-ASCII name (which read every
        candidate). Q3-A4 = Q2-A3: n `Sink ${function:X}` S2 reads nested n `if ($true) {` blocks deep (the recipient lookup walked every
        enclosing block per read)."""
        def one_source(body):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                (run_dir / "src.ps1").write_text(body(size) + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def class_commands(size):
            return ("if (Get-Variable -Name '[z]' -ErrorAction SilentlyContinue) {}\n" * size
                    + "".join(f"$q{i:04d} = Get-Command Get-Date\nif ($null -ne $q{i:04d}) {{}}\n" for i in range(1, size + 1)))

        def unicode_names(size):
            return ("if (Get-Variable -Name 'z*' -ErrorAction SilentlyContinue) {}\n" * size
                    + "".join(f"${{q\u03a9{i:04d}}} = Get-Command Get-Date\nif ($null -ne ${{q\u03a9{i:04d}}}) {{}}\n" for i in range(1, size + 1)))

        def nested_s2(size):
            if not size:
                return ""
            return ("function X { 7 }\nfunction Sink { param([scriptblock]$Block) }\n" + "if ($true) {\n" * size
                    + "Sink ${function:X}\n" * size + "}\n" * size)

        self.assert_linear({
            "q3-a1-class-commands": (one_source(class_commands), ("routeNodes", "routeChars")),
            "q3-a1-unicode-names": (one_source(unicode_names), ("routeNodes", "routeChars")),
            "q3-a4-nested-s2": (one_source(nested_s2), ("treeWalkWork",)),
        })

    def test_r14_q3_a3_destination_names_declared_elsewhere_stay_linear(self) -> None:
        """r13 pass 3 A3 = pass 2 A2 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): the template declares every destination name as a
        parameter of an unrelated `function Unused`, then n nested `if ($true) { $d<i> = $Work; Write-Output 7 > $d<i>` blocks. Every name
        is in the tree's parameter set, so each walked its whole ancestor chain to learn no enclosing block declares it."""
        counts = []
        with tempfile.TemporaryDirectory(prefix="attr3-r14-q3a3-") as tmp:
            td = _long_path(Path(tmp))
            empty = None
            for size in (0, ENGINE_COUNT_N, 2 * ENGINE_COUNT_N, 4 * ENGINE_COUNT_N):
                template = td / f"T{size}.ps1"
                names = [f"$d{i:04d}" for i in range(1, size + 1)]
                unused = ("function Unused { param(" + ", ".join(names) + ") }\n") if size else ""
                body = "".join(f"if ($true) {{\n{n} = $Work\nWrite-Output 7 > {n}\n" for n in names) + "}\n" * size
                template.write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n" + unused + body, encoding="utf-8")
                total = int(run_scan(templates=[template], cost_counters=True)["costCounters"]["treeWalkWork"])
                if empty is None:
                    empty = total
                else:
                    counts.append(total - empty)
        print(f"SCALING r14-q3a3-declared-destination-parameters: counts at n, 2n, 4n = {counts}")
        self.assertGreater(counts[0], 0, counts)
        self.assertLessEqual(counts[1] / counts[0], ENGINE_COUNT_DOUBLING_RATIO, counts)
        self.assertLessEqual(counts[2] / counts[0], ENGINE_COUNT_QUADRUPLING_RATIO, counts)

    def test_r14_q3_a3_an_enclosing_parameter_still_makes_the_destination_unprovable(self) -> None:
        """Q3-A3 correctness control: the destination names a parameter of a script block that ENCLOSES the write (`& { param($d) ... }`), so
        the write goes wherever the caller says (R6); the same name declared only by an unrelated function does not (clean)."""
        verdicts = {}
        with tempfile.TemporaryDirectory(prefix="attr3-r14-q3a3c-") as tmp:
            td = _long_path(Path(tmp))
            shapes = {
                "enclosing": "& { param($d)\n$d = $Work\nif ($true) {\nWrite-Output 7 > $d\n}\n} 'x'\n",
                "unrelated": "function Unused { param($d) }\nif ($true) {\n$d = $Work\nWrite-Output 7 > $d\n}\n",
            }
            for label, body in shapes.items():
                template = td / f"{label}.ps1"
                template.write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n" + body, encoding="utf-8")
                result = run_scan(templates=[template])
                verdicts[label] = sorted({v.get("rule") for v in result.get("violations", []) if v.get("rule") == "R6"})
        self.assertEqual(verdicts, {"enclosing": ["R6"], "unrelated": []})

    def test_r14_q2_a5_an_admin_share_spelling_of_a_drive_path_is_one_module(self) -> None:
        """r13 pass 2 A5 verbatim: the module is supplied as 'C:\\...\\Extractor.psm1' and the call names '\\\\localhost\\C$\\...' (and the
        reverse, and '\\\\?\\UNC\\LOCALHOST\\c$\\...'): the administrative share of this host's drive C is that drive, so all are one file and
        bind. Skipped when this host has no administrative share."""
        if not os.path.exists("\\\\localhost\\C$\\Windows"):
            self.skipTest("this host has no \\\\localhost\\C$ administrative share")
        with tempfile.TemporaryDirectory(prefix="attr3-r14-q2a5-") as tmp:
            td = _long_path(Path(tmp))
            local = td / "Extractor.psm1"
            local.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            if not str(local)[:2].upper() == "C:":
                self.skipTest("the temporary directory is not on drive C")
            tail = str(local)[2:]
            spellings = {"share": "\\\\localhost\\C$" + tail, "device": "\\\\?\\UNC\\LOCALHOST\\c$" + tail, "drive": "C:" + tail}
            for label, spelled in spellings.items():
                (td / f"{label}.ps1").write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{spelled}'\n", encoding="utf-8")
            from_drive = run_scan(modules=[local], splice_sources=[td / f"{label}.ps1" for label in spellings])
            from_share = run_scan(modules=["\\\\localhost\\C$" + tail], splice_sources=[td / f"{label}.ps1" for label in spellings])
            both = run_scan(modules=[local, "\\\\localhost\\C$" + tail], splice_sources=[td / "drive.ps1"])
        got = {f"{supplied}-{label}": self.call_tokens(result, f"{label}.ps1")
               for supplied, result in (("drive", from_drive), ("share", from_share)) for label in spellings}
        self.assertEqual(got, {k: [] for k in got}, describe(from_drive["splicedViolations"] + from_share["splicedViolations"]))
        self.assertEqual(([s["name"] for s in both["spliced"]], self.call_tokens(both, "drive.ps1")), (["Probe"], []), describe(both["splicedViolations"]))

    def test_r14b_a1_name_blind_and_wide_general_candidates_stay_linear(self) -> None:
        """r14 pass 1 A1 verbatim (TB-01 scaling, counts at n, 2n, 4n): n computed member reads `$null = $map.$key` (a member name the scan
        cannot read, on a receiver that is no session) next to n carriers sat in the general list with no weight, and every carrier re-read
        all of them; one `Write-Output -OutVariable spare -InputObject ('x', ...)` with n literals had weight one, and every carrier walked
        its n operands."""
        def one_source(body):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                (run_dir / "src.ps1").write_text(body(size) + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def carriers(size):
            return "".join(f"$q{i:04d} = Get-Command Get-Date\nif ($null -ne $q{i:04d}) {{}}\n" for i in range(1, size + 1))

        def computed_members(size):
            return "$map = @{ a = 1 }\n$key = 'a'\n" + "$null = $map.$key\n" * size + carriers(size)

        def wide_operands(size):
            literals = ", ".join("'x'" for _ in range(size)) if size else "'x'"
            return f"Write-Output -OutVariable spare -InputObject ({literals})\n" + carriers(size)

        self.assert_linear({
            "r14b-a1-computed-members": (one_source(computed_members), ("routeNodes", "routeChars")),
            "r14b-a1-wide-operands": (one_source(wide_operands), ("routeNodes", "routeChars")),
        })

    def test_r14b_a2_general_and_filed_patterns_share_one_cap(self) -> None:
        """r14 pass 1 A2 verbatim: 32 `Get-Variable -Name '[z]' -ErrorAction SilentlyContinue` (general) and 33 'q*Z?' (filed under head
        'q') are 65 patterns every proof of $q0001 compares, so its route is unreadable (refused). Direct-proof sibling: 65 one-pattern
        '[z]' commands and no carrier, with the default and the $PSScriptRoot calls (the defaults and root proofs counted each command
        alone). Controls: 30 + 30, and 64 one-pattern commands, bind."""
        root_call = "$r = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Extractor.psm1')\n"
        general = "if (Get-Variable -Name '[z]' -ErrorAction SilentlyContinue) {}\n"
        filed = "if (Get-Variable -Name 'q*Z?' -ErrorAction SilentlyContinue) {}\n"
        bare = "if (Get-Variable -Name '[z]') {}\n"
        rows = {
            "mixed-over": (general * 32 + filed * 33 + self.CARRIER, ["unproven-binding"]),
            "mixed-within": (bare * 30 + "if (Get-Variable -Name 'q*Z?') {}\n" * 30 + self.CARRIER, []),
            "direct-over": (bare * 65 + root_call, ["unproven-binding", "unproven-binding"]),
            "direct-within": (bare * 64 + root_call, []),
        }
        self.assert_rows(rows, "attr3-r14b-a2-")

    def test_r14b_a3_a_share_spelling_binds_only_when_that_spelling_opens(self) -> None:
        """r14 pass 1 A3 (seam): the administrative-share mapping is wrapped so that '\\\\localhost\\NoSuchShareR14$\\...' (a share this host
        does not have) maps to the real local file. The extractor would open the UNC spelling and fail, so Get-PhysicalPath gives it no
        identity. Control: the local spelling resolves."""
        with tempfile.TemporaryDirectory(prefix="attr3-r14b-a3-") as tmp:
            td = _long_path(Path(tmp))
            module = td / "Extractor.psm1"
            module.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            unc = "\\\\localhost\\NoSuchShareR14$" + str(module)[2:]
            script = ("$t = $null; $e = $null\n"
                      f"$ast = [System.Management.Automation.Language.Parser]::ParseFile('{SCANNER}', [ref]$t, [ref]$e)\n"
                      "foreach ($f in @($ast.FindAll({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and [object]::ReferenceEquals($x.Parent.Parent, $ast) }, $true))) {\n"
                      "  . ([scriptblock]::Create($f.Extent.Text))\n}\n"
                      "function ConvertFrom-LoopbackAdminShare([string]$Full) {\n"
                      f"  if ($Full -eq '{unc}') {{ return '{module}' }}\n"
                      "  return $Full\n"
                      "}\n"
                      f"@{{ unc = (Get-PhysicalPath '{unc}'); local = (Get-PhysicalPath '{module}') }} | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r14b-a3p-"))
        self.assertIsNone(got["unc"], got)
        self.assertIsNotNone(got["local"], got)

    def test_r14b_a4_a_value_the_parameter_type_cannot_hold_is_a_binding_problem(self) -> None:
        """r14 pass 1 A4 verbatim: `Out-Null -OutBuffer:(+ 2147483648L)` (S1) and `Invoke-Command -ScriptBlock { 7 } -OutBuffer:(+ 2147483648L)`
        (E4) are CannotConvertArgument (OutBuffer is an Int32), so neither is a bound discard or literal job. Sibling: the unsigned literal
        2147483648L. Controls: -OutBuffer:(+ 2) and the switch -Verbose:(- 1) bind."""
        rows = {
            "s1-outbuffer-big": ("Get-Command Get-Date | Out-Null -OutBuffer:(+ 2147483648L)\n", ["unproven-binding"]),
            "e4-outbuffer-big": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:(+ 2147483648L)\n", ["unproven-binding"]),
            "e4-outbuffer-literal": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:2147483648L\n", ["unproven-binding"]),
            "e4-outbuffer-small": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:(+ 2)\n", []),
            "s1-verbose-signed": ("Get-Command Get-Date | Out-Null -Verbose:(- 1)\n", []),
        }
        self.assert_rows(rows, "attr3-r14b-a4-")

    def test_r14b_a5_call_tokens_reads_only_its_own_source(self) -> None:
        """r14 pass 1 A5 (advisory): call_tokens matched a source by the END of its name, so 'plus.ps1' also read 'long-plus.ps1'."""
        result = {"splicedViolations": [
            {"rule": "splice", "function": "", "source": "x/long-plus.ps1", "token": "unproven-binding"},
            {"rule": "splice", "function": "", "source": "x/plus.ps1", "token": "t2"},
        ]}
        self.assertEqual(self.call_tokens(result, "plus.ps1"), ["t2"])
        self.assertEqual(SplicedBodyScanR8SoundnessTests.call_tokens(result, "long-plus.ps1"), ["unproven-binding"])


    def test_r14c_a2_a_number_on_a_value_parameter_of_out_null_still_discards(self) -> None:
        """r14 pass 2 A2 verbatim: `Get-Host | Out-Null -OutBuffer:(+ 1)` binds (an Int32 holds 1) and Out-Null still discards, so S1
        contains the carrier. Siblings: the alias -ob:(+ 1) and the separated form -OutBuffer (+ 1). Control: (+ 2147483648L) is refused."""
        rows = {
            "s1-ob-signed": ("Get-Host | Out-Null -OutBuffer:(+ 1)\n", []),
            "s1-ob-alias": ("Get-Host | Out-Null -ob:(+ 1)\n", []),
            "s1-ob-separated": ("Get-Host | Out-Null -OutBuffer (+ 1)\n", []),
            "s1-ob-big": ("Get-Host | Out-Null -OutBuffer:(+ 2147483648L)\n", ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r14c-a2-")

    def test_r14c_a3_out_null_given_an_input_object_receives_no_pipeline(self) -> None:
        """r14 pass 2 A3 verbatim: `Get-Host | Out-Null -InputObject dummy -ErrorAction Stop` is InputObjectNotBound (the pipeline value has
        no parameter left), so Out-Null does not discard the carrier. Sibling: -InputObject:dummy. Control: a bare Out-Null discards."""
        rows = {
            "s1-inputobject": ("Get-Host | Out-Null -InputObject dummy -ErrorAction Stop\n", ["unproven-binding"]),
            "s1-inputobject-colon": ("Get-Host | Out-Null -InputObject:dummy\n", ["unproven-binding"]),
            "s1-bare": ("Get-Host | Out-Null\n", []),
        }
        self.assert_rows(rows, "attr3-r14c-a3-")

    def test_r14d_a4_a_spoofed_computer_name_is_not_this_host(self) -> None:
        """r14 pass 3 A4 (blocker): COMPUTERNAME is an environment variable a caller can set to a peer's name, so '\\\\scan-peer\\C$\\x'
        with COMPUTERNAME=scan-peer named the PEER's file but was mapped to this host's C:\\x. Only 'localhost' and '127.0.0.1' map.
        Controls: '\\\\localhost\\C$\\x' and '\\\\127.0.0.1\\c$\\x' are C:\\x."""
        script = self.scanner_function_script(["ConvertFrom-LoopbackAdminShare"]) + (
            "$env:COMPUTERNAME = 'scan-peer'\n"
            "@{ peer = (ConvertFrom-LoopbackAdminShare '\\\\scan-peer\\C$\\x\\Probe.psm1'); local = (ConvertFrom-LoopbackAdminShare '\\\\localhost\\C$\\x\\Probe.psm1');\n"
            "   loop = (ConvertFrom-LoopbackAdminShare '\\\\127.0.0.1\\c$\\x\\Probe.psm1') } | ConvertTo-Json -Compress\n")
        got = json.loads(self.run_probe(script, "attr3-r14d-a4-"))
        self.assertEqual(got, {"peer": "\\\\scan-peer\\C$\\x\\Probe.psm1", "local": "C:\\x\\Probe.psm1", "loop": "C:\\x\\Probe.psm1"})

    def test_r14c_a5_an_unreadable_prefix_is_read_once_not_per_name(self) -> None:
        """r14 pass 2 A5 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): a template whose Import-Module -Prefix the scan cannot read
        (the census is global), n `Write-Output 0` and n distinct receivers, each assigned a literal and then given a property. Every
        receiver's route proof walked the whole tree twice before it reached the prefix problem."""
        counts = []
        with tempfile.TemporaryDirectory(prefix="attr3-r14c-a5-") as tmp:
            td = _long_path(Path(tmp))
            empty = None
            for size in (0, ENGINE_COUNT_N, 2 * ENGINE_COUNT_N, 4 * ENGINE_COUNT_N):
                template = td / f"T{size}.ps1"
                body = ("$prefix = 'Check'\nImport-Module Microsoft.PowerShell.Utility -Prefix $prefix\n" + "Write-Output 0\n" * size
                        + "".join(f"$r{i:04d} = 'a'\n$r{i:04d}.Tag = 1\n" for i in range(1, size + 1)))
                template.write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n" + body, encoding="utf-8")
                total = int(run_scan(templates=[template], cost_counters=True)["costCounters"]["routeNodes"])
                if empty is None:
                    empty = total
                else:
                    counts.append(total - empty)
        print(f"SCALING r14c-a5-global-census-receivers: counts at n, 2n, 4n = {counts}")
        # The fix answers every receiver from the tree's cached prefix problem with no node walk at all (counts may be 0), so the pin is an
        # absolute linear bound: at most 8 route-node visits per receiver at each size (the RED counts were 39300 / 153600 / 607200).
        for size, count in zip((ENGINE_COUNT_N, 2 * ENGINE_COUNT_N, 4 * ENGINE_COUNT_N), counts):
            self.assertLessEqual(count, 8 * size, counts)

    def test_r15_p3_a6_an_extractor_call_the_scan_cannot_name_is_a_splice_finding(self) -> None:
        """r14 pass 3 A6 (blocker) verbatim: the whole source is `& (('Get-AttrCuda','EmbeddedFunctionSource') -join '') -Name 'Probe'`. E4
        knows the command name is fixed but unreadable, yet the splice inventory looked only for calls with a literal name, so the file had
        no call site and no finding. Siblings: a dot-sourced call, a name built by a format the bound cannot read, and a name that reduces to
        the extractor through a variable (`$c = 'Get-AttrCudaEmbeddedFunctionSource'; & $c`). Controls: a literal call binds, and a
        reduced name that is another command (`& $c` with $c = 'Get-Date') beside a literal call adds nothing."""
        literal = "Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n"
        rows = {
            "verbatim": ("& (('Get-AttrCuda','EmbeddedFunctionSource') -join '') -Name 'Probe'\n", ["unproven-binding"]),
            "dot": (". (('Get-AttrCuda','EmbeddedFunctionSource') -join '') -Name 'Probe'\n", ["unproven-binding"]),
            "cast-list": ("& ([string]@('Get-AttrCuda', 'EmbeddedFunctionSource')) -Name 'Probe'\n", ["unproven-binding"]),
            "reduced": ("$c = 'Get-AttrCuda' + 'EmbeddedFunctionSource'\n& $c -Name 'Probe'\n", ["unproven-binding"]),
            "control-literal": (literal, []),
            "control-other": ("$c = 'Get-Date'\n$null = & $c\n" + literal, []),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-r15-p3a6-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, (body, _) in rows.items():
                (td / f"{label}.ps1").write_text(body, encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"{label}.ps1" for label in rows])
        got = {label: self.call_tokens(result, f"{label}.ps1") for label in rows}
        self.assertEqual(got, {label: want for label, (_, want) in rows.items()}, describe(result["splicedViolations"]))

    def test_r15_p3_a1_a_value_the_parameter_validation_refuses_is_a_binding_problem(self) -> None:
        """r14 pass 3 A1 = pass 2 A1 verbatim: `Out-Null -OutBuffer:(- 1)` (S1) and `Invoke-Command -ScriptBlock { 7 } -OutBuffer:(- 1)` (E4)
        convert to an Int32 but fail OutBuffer's [ValidateRange(0, 2147483647)], so the binder refuses both. Siblings: a quoted number the
        binder converts ('-1', '2147483648') and a quoted value that is no number ('x'). Controls: -OutBuffer:'2' and -OutBuffer:(+ 2) bind."""
        rows = {
            "s1-outbuffer-negative": ("Get-Command Get-Date | Out-Null -OutBuffer:(- 1)\n", ["unproven-binding"]),
            "e4-outbuffer-negative": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:(- 1)\n", ["unproven-binding"]),
            "e4-outbuffer-quoted-negative": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:'-1'\n", ["unproven-binding"]),
            "e4-outbuffer-quoted-big": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer '2147483648'\n", ["unproven-binding"]),
            "s1-outbuffer-quoted-word": ("Get-Command Get-Date | Out-Null -OutBuffer 'x'\n", ["unproven-binding"]),
            "e4-outbuffer-quoted-small": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:'2'\n", []),
            "s1-outbuffer-signed-small": ("Get-Command Get-Date | Out-Null -OutBuffer:(+ 2)\n", []),
        }
        self.assert_rows(rows, "attr3-r15-p3a1-")
        # POSITIONAL-NUMBER (carried OPEN): a positional value is converted and validated for the slot it binds, as a named one is.
        script = self.scanner_function_script(["Get-BoundOperands", "Get-SessionCommand", "Get-GroupedOperand", "Test-SwitchValueConvertible", "Get-SafeConstantValue", "Get-SignedNumber",
                                               "Get-ArgumentBindingProblem", "Get-BindingConstant", "Get-AstSnippet"]) + (
            "$script:sessionCommands = @{}\n"
            "$out = [ordered]@{}\n"
            "foreach ($row in @(@('pos-negative', 'Start-Sleep (- 1)'), @('pos-quoted-negative', \"Start-Sleep '-1'\"), @('pos-word', \"Start-Sleep 'x'\"),\n"
            "                   @('named-negative', 'Start-Sleep -Seconds:(- 1)'), @('pos-ok', 'Start-Sleep 1'), @('pos-quoted-ok', \"Start-Sleep '2'\"))) {\n"
            "  $t = $null; $e = $null\n"
            "  $cmd = [System.Management.Automation.Language.Parser]::ParseInput($row[1], [ref]$t, [ref]$e).Find({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true)\n"
            "  $out[$row[0]] = [bool](Get-BoundOperands $cmd 'Start-Sleep').problem\n"
            "}\n"
            "$out | ConvertTo-Json -Compress\n")
        got = json.loads(self.run_probe(script, "attr3-r15-p3a1p-"))
        self.assertEqual(got, {"pos-negative": True, "pos-quoted-negative": True, "pos-word": True, "named-negative": True, "pos-ok": False, "pos-quoted-ok": False})

    def test_r15_p3_a2_a_private_function_is_no_recipient_for_a_nested_call(self) -> None:
        """r14 pass 3 A2 verbatim: `function private:Write-Output { ... }` is visible only in the file's own scope, so `Write-Output
        ${function:Produce}` inside `function Outer` runs the stock cmdlet and emits the script block. The recipient index read the bare name
        and judged visibility by text. A private recipient is not proven at all (fail closed, also in its own scope). Siblings: Private: in
        another case. Control: the same file without private: is S2."""
        tail = "function Produce { 7 }\nfunction Outer { Write-Output ${function:Produce} }\nOuter\n"
        rows = {
            "verbatim": ("function private:Write-Output { param($Value) 'private function' }\n" + tail, ["unproven-binding"]),
            "case": ("function PRIVATE:Write-Output { param($Value) 'private function' }\n" + tail, ["unproven-binding"]),
            "same-scope": ("function private:Write-Output { param($Value) }\nfunction Produce { 7 }\nWrite-Output ${function:Produce}\n", ["unproven-binding"]),
            "control": ("function Write-Output { param($Value) 'own function' }\n" + tail, []),
        }
        self.assert_rows(rows, "attr3-r15-p3a2-")

    def test_r15_p3_a5_nested_item_operand_chains_stay_linear(self) -> None:
        """r14 pass 3 A5 verbatim shape (TB-01 scaling, counts at n, 2n, 4n through -CostCounters): E0 = 'C:\\Attr3Fixture\\Extractor.psm1',
        E(k+1) = (Get-Item -LiteralPath E(k)).FullName, then `$null = E(n)`. Each Get-Item's engine-origin test walked its whole operand
        subtree (every inner Get-Item again) to learn whether it was built only from literals. Sibling: the same chain through Get-Content."""
        def chain(command):
            def build(run_dir, size):
                expr = "'C:\\Attr3Fixture\\Extractor.psm1'"
                for _ in range(size):
                    expr = f"({command} -LiteralPath {expr}).FullName"
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                (run_dir / "src.ps1").write_text(f"$null = {expr}\n" + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build
        every = ("routeNodes", "prefixSteps", "reduceVisits", "constantVisits", "prefixIndexWork", "aliasWork", "moduleNameWork",
                 "sessionChainWork", "routeChars", "literalWork", "typedStoreWork", "positionWork", "treeWalkWork")
        # Sibling input classes (the same eager operand walks, fixed by class): nested alias-command operands (Test-RouteOperand read every
        # string under each operand) and nested item-write operands (the variable-route census joined every string under each operand).
        def alias_chain(run_dir, size):
            expr = "'Get-Date'"
            for k in range(size):
                expr = f"(Set-Alias -Name a{k:04d} -Value {expr} -PassThru).Definition"
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (run_dir / "src.ps1").write_text(f"$null = {expr}\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
        self.assert_linear({
            "p3-a5-get-item-chain": (chain("Get-Item"), every),
            "p3-a5-get-content-chain": (chain("Get-Content"), every),
            "p3-a5-remove-item-chain": (chain("Remove-Item"), every),
            "p3-a5-set-alias-chain": (alias_chain, every),
        })

    def test_r15b_a1_null_and_list_values_are_bound_as_the_binder_binds_them(self) -> None:
        """r15 pass 1 A1 verbatim: `Invoke-Command -ScriptBlock { 7 } -OutBuffer:$null` (an Int32 refuses $null) and `Out-Null
        -OutBuffer:@(1)` (an object[] where an Int32 is required) are refused by the binder. Siblings: a comma list, and a mandatory
        parameter given '' or $null (Get-Item -LiteralPath, named and positional). Controls: -OutBuffer:(2) and a real path bind."""
        rows = {
            "e4-outbuffer-null": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:$null\n", ["unproven-binding"]),
            "s1-outbuffer-array": ("Get-Command Get-Date | Out-Null -OutBuffer:@(1)\n", ["unproven-binding"]),
            "s1-outbuffer-comma": ("Get-Command Get-Date | Out-Null -OutBuffer (1, 2)\n", ["unproven-binding"]),
            "s1-outbuffer-paren": ("Get-Command Get-Date | Out-Null -OutBuffer:(2)\n", []),
        }
        self.assert_rows(rows, "attr3-r15b-a1-")
        script = self.scanner_function_script(["Get-BoundOperands", "Get-SessionCommand", "Get-GroupedOperand", "Test-SwitchValueConvertible", "Get-SafeConstantValue", "Get-SignedNumber",
                                               "Get-ArgumentBindingProblem", "Get-BindingConstant", "Get-AstSnippet"]) + (
            "$script:sessionCommands = @{}\n"
            "$out = [ordered]@{}\n"
            "foreach ($row in @(@('literal-empty', \"Get-Item -LiteralPath ''\"), @('literal-null', 'Get-Item -LiteralPath $null'), @('positional-empty', \"Get-Item ''\"),\n"
            "                   @('literal-ok', \"Get-Item -LiteralPath 'C:\\Windows'\"), @('positional-ok', \"Get-Item 'C:\\Windows'\"))) {\n"
            "  $t = $null; $e = $null\n"
            "  $cmd = [System.Management.Automation.Language.Parser]::ParseInput($row[1], [ref]$t, [ref]$e).Find({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true)\n"
            "  $out[$row[0]] = [bool](Get-BoundOperands $cmd 'Get-Item').problem\n"
            "}\n"
            "$out | ConvertTo-Json -Compress\n")
        got = json.loads(self.run_probe(script, "attr3-r15b-a1p-"))
        self.assertEqual(got, {"literal-empty": True, "literal-null": True, "positional-empty": True, "literal-ok": False, "positional-ok": False})

    def test_r15b_a2_an_alias_closure_past_the_limit_may_be_the_extractor(self) -> None:
        """r15 pass 1 A2 (blocker) verbatim: `Set-Alias q00 Get-AttrCudaEmbeddedFunctionSource`, then q01 -> q00 ... q32 -> q31, and the only
        call `& ('{0}' -f 'q32') -Name 'Probe'`. The closure of q32 is past the limit, so the names read are partial and the extractor was
        never among them: no call site, no finding. Sibling: the literal call `q32 -Name 'Probe'`. Control: a short chain to Get-Date run
        by `&` beside a literal extractor call binds."""
        chain = "Set-Alias q00 Get-AttrCudaEmbeddedFunctionSource\n" + "".join(f"Set-Alias q{k:02d} q{k - 1:02d}\n" for k in range(1, 33))
        short = "Set-Alias q00 Get-Date\n" + "".join(f"Set-Alias q{k:02d} q{k - 1:02d}\n" for k in range(1, 6))
        # The verbatim source also holds `Set-Alias q00 Get-AttrCudaEmbeddedFunctionSource`, which the shadow rule already reported (token
        # splice, red-r15b-1.txt), so it was never silent; the call itself is now a finding too. The silent shape is the next test.
        rows = {
            "verbatim": (chain + "& ('{0}' -f 'q32') -Name 'Probe'\n", ["splice", "unproven-binding"]),
            "literal": (chain + "q32 -Name 'Probe'\n", ["splice", "unproven-binding"]),
            "control": (short + "$null = & ('{0}' -f 'q05')\nGet-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", []),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-r15b-a2-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, (body, _) in rows.items():
                (td / f"{label}.ps1").write_text(body, encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"{label}.ps1" for label in rows])
        got = {label: sorted(set(self.call_tokens(result, f"{label}.ps1"))) for label in rows}
        self.assertEqual(got, {label: want for label, (_, want) in rows.items()}, describe(result["splicedViolations"]))

    def test_r15b_a2_a_module_alias_past_the_limit_hides_no_extractor_call(self) -> None:
        """r15 pass 1 A2 (blocker), the silent shape: the first alias (`Set-Alias q00 Get-AttrCudaEmbeddedFunctionSource -Scope Global`) is in
        a -ModulePath module, so the source holds no shadow of the extractor; the source chains q01 -> q00 ... q32 -> q31 and its only call is
        `& ('{0}' -f 'q32') -Name 'Probe'` (or the literal `q32 -Name 'Probe'`). Both had no call site and no finding."""
        chain = "".join(f"Set-Alias q{k:02d} q{k - 1:02d}\n" for k in range(1, 33))
        rows = {
            "verbatim": chain + "& ('{0}' -f 'q32') -Name 'Probe'\n",
            "literal": chain + "q32 -Name 'Probe'\n",
        }
        with tempfile.TemporaryDirectory(prefix="attr3-r15b-a2m-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (td / "Aliases.psm1").write_text("Set-Alias q00 Get-AttrCudaEmbeddedFunctionSource -Scope Global\nfunction Unused {\n    1\n}\n", encoding="utf-8")
            for label, body in rows.items():
                (td / f"{label}.ps1").write_text(body, encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1", td / "Aliases.psm1"], splice_sources=[td / f"{label}.ps1" for label in rows])
        got = {label: sorted(set(self.call_tokens(result, f"{label}.ps1"))) for label in rows}
        self.assertEqual(got, {"verbatim": ["unproven-binding"], "literal": ["unproven-binding"]}, describe(result["splicedViolations"]))

    def test_r15b_a3_finding_text_of_nested_calls_stays_linear(self) -> None:
        """r15 pass 1 A3 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): E0 = 7, E(k+1) = `& (('Write','-Output') -join '') (E(k))`. Each
        nested call is a finding, and its text was the whole extent with whitespace collapsed, then cut to 160 characters: n nested calls
        read the sum of their extents. textChars counts the characters a finding's text reads."""
        def build(run_dir, size):
            expr = "7"
            for _ in range(size):
                expr = f"& (('Write','-Output') -join '') ({expr})"
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (run_dir / "src.ps1").write_text(f"$null = {expr}\n" + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
        self.assert_linear({"r15b-a3-nested-unnamed-calls": (build, ("textChars", "literalWork", "reduceVisits", "constantVisits", "treeWalkWork"))})

    def test_r15b_a4_a_module_read_twice_must_read_the_same_bytes(self) -> None:
        """r15 pass 1 A4: `-ModulePath 'M.psm1;M.psm1'` reads the module twice; a second read whose bytes differ (the file was replaced between
        the reads) was dropped because its physical path matched, so the scan kept the first body while the extractor reads the new one.
        Pure logic (the replacement between two reads needs no race here): a second read with the same bytes is the module again, with other
        bytes it throws. Control: the same module named twice scans with no finding."""
        script = self.scanner_function_script(["Test-ModuleReadSeen"]) + (
            "$seen = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
            "$out = [ordered]@{}\n"
            "$out.first = Test-ModuleReadSeen $seen 'C:\\m\\M.psm1' 'function Probe {\\n 7\\n}' 'M.psm1'\n"
            "$out.same = Test-ModuleReadSeen $seen 'C:\\m\\M.psm1' 'function Probe {\\n 7\\n}' 'M.psm1'\n"
            "try { $null = Test-ModuleReadSeen $seen 'C:\\m\\M.psm1' 'function Probe {\\n 8\\n}' 'M.psm1'; $out.changed = 'kept' } catch { $out.changed = 'threw' }\n"
            "$out.other = Test-ModuleReadSeen $seen 'C:\\m\\N.psm1' 'x' 'N.psm1'\n"
            "$out | ConvertTo-Json -Compress\n")
        got = json.loads(self.run_probe(script, "attr3-r15b-a4p-"))
        self.assertEqual(got, {"first": False, "same": True, "changed": "threw", "other": False})
        with tempfile.TemporaryDirectory(prefix="attr3-r15b-a4-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            (td / "src.ps1").write_text(self.CALL, encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1", td / "Extractor.psm1"], splice_sources=[td / "src.ps1"])
        self.assertEqual(self.call_tokens(result, "src.ps1"), [], describe(result["splicedViolations"]))

    def test_r15d_a1_a_module_labelled_keys_does_not_hide_the_path_index(self) -> None:
        """r15 pass 3 A1 verbatim shape: a module labelled 'Keys' (a file of that name at the repository root) made `$FullPaths.Keys` in the
        path index answer that module's path instead of the key collection, so no other module bound. Siblings: a label 'Count'. Read through
        PSBase, as every module-map read is (r12 pass 1 A2)."""
        script = self.scanner_function_script(["New-ModuleMap", "Select-ModuleKeysByFullPath"]) + (
            "$out = [ordered]@{}\n"
            "foreach ($label in @('Keys', 'Count', 'Values')) {\n"
            "  $texts = New-ModuleMap; $paths = New-ModuleMap\n"
            "  $texts[$label] = 'one'; $paths[$label] = 'C:\\x\\First.psm1'\n"
            "  $texts['tools/H.psm1'] = 'two'; $paths['tools/H.psm1'] = 'C:\\x\\H.psm1'\n"
            "  $keys = [string[]]@($texts.PSBase.Keys)\n"
            "  $out[$label] = @(Select-ModuleKeysByFullPath $keys $paths 'C:\\x\\H.psm1') -join ','\n"
            "}\n"
            "$out | ConvertTo-Json -Compress\n")
        got = json.loads(self.run_probe(script, "attr3-r15d-a1p-"))
        self.assertEqual(got, {"Keys": "tools/H.psm1", "Count": "tools/H.psm1", "Values": "tools/H.psm1"})

    def test_r15c_a2_a_prefix_the_scan_cannot_read_hides_no_extractor_call(self) -> None:
        """r15 pass 2 A2 (blocker) verbatim: `$p = 'X'; Import-Module M.psm1 -Prefix $p`, then the only call `Get-XAttrCudaEmbeddedFunctionSource
        -Name 'Probe'`. The prefix is unreadable, so the name may be the extractor; the call was dropped from the inventory with no finding.
        Sibling: the same name run by `&` from a constant string expression. (Through a variable, `$c = '...'; & $c`, the unreadable prefix
        also leaves $c's single binding unproven -- a Set-<prefix>Variable may rebind it -- so the name is a run-time value, the scan's
        declared limit.) Control: a readable -Prefix 'Y' with a call to another Get-X... name and a literal extractor call binds."""
        rows = {
            "verbatim": ("$p = 'X'\nImport-Module (Join-Path $PSScriptRoot 'Extractor.psm1') -Prefix $p\nGet-XAttrCudaEmbeddedFunctionSource -Name 'Probe'\n", ["unproven-binding"]),
            "reduced": ("$p = 'X'\nImport-Module (Join-Path $PSScriptRoot 'Extractor.psm1') -Prefix $p\n& ('Get-X' + 'AttrCudaEmbeddedFunctionSource') -Name 'Probe'\n", ["unproven-binding"]),
            "control": ("Import-Module (Join-Path $PSScriptRoot 'Other.psm1') -Prefix 'Y'\n$null = Get-XOtherThing\nGet-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", []),
        }
        with tempfile.TemporaryDirectory(prefix="attr3-r15c-a2-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, (body, _) in rows.items():
                (td / f"{label}.ps1").write_text(body, encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"{label}.ps1" for label in rows])
        got = {label: sorted(set(self.call_tokens(result, f"{label}.ps1"))) for label in rows}
        self.assertEqual(got, {label: want for label, (_, want) in rows.items()}, describe(result["splicedViolations"]))

    def test_r15c_a4_a_redirected_carrier_is_not_tested_in_place(self) -> None:
        """r15 pass 2 A4 verbatim: `if (Get-Command Get-Date > 'capture.txt') {}` writes the CommandInfo to the file before the if reads
        anything, so S1 does not contain it. Siblings: `*>&1` and `2>` on the carrier in a while condition. Control: the same if with no
        redirection is S1."""
        rows = {
            "verbatim": ("if (Get-Command Get-Date > 'capture.txt') {}\n", ["unproven-binding"]),
            "append": ("if (Get-Command Get-Date >> 'capture.txt') {}\n", ["unproven-binding"]),
            "while-merge": ("while (Get-Command Get-Date *>&1) { break }\n", ["unproven-binding"]),
            "control": ("if (Get-Command Get-Date) {}\n", []),
        }
        self.assert_rows(rows, "attr3-r15c-a4-")

    def test_r15c_a5_a_literal_value_the_scan_cannot_read_fails_closed(self) -> None:
        """r15 pass 2 A5 verbatim: `Invoke-Command -ScriptBlock { 7 } -OutBuffer:(0-1)`, `-OutBuffer:((- $true))`, `-OutBuffer:([int]-1)` and
        `-OutBuffer:@(1;2)` are refused by the binder. The last three are read by PowerShell's safe evaluator; (0-1) is built only from
        literals the scan cannot read, so on a validated Int32 parameter it fails closed. Control: -OutBuffer:([int]2) binds."""
        rows = {
            "difference": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:(0-1)\n", ["unproven-binding"]),
            "negated-true": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:((- $true))\n", ["unproven-binding"]),
            "cast": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:([int]-1)\n", ["unproven-binding"]),
            "statements": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:@(1;2)\n", ["unproven-binding"]),
            "control-cast": ("Invoke-Command -ScriptBlock { 7 } -OutBuffer:([int]2)\n", []),
        }
        self.assert_rows(rows, "attr3-r15c-a5-")

    def test_r15c_a6_path_bound_calls_against_many_modules_stay_linear(self) -> None:
        """r15 pass 2 A6 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): n inert modules and one source with n literal calls to Probe in
        M0001.psm1 by path. The path selector compared every module per call (n x n), outside every counter; moduleNameWork counts it."""
        def build(run_dir, size):
            modules = []
            for k in range(1, max(size, 1) + 1):
                text = standard_extractor_module(["Probe"]) if k == 1 else f"function Inert{k:04d} {{\n    {k}\n}}\n"
                (run_dir / f"M{k:04d}.psm1").write_text(text, encoding="utf-8")
                modules.append(run_dir / f"M{k:04d}.psm1")
            call = f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{run_dir / 'M0001.psm1'}'\n"
            (run_dir / "src.ps1").write_text(call * max(size, 1), encoding="utf-8")
            return modules, [run_dir / "src.ps1"]
        self.assert_linear({"r15c-a6-path-calls-many-modules": (build, ("moduleNameWork",))})

    def test_r16_a2_distinct_names_against_many_modules_stay_linear(self) -> None:
        """r15 pass 3 A2 = pass 4 A2 verbatim shapes (TB-01 scaling, counts at n, 2n, 4n). Variable paths: Mk.psm1 defines Probek and one
        source calls each Probek with -ModulePath $mk (an expression-valued path: every module is a candidate), so each distinct name probed
        every module (n x n regex probes, moduleNameWork). Explicit path: one module defines n functions and each call names it literally,
        so each distinct name searched the whole module again and counted the line breaks before its body (spliceLookupWork: the module
        text and caller entries the lookup reads). Sibling (r15 pass 3 A5 = pass 4 A7, pre-existing): n sources with the same call each
        compared against every earlier caller of the entry."""
        def variable_paths(run_dir, size):
            modules, lines = [], []
            for k in range(1, max(size, 1) + 1):
                path = run_dir / f"M{k:04d}.psm1"
                path.write_text(f"function Probe{k:04d} {{\n    7\n}}\n", encoding="utf-8")
                modules.append(path)
                if size:
                    lines.append(f"$m{k:04d} = '{path}'\n$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe{k:04d}' -ModulePath $m{k:04d}\n")
            (run_dir / "src.ps1").write_text("".join(lines) or "Get-Date\n", encoding="utf-8")
            return modules, [run_dir / "src.ps1"]

        def explicit_path(run_dir, size):
            module = run_dir / "M0001.psm1"
            module.write_text("".join(f"function Probe{k:04d} {{\n    7\n}}\n" for k in range(1, max(size, 1) + 1)), encoding="utf-8")
            calls = "".join(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe{k:04d}' -ModulePath '{module}'\n" for k in range(1, size + 1))
            (run_dir / "src.ps1").write_text(calls or "Get-Date\n", encoding="utf-8")
            return [module], [run_dir / "src.ps1"]

        def many_callers(run_dir, size):
            module = run_dir / "M.psm1"
            module.write_text("function Probe {\n    7\n}\n", encoding="utf-8")
            sources = []
            for k in range(1, max(size, 1) + 1):
                source = run_dir / f"Caller{k:04d}.ps1"
                source.write_text(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{module}'\n" if size else "Get-Date\n", encoding="utf-8")
                sources.append(source)
            return [module], sources

        self.assert_linear({
            "r16-a2-variable-paths-distinct-names": (variable_paths, ("moduleNameWork",)),
            "r16-a2-explicit-path-distinct-names": (explicit_path, ("spliceLookupWork",)),
            "r16-a2-many-callers": (many_callers, ("spliceLookupWork",)),
        })

    def test_r16_a2_the_definer_index_finds_what_the_extractor_regex_finds(self) -> None:
        """The definer index (one pass per module) against the extractor's own pattern as the oracle, `(?ms)^function\\s+<name>\\s*\\{.*?^\\}`,
        on generated module texts: names with dots and dashes, a header split over lines, a second definition, a header with no closing
        line, a name that is a prefix of another, and an indented header. Each generated (module, name) pair must give the same verdict and
        the same body and line. A name with whitespace or '{' in it is not a plain function name: the scan does not index it and the call
        is refused (fail closed), as row 'spaced-name' pins."""
        import random
        rng = random.Random(16)
        pieces = ["function Probe {\n    7\n}\n", "function Probe.Two\n{\n    8\n}\n", "function Pro {\n    1\n}\n", "  function Indented {\n}\n",
                  "function\n\tSplit {\n    2\n}\n", "function Probe-X {\n", "function Probe {\n    9\n}\n", "# function Commented {\n}\n",
                  "function Open {\n    3\n", "}\n", "function A{b {\n}\n", "function Last{\n}\n"]
        names = ["Probe", "Probe.Two", "Pro", "Indented", "Split", "Probe-X", "Commented", "Open", "A", "A{b", "Last", "Missing", "probe"]
        texts = ["".join(rng.choice(pieces) for _ in range(rng.randint(1, 8))) for _ in range(40)]
        script = self.scanner_function_script(["Get-ModuleDefinitionIndex", "Find-ModuleDefinition"]) + (
            "$out = [System.Collections.Generic.List[object]]::new()\n"
            f"$texts = ConvertFrom-Json '{json.dumps(texts)}'\n"
            f"$names = ConvertFrom-Json '{json.dumps(names)}'\n"
            "foreach ($text in $texts) {\n"
            "  $index = Get-ModuleDefinitionIndex $text\n"
            "  foreach ($name in $names) {\n"
            "    $found = Find-ModuleDefinition $index $text $name\n"
            "    $out.Add([ordered]@{ text = $text; name = $name; plain = ($null -ne $found); match = $(if ($null -ne $found -and $found.found) { $found.body } else { $null });\n"
            "                         line = $(if ($null -ne $found -and $found.found) { $found.line } else { 0 }) })\n"
            "  }\n"
            "}\n"
            "ConvertTo-Json -InputObject @($out) -Compress -Depth 4\n")
        got = json.loads(self.run_probe(script, "attr3-r16-a2p-"))
        mismatches = []
        for row in got:
            name = row["name"]
            plain = re.fullmatch(r"[^\s{]+", name) is not None
            if not plain:
                if row["plain"]:
                    mismatches.append(("indexed a non-plain name", name))
                continue
            oracle = re.search(r"(?ms)^function\s+" + re.escape(name) + r"\s*\{.*?^\}", row["text"])
            want = oracle.group(0) if oracle else None
            want_line = 1 + row["text"][:oracle.start()].count("\n") if oracle else 0
            if (row["match"], row["line"]) != (want, want_line):
                mismatches.append((name, row["text"], row["match"], want, row["line"], want_line))
        self.assertEqual(len(got), len(texts) * len(names))
        self.assertEqual(mismatches, [])

    def test_r16_a3_a_module_whose_bytes_change_but_decode_alike_is_a_change(self) -> None:
        """r15 pass 3 A3 = pass 4 A3 verbatim shape: the module is read twice (`-ModulePath 'M.psm1;M.psm1'`) and between the two reads its
        bytes gain a UTF-8 byte order mark (EF BB BF), which the decoder strips: the two texts are equal, so the second read counted as the
        module again and the scan went on. Read-ModuleFile answers a SHA-256 of the bytes it read (bytesSha256), and a second read is
        compared by it: the run ends nonzero. Control: the same bytes twice are the module again."""
        with tempfile.TemporaryDirectory(prefix="attr3-r16-a3-") as tmp:
            module = _long_path(Path(tmp)) / "M.psm1"
            script = self.scanner_function_script(["Read-ModuleFile", "Get-PhysicalPath", "ConvertFrom-DevicePathSpelling", "ConvertFrom-LoopbackAdminShare",
                                                   "Read-AllStreamBytes", "Test-ModuleReadSeen"]) + (
                f"$p = '{module}'\n"
                "$plain = [Text.Encoding]::UTF8.GetBytes(\"function Probe {`n    7`n}`n\")\n"
                "[IO.File]::WriteAllBytes($p, $plain)\n"
                "$a = Read-ModuleFile $p\n"
                "$a2 = Read-ModuleFile $p\n"
                "[IO.File]::WriteAllBytes($p, [byte[]](@(0xEF, 0xBB, 0xBF) + $plain))\n"
                "$b = Read-ModuleFile $p\n"
                "$seen = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "$out = [ordered]@{ sameText = ($a.text -ceq $b.text); samePhysical = ($a.physical -ceq $b.physical) }\n"
                "$out.first = Test-ModuleReadSeen $seen $a.physical $a.bytesSha256 'M.psm1'\n"
                "$out.again = Test-ModuleReadSeen $seen $a2.physical $a2.bytesSha256 'M.psm1'\n"
                "try { $null = Test-ModuleReadSeen $seen $b.physical $b.bytesSha256 'M.psm1'; $out.bom = 'kept' } catch { $out.bom = 'threw' }\n"
                "$out | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r16-a3p-"))
        self.assertEqual(got, {"sameText": True, "samePhysical": True, "first": False, "again": True, "bom": "threw"})
        self.assertIn("Test-ModuleReadSeen $modulePhysicalPaths $physical $moduleFile.bytesSha256 $modulePath", SCANNER.read_text(encoding="utf-8"))

    def test_r16_a4_a_constant_the_binder_reads_is_inert_and_only_an_output_redirection_escapes(self) -> None:
        """r15 pass 3 A4 verbatim: `Get-Command Get-Date | Out-Null -OutBuffer:([int]2)` is an S1 discard (the binder reads the cast and Int32
        validation accepts 2), and the switch siblings `Out-Null -Verbose:([bool]1)` and `Invoke-Command -ScriptBlock { 7 } -NoNewScope:([bool]1)`
        bind. r15 pass 4 A4 verbatim: `$null = Get-Command Get-Date 2>$null` and `$null = $(Get-Command Get-Date) 2>$null` discard the value
        (only the error stream is redirected). Controls: an Output file redirection and an all-stream merge still escape; a [char] switch
        value and a BigInteger are refused by the binder; a name with whitespace is not a plain function name (fail closed)."""
        rows = {
            "outbuffer-cast": ("Get-Command Get-Date | Out-Null -OutBuffer:([int]2)\n", []),
            "verbose-cast": ("Get-Command Get-Date | Out-Null -Verbose:([bool]1)\n", []),
            "nonewscope-cast": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:([bool]1)\n", []),
            "null-error-redirect": ("$null = Get-Command Get-Date 2>$null\n", []),
            "null-subexpr-error-redirect": ("$null = $(Get-Command Get-Date) 2>$null\n", []),
            "if-error-merge": ("if (Get-Command Get-Date 2>&1) {}\n", []),
            "control-output-file": ("$null = Get-Command Get-Date > 'capture.txt'\n", ["unproven-binding"]),
            "control-all-file": ("$null = Get-Command Get-Date *> 'capture.txt'\n", ["unproven-binding"]),
            "control-char-switch": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:([char]65)\n", ["unproven-binding"]),
            "control-bigint-switch": ("Invoke-Command -ScriptBlock { 7 } -NoNewScope:(1n)\n", ["unproven-binding"]),
            "spaced-name": ("$f = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe '\n", ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r16-a4-")

    def test_r16_a4_switch_values_agree_with_the_binder(self) -> None:
        """Differential (the binder is the oracle): generated switch values (casts to every primitive type of 0, 1, -1, 2 and '1', under signs
        and parentheses, $true, $false, $null, strings, lists) on Invoke-Command -NoNewScope:<value>. Test-SwitchValueConvertible true must mean
        the binder binds (soundness), and a value PowerShell's safe evaluator reads that the binder binds must be read as convertible
        (precision; a value the safe evaluator cannot read stays refused, fail closed)."""
        types = ["bool", "int", "long", "double", "decimal", "byte", "sbyte", "int16", "uint16", "uint32", "uint64", "single", "char", "string", "bigint"]
        values = ["0", "1", "-1", "2", "'1'", "''"]
        cases = [f"([{t}]{v})" for t in types for v in values] + [f"(- ([{t}]1))" for t in types]
        cases += ["$true", "$false", "$null", "($true)", "1", "(- 1)", "'x'", "(1n)", "@(1)", "(1, 2)", "([bool]'x')", "(1d)", "(0x10)", "(1kb)"]
        script = self.scanner_function_script(["Test-SwitchValueConvertible", "Get-SafeConstantValue", "Get-GroupedOperand"]) + (
            "$out = [ordered]@{}\n"
            f"foreach ($case in (ConvertFrom-Json '{json.dumps(cases).replace(chr(39), chr(39) * 2)}')) {{\n"
            "  $text = \"Invoke-Command -ScriptBlock { 7 } -NoNewScope:$case\"\n"
            "  $t = $null; $e = $null\n"
            "  $cmd = [System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$t, [ref]$e).Find({ param($x) $x -is [System.Management.Automation.Language.CommandParameterAst] -and $x.ParameterName -eq 'NoNewScope' }, $true)\n"
            "  $safe = $true; try { $null = $cmd.Argument.SafeGetValue() } catch { $safe = $false }\n"
            "  $binds = $true; try { $null = & ([scriptblock]::Create($text)) } catch { $binds = $false }\n"
            "  $out[$case] = @([bool](Test-SwitchValueConvertible $cmd.Argument), $binds, $safe)\n"
            "}\n"
            "$out | ConvertTo-Json -Compress\n")
        got = json.loads(self.run_probe(script, "attr3-r16-a4p-"))
        self.assertEqual(len(got), len(cases))
        unsound = sorted(case for case, (scanner, binds, _) in got.items() if scanner and not binds)
        imprecise = sorted(case for case, (scanner, binds, safe) in got.items() if safe and binds and not scanner)
        self.assertEqual((unsound, imprecise), ([], []))

    def test_r16b_a1_literal_paths_to_many_definers_stay_linear(self) -> None:
        """r16 pass 1 A1 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): n modules that each define Probe, and one literal -ModulePath call
        to Probe per module. Each call is its own one-module candidate set, and its definers were filtered from EVERY module that defines
        Probe (n x n, moduleNameWork)."""
        def build(run_dir, size):
            modules, calls = [], []
            for k in range(1, max(size, 1) + 1):
                path = run_dir / f"M{k:04d}.psm1"
                path.write_text("function Probe {\n    7\n}\n", encoding="utf-8")
                modules.append(path)
                if size:
                    calls.append(f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{path}'\n")
            (run_dir / "src.ps1").write_text("".join(calls) or "Get-Date\n", encoding="utf-8")
            return modules, [run_dir / "src.ps1"]
        self.assert_linear({"r16b-a1-literal-paths-many-definers": (build, ("moduleNameWork", "spliceLookupWork"))})

    def test_r16b_a3_an_expression_piped_into_the_stock_out_null_is_discarded_unbound(self) -> None:
        """r16 pass 1 A3 verbatim: `(Get-Command Get-Date) | Out-Null -OutBuffer:-1` and `... | Out-Null -InputObject 'unused'` discard the
        value: PowerShell runs `<expression> | Out-Null` (two elements, the stock Out-Null) as a discard and binds no parameter, so a refused
        argument does not stop it. Sibling: `& Out-Null`. Controls: a command-first pipeline and a three-element pipeline bind Out-Null (the
        refused -OutBuffer:-1 is a binding problem), and a script's own Out-Null function is not the discard."""
        rows = {
            "expr-outbuffer-refused": ("(Get-Command Get-Date) | Out-Null -OutBuffer:-1\n", []),
            "expr-inputobject": ("(Get-Command Get-Date) | Out-Null -InputObject 'unused'\n", []),
            "expr-ampersand": ("(Get-Command Get-Date) | & Out-Null -OutBuffer:-1\n", []),
            "control-command-first": ("Get-Command Get-Date | Out-Null -OutBuffer:-1\n", ["unproven-binding"]),
            "control-three-elements": ("(Get-Command Get-Date) | Write-Output | Out-Null -OutBuffer:-1\n", ["unproven-binding"]),
            "control-own-out-null": ("function Out-Null { param([Parameter(ValueFromPipeline)]$x) process { $x } }\n(Get-Command Get-Date) | Out-Null\n", ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r16b-a3-")

    def test_r16b_a4_import_module_with_a_false_passthru_is_no_carrier(self) -> None:
        """r16 pass 1 A4 verbatim: `Import-Module Microsoft.PowerShell.Management -PassThru:$false` (and `-Pas:$false`) emits no module, so it
        is no carrier. Sibling: `-PassThru:([int]0)`. Controls: a bare -PassThru, `-PassThru:$null` (the binder reads $null as present: one
        module is emitted) and `-PassThru:2` are carriers."""
        rows = {
            "passthru-false": ("Import-Module Microsoft.PowerShell.Management -PassThru:$false\n", []),
            "pas-false": ("Import-Module Microsoft.PowerShell.Management -Pas:$false\n", []),
            "passthru-zero-cast": ("Import-Module Microsoft.PowerShell.Management -PassThru:([int]0)\n", []),
            "control-passthru": ("Import-Module Microsoft.PowerShell.Management -PassThru\n", ["unproven-binding"]),
            "control-passthru-null": ("Import-Module Microsoft.PowerShell.Management -PassThru:$null\n", ["unproven-binding"]),
            "control-passthru-two": ("Import-Module Microsoft.PowerShell.Management -PassThru:2\n", ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r16b-a4-")

    def test_r16b_a4_a_switch_proven_false_agrees_with_the_binder(self) -> None:
        """Differential (the binder is the oracle): generated -PassThru values on `Import-Module Microsoft.PowerShell.Utility -PassThru:<value>`.
        Test-SwitchValueProvenFalse true must mean the command emits nothing (soundness); a value the safe evaluator reads on which the
        command emits nothing (and does not fail) must be proven false (precision)."""
        types = ["bool", "int", "long", "double", "decimal", "byte", "sbyte", "int16", "uint64", "single", "char", "string", "bigint"]
        values = ["0", "1", "-1", "'0'", "''"]
        cases = [f"([{t}]{v})" for t in types for v in values] + [f"(- ([{t}]0))" for t in types]
        cases += ["$true", "$false", "$null", "($false)", "0", "1", "(- 0)", "(0.0)", "(0d)", "'x'", "(1n)", "@(0)", "(0, 0)"]
        script = self.scanner_function_script(["Test-SwitchValueProvenFalse", "Test-SwitchValueConvertible", "Get-SafeConstantValue", "Get-GroupedOperand"]) + (
            "$out = [ordered]@{}\n"
            f"foreach ($case in (ConvertFrom-Json '{json.dumps(cases).replace(chr(39), chr(39) * 2)}')) {{\n"
            "  $text = \"Import-Module Microsoft.PowerShell.Utility -PassThru:$case\"\n"
            "  $t = $null; $e = $null\n"
            "  $cmd = [System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$t, [ref]$e).Find({ param($x) $x -is [System.Management.Automation.Language.CommandParameterAst] -and $x.ParameterName -eq 'PassThru' }, $true)\n"
            "  $safe = $true; try { $null = $cmd.Argument.SafeGetValue() } catch { $safe = $false }\n"
            "  $emitted = -1; try { $emitted = @(& ([scriptblock]::Create($text))).Count } catch { $emitted = -1 }\n"
            "  $out[$case] = @([bool](Test-SwitchValueProvenFalse $cmd.Argument), $emitted, $safe)\n"
            "}\n"
            "$out | ConvertTo-Json -Compress\n")
        got = json.loads(self.run_probe(script, "attr3-r16b-a4p-"))
        self.assertEqual(len(got), len(cases))
        unsound = sorted(case for case, (scanner, emitted, _) in got.items() if scanner and emitted >= 1)
        imprecise = sorted(case for case, (scanner, emitted, safe) in got.items() if safe and emitted == 0 and not scanner)
        self.assertEqual((unsound, imprecise), ([], []))

    def test_r17_a1_import_module_as_a_custom_object_is_a_carrier(self) -> None:
        """sol r17 pass 1 A1 verbatim: `foreach ($m in (Import-Module 'C:\\fixture\\Probe.psm1' -AsCustomObject -PassThru:$false)) { $member =
        'Get-ProbeValue'; $null = $m.$member }`. -AsCustomObject emits the module's custom object whatever -PassThru says (probed on
        PowerShell 7.6), and its script methods reach the module, so the r16 false-PassThru exemption dropped a carrier the base refused.
        Siblings: -AsCustomObject alone, its prefix -Asc, and -AsCustomObject:$null (the binder reads $null as present). Controls: both
        switches proven false, and a false -PassThru alone, emit nothing."""
        head = "foreach ($m in (Import-Module 'C:\\fixture\\Probe.psm1' {args})) {{ $member = 'Get-ProbeValue'; $null = $m.$member }}\n"
        rows = {
            "verbatim": (head.format(args="-AsCustomObject -PassThru:$false"), ["unproven-binding"]),
            "as-only": (head.format(args="-AsCustomObject"), ["unproven-binding"]),
            "asc-prefix": (head.format(args="-Asc -PassThru:$false"), ["unproven-binding"]),
            "as-null": (head.format(args="-AsCustomObject:$null -PassThru:$false"), ["unproven-binding"]),
            "control-both-false": (head.format(args="-AsCustomObject:$false -PassThru:$false"), []),
            "control-passthru-false": (head.format(args="-PassThru:$false"), []),
        }
        self.assert_rows(rows, "attr3-r17-a1-")

    def test_r17_a1_import_module_output_agrees_with_the_binder(self) -> None:
        """Differential (the binder is the oracle): every pairing of generated -PassThru and -AsCustomObject values (absent, bare, $true, $false,
        $null, numbers, casts, a string, a list; full names and prefixes) on `Import-Module <a script module> -Force <switches>`.
        Test-ImportModuleMayEmit false must mean the command emits nothing (soundness); a pairing whose values the safe evaluator reads on
        which the command emits nothing (and does not fail) must be read as emitting nothing (precision)."""
        values = ["", ":$true", ":$false", ":$null", ":0", ":1", ":([int]0)", ":([bool]1)", ":'x'", ":(0, 0)"]
        cases = []
        for passthru in [None] + values:
            for custom in [None] + values:
                parts = ([f"-PassThru{passthru}"] if passthru is not None else []) + ([f"-AsCustomObject{custom}"] if custom is not None else [])
                cases.append(" ".join(parts))
        cases += ["-Pas -Asc:$false", "-Pas:$false -Asc", "-Pas:$false -AsC:$false", "-AsCustom:0 -PassT:0"]
        with tempfile.TemporaryDirectory(prefix="attr3-r17-a1d-") as tmp:
            module = _long_path(Path(tmp)) / "Probe.psm1"
            module.write_text("function Get-ProbeValue { 42 }\nfunction Probe { 7 }\n", encoding="utf-8")
            script = self.scanner_function_script(["Test-ImportModuleMayEmit", "Test-SwitchValueProvenFalse", "Test-SwitchValueConvertible",
                                                   "Get-SafeConstantValue", "Get-GroupedOperand"]) + (
                "$out = [ordered]@{}\n"
                f"foreach ($case in (ConvertFrom-Json '{json.dumps(cases).replace(chr(39), chr(39) * 2)}')) {{\n"
                f"  $text = \"Import-Module '{module}' -Force $case\"\n"
                "  $t = $null; $e = $null\n"
                "  $cmd = [System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$t, [ref]$e).Find({ param($x) $x -is [System.Management.Automation.Language.CommandAst] }, $true)\n"
                "  $safe = $true\n"
                "  foreach ($p in @($cmd.CommandElements | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] -and $null -ne $_.Argument })) {\n"
                "    try { $null = $p.Argument.SafeGetValue() } catch { $safe = $false }\n"
                "  }\n"
                "  $emitted = -1; try { $emitted = @(& ([scriptblock]::Create($text))).Count } catch { $emitted = -1 }\n"
                "  $out[$case] = @([bool](Test-ImportModuleMayEmit $cmd), $emitted, $safe)\n"
                "}\n"
                "$out | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r17-a1dp-"))
        self.assertEqual(len(got), len(set(cases)))
        unsound = sorted(case for case, (scanner, emitted, _) in got.items() if not scanner and emitted >= 1)
        imprecise = sorted(case for case, (scanner, emitted, safe) in got.items() if safe and emitted == 0 and scanner)
        self.assertEqual((unsound, imprecise), ([], []))

    def test_r17_a2_nested_engine_values_stay_linear(self) -> None:
        """sol r17 pass 1 A2 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): n lines `$(` and `Get-Command Get-Date`, n-1 lines `)` and
        `) | Out-Null`. Get-EngineFlow walked every carrier up through every enclosing sub-expression (positionWork 152 / 560 / 2144 at 16 /
        32 / 64). Sibling input classes, fixed by class (each upward walk answers from a per-node memo; flowWalkWork counts the parent links
        the walks read): nested reads of one carrier variable (the S3 read flows), nested ${function:X} reads handed to a function the file
        defines (the S2 walk), nested parenthesised carriers under -and in an if condition (Test-CarrierValueFlowsOn), and a member chain
        whose names the scan cannot fold (the receiver walk of Test-MemberReceiverMayBeSession)."""
        def nested(prefix, item, tail="", wrap=""):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                body = (wrap + f"$(\n{item}\n" * size + ")\n" * (size - 1) + ")" + tail + "\n") if size else ""
                (run_dir / "src.ps1").write_text(prefix + body + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        def paren_carriers(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            expr = "(Get-Command Get-Date)"
            for _ in range(size):
                expr = f"((Get-Command Get-Date) -and {expr})"
            # A member name the scan cannot fold makes the receiver test read the tree's carriers (Test-TreeNamesSessionCarrier).
            body = (f"if ({expr}) {{}}\n" if size else "") + "$x = 1\n$null = $x.($args[0])\n"
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        def member_chain(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            body = "$x = 1\n$null = $x" + ".($args[0])" * max(size, 1) + "\n"
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        both = ("positionWork", "flowWalkWork")
        self.assert_linear({
            "r17-a2-nested-subexpression-carriers": (nested("", "Get-Command Get-Date", " | Out-Null"), both),
            "r17-a2-nested-variable-reads": (nested("$c = Get-Command Get-Date\n", "$c", " | Out-Null"), both),
            "r17-a2-nested-s2-reads": (nested("function X { 7 }\nfunction W { param($b) }\n", "${function:X}", "", "W "), both),
            "r17-a2-nested-paren-carriers": (paren_carriers, both),
            "r17-a2-member-chain": (member_chain, both),
        })

    def test_r17_a2_a_shared_walk_keeps_each_verdict(self) -> None:
        """The per-node flow memo must not change a verdict. Nested carriers discarded by `| Out-Null` are contained, the same nest piped into
        Write-Output escapes, an escape inside the nest still escapes, and a walk shared by a carrier (S3 target, contained) and a later read
        of another carrier variable (a read handed to an assignment escapes) keeps the read's own verdict whichever walk ran first. Controls:
        the carrier alone in the shared sub-expression is contained."""
        nest = "$(\nGet-Command Get-Date\n" * 3 + ")\n" * 2
        rows = {
            "nested-discarded": (nest + ") | Out-Null\n", []),
            "nested-emitted": (nest + ") | Write-Output\n", ["unproven-binding"]),
            "inner-escape": ("$(\nGet-Command Get-Date\n$(\nGet-Command Get-Date\n$y = $(Get-Command Get-Date)\n$y | Write-Output\n)\n) | Out-Null\n", ["unproven-binding"]),
            "read-after-origin": ("$d = $(\nGet-Command Get-Date\n$c\n)\n$c = Get-Command Get-Date\n", ["unproven-binding"]),
            "control-origin-only": ("$d = $(\nGet-Command Get-Date\n)\n", []),
        }
        self.assert_rows(rows, "attr3-r17-a2-")

    def test_r17b_a1_a_custom_module_object_has_no_data_members(self) -> None:
        """sol r17 pass 2 A1 verbatim: `$m = Import-Module 'C:\\fixture\\Probe.psm1' -AsCustomObject -PassThru:$false; $m.Definition`. The
        custom object's members are the module's exported functions as script methods (`.Definition` hands back a PSScriptMethod whose
        .Script reaches the module), so no member name is a data read: S3 contained it by the name Definition. Siblings: the prefix -Asc,
        `New-Module -AsCustomObject`, and a splat that may hold the switch. Controls: -PassThru's PSModuleInfo .Definition is data, and
        both switches proven false emit nothing."""
        rows = {
            "verbatim": ("$m = Import-Module 'C:\\fixture\\Probe.psm1' -AsCustomObject -PassThru:$false\n$m.Definition\n", ["unproven-binding"]),
            "asc-prefix": ("$m = Import-Module 'C:\\fixture\\Probe.psm1' -Asc\n$m.Definition\n", ["unproven-binding"]),
            "new-module": ("$m = New-Module -AsCustomObject -ScriptBlock { function Definition { 7 } }\n$m.Definition\n", ["unproven-binding"]),
            "splat": ("$p = @{ Name = 'C:\\fixture\\Probe.psm1' }\n$m = Import-Module @p\n$m.Definition\n", ["unproven-binding"]),
            "control-passthru": ("$m = Import-Module 'C:\\fixture\\Probe.psm1' -PassThru\n$m.Definition\n", []),
            "control-both-false": ("$m = Import-Module 'C:\\fixture\\Probe.psm1' -AsCustomObject:$false -PassThru:$false\n$m.Definition\n", []),
        }
        self.assert_rows(rows, "attr3-r17b-a1-")

    def test_r17b_a3_one_imported_alias_target_is_checked_once_per_tree(self) -> None:
        """sol r17 pass 2 A3 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): one module with a clean Probe and n top-level
        `Set-Alias -Name A<k> -Value Resolve-Attr3AuditLocalR17`, and n splice sources that each define Resolve-Attr3AuditLocalR17 and call
        Probe by the module's literal path. The unanswered imported targets were listed once per alias key and re-checked in every tree
        (n x n, aliasWork); they are now one entry per distinct target."""
        def build(run_dir, size):
            module = run_dir / "M.psm1"
            aliases = "".join(f"Set-Alias -Name A{k:04d} -Value Resolve-Attr3AuditLocalR17\n" for k in range(1, size + 1))
            module.write_text(standard_extractor_module(["Probe"]) + aliases, encoding="utf-8")
            sources = []
            for k in range(1, max(size, 1) + 1):
                source = run_dir / f"S{k:04d}.ps1"
                source.write_text("function Resolve-Attr3AuditLocalR17 { 'ok' }\n"
                                  f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{module}'\n", encoding="utf-8")
                sources.append(source)
            return [module], sources
        self.assert_linear({"r17b-a3-one-alias-target-many-trees": (build, ("aliasWork",))})

    def test_r17b_a4_every_route_pattern_that_may_reach_the_name_is_charged(self) -> None:
        """sol r17 pass 2 A4 verbatim: 65 copies of `$null = Get-Item -LiteralPath 'variable:PSScriptRoot*Z?' -ErrorAction SilentlyContinue`
        before a $PSScriptRoot-bound call. Each pattern shares the PSScriptRoot head (it may reach the name) but matches nothing, and the
        direct proof compared it without charging the 64-pattern budget the Get-Variable branch charges, so the 65th did not refuse.
        Siblings: the same route as a folded operand ('variable:' + '...') and as a ${variable:...} read. Controls: 64 of each bind."""
        call = "$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath (Join-Path $PSScriptRoot 'Extractor.psm1')\n"
        shapes = {
            "string": "$null = Get-Item -LiteralPath 'variable:PSScriptRoot*Z?' -ErrorAction SilentlyContinue\n",
            "folded": "$null = Get-Item -LiteralPath ('variable:' + 'PSScriptRoot*Z?') -ErrorAction SilentlyContinue\n",
            "drive-read": "$null = ${variable:PSScriptRoot*Z?}\n",
        }
        limit = 64  # the scanner's $script:routeInfixLimit
        self.assertIn(f"$script:routeInfixLimit = {limit}\n", SCANNER.read_text(encoding="utf-8"))
        rows = {}
        for label, line in shapes.items():
            rows[label] = (line * (limit + 1), ["unproven-binding"])
            # A folded operand on an item command is refused at any count (an operand the route proof reads as fail closed), so it has
            # no 64-copy control.
            if label != "folded":
                rows[f"control-{label}"] = (line * limit, [])
        with tempfile.TemporaryDirectory(prefix="attr3-r17b-a4-") as tmp:
            td = _long_path(Path(tmp))
            (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for label, (body, _) in rows.items():
                (td / f"{label}.ps1").write_text(body + call, encoding="utf-8")
            result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / f"{label}.ps1" for label in rows])
        got = {label: sorted(set(self.call_tokens(result, f"{label}.ps1"))) for label in rows}
        self.assertEqual(got, {label: want for label, (_, want) in rows.items()}, describe(result["splicedViolations"]))

    # r18: the scanner's cap on the distinct imported alias targets no module function or session command answers ($script:importedUnansweredLimit).
    IMPORTED_UNANSWERED_LIMIT = 32
    # r18 (sol r17 pass 3 A2): the stock-extractor noun's literal prefixes an Import-Module -Prefix may peel off (8, so 256 distinct subsets).
    R18_PREFIXES = ("A", "At", "Att", "Attr", "AttrC", "AttrCu", "AttrCud", "AttrCuda")

    @staticmethod
    def r18_two_level_alias_module(module: Path, count: int, *, extractor: bool = True) -> None:
        aliases = "".join(f"Set-Alias A{i:04d} U{i:04d}\nSet-Alias U{i:04d} Resolve-LaneLocal\n" for i in range(1, count + 1))
        module.write_text((standard_extractor_module(["Probe"]) if extractor else "function Probe {\n    7\n}\n") + aliases, encoding="utf-8")

    def test_r18_a1_two_level_imported_aliases_stay_linear(self) -> None:
        """sol r17 pass 3 A1 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): one module with n `Set-Alias A<i> U<i>` and n
        `Set-Alias U<i> Resolve-LaneLocal`, and n splice sources that each define Resolve-LaneLocal and call Probe by the module's literal
        path. No module function or session command answers the n distinct U<i> nor Resolve-LaneLocal, so the n+1 unanswered imported
        targets were re-checked in every tree (n x (n+1), aliasWork 272 / 1056 / 4160 at 16 / 32 / 64). A tree now reads at most
        $script:importedUnansweredLimit of them; past it the tree's aliases are unreadable (fail closed), so the work per tree is bounded."""
        def build(run_dir, size):
            module = run_dir / "M.psm1"
            self.r18_two_level_alias_module(module, size)
            sources = []
            for k in range(1, max(size, 1) + 1):
                source = run_dir / f"S{k:04d}.ps1"
                source.write_text("function Resolve-LaneLocal { 'ok' }\n"
                                  f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{module}'\n", encoding="utf-8")
                sources.append(source)
            return [module], sources
        self.assert_linear({"r18-a1-two-level-imported-aliases": (build, ("aliasWork",))})

    def test_r18_a1_imported_unanswered_targets_past_the_cap_fail_closed(self) -> None:
        """The cap is a fail-closed bound, pinned at its edge. A module whose imported aliases leave exactly the limit of distinct targets
        unanswered (limit-1 two-level chains plus Resolve-LaneLocal) still binds in a source that defines Resolve-LaneLocal; one more chain
        puts the count past the limit, and the same source is refused. Control: a source that answers none of them is refused at either
        size (the tree's own check, unchanged)."""
        limit = self.IMPORTED_UNANSWERED_LIMIT
        self.assertIn(f"$script:importedUnansweredLimit = {limit}\n", SCANNER.read_text(encoding="utf-8"))
        got = {}
        for label, chains in (("under", limit - 1), ("over", limit)):
            with tempfile.TemporaryDirectory(prefix=f"attr3-r18-a1-{label}-") as tmp:
                td = _long_path(Path(tmp))
                module = td / "M.psm1"
                self.r18_two_level_alias_module(module, chains)
                call = f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{module}'\n"
                (td / "answers.ps1").write_text("function Resolve-LaneLocal { 'ok' }\n" + call, encoding="utf-8")
                (td / "silent.ps1").write_text(call, encoding="utf-8")
                result = run_scan(modules=[module], splice_sources=[td / "answers.ps1", td / "silent.ps1"])
                for leaf in ("answers", "silent"):
                    got[f"{label}-{leaf}"] = sorted(set(self.call_tokens(result, f"{leaf}.ps1")))
        self.assertEqual(got, {"under-answers": [], "under-silent": ["unproven-binding"],
                               "over-answers": ["unproven-binding"], "over-silent": ["unproven-binding"]})

    def r18_prefix_subset_source(self, source: Path, j: int, base: Path, prefixed: Path) -> None:
        lines = [f"Import-Module '{base}'\n"]
        lines += [f"Import-Module '{prefixed}' -Prefix '{p}'\n" for bit, p in enumerate(self.R18_PREFIXES) if j >> bit & 1]
        source.write_text("".join(lines) + f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{base}'\n", encoding="utf-8")

    def test_r18_a2_prefix_subsets_share_the_module_walk(self) -> None:
        """sol r17 pass 3 A2 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): n modules (M0000 the stock extractor, the rest a clean
        Probe) and n sources; source j imports M0000 and then M0001 with -Prefix p for each set bit of j over literal prefixes of the
        extractor's noun (the finding's six, extended to eight so 4n sources stay distinct). Each subset is a new set of evaluated names,
        and each new set walked every module (n x n module visits, uncounted). The first module that replaces each NAME is now found once
        per name (moduleReplacementWork counts each module and each name read), and a set is merged from its names. Both counts are
        size // 5 (10 / 20 / 40 modules and sources): 4n of each passes 400 long paths, past the Windows command-line limit. Source 0
        imports all eight prefixes, so every size evaluates the same distinct names: a peel removes a leading part of one of the four
        evaluated nouns, so the names a run can evaluate are a fixed, small set (a verb and a suffix of a noun), and the module walk per
        name is what scales with the input."""
        def build(run_dir, size):
            size //= 5
            modules = [run_dir / f"M{i:04d}.psm1" for i in range(max(size, 2))]
            modules[0].write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for module in modules[1:]:
                module.write_text("function Probe {\n    7\n}\n", encoding="utf-8")
            sources = []
            for j in range(max(size, 1)):
                source = run_dir / f"S{j:04d}.ps1"
                self.r18_prefix_subset_source(source, j if j else (1 << len(self.R18_PREFIXES)) - 1, modules[0], modules[1])
                sources.append(source)
            return modules, sources
        self.assert_linear({"r18-a2-prefix-subsets": (build, ("moduleReplacementWork",))})

    def test_r18_a2_a_name_memo_keeps_each_sources_replacement(self) -> None:
        """The per-name memo must not change a verdict. M0001 defines, at top level, `function Get-CudaEmbeddedFunctionSource`, which an
        Import-Module -Prefix 'Attr' renames into the extractor. A source that imports M0001 with that prefix is refused (whether a source
        without it was read first or not), and one that imports it with another prefix, or without one, binds."""
        with tempfile.TemporaryDirectory(prefix="attr3-r18-a2m-") as tmp:
            td = _long_path(Path(tmp))
            base, renamer = td / "M0000.psm1", td / "M0001.psm1"
            base.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            renamer.write_text("function Get-CudaEmbeddedFunctionSource { 'x' }\n", encoding="utf-8")
            call = f"$e = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe' -ModulePath '{base}'\n"
            bodies = {
                "a-plain": f"Import-Module '{base}'\n",
                "b-renamed": f"Import-Module '{base}'\nImport-Module '{renamer}' -Prefix 'Attr'\n",
                "c-other-prefix": f"Import-Module '{base}'\nImport-Module '{renamer}' -Prefix 'Zz'\n",
                "d-renamed-again": f"Import-Module '{renamer}' -Prefix 'Attr'\nImport-Module '{base}'\n",
            }
            for label, body in bodies.items():
                (td / f"{label}.ps1").write_text(body + call, encoding="utf-8")
            result = run_scan(modules=[base, renamer], splice_sources=[td / f"{label}.ps1" for label in bodies])
        got = {label: sorted(set(self.call_tokens(result, f"{label}.ps1"))) for label in bodies}
        self.assertEqual(got, {"a-plain": [], "b-renamed": ["unproven-binding"], "c-other-prefix": [], "d-renamed-again": ["unproven-binding"]},
                         describe(result["splicedViolations"]))

    def test_r18_a3_stacked_scriptblock_constraints_stay_linear(self) -> None:
        """sol r17 pass 3 A3 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): n adjacent `[scriptblock]` constraints on `$b = { 7 }`.
        Each of the n conversions walked down to the variable, up to the assignment and down the left-hand chain again before the
        typed-store memo (512 / 2048 / 8192 wrapper links at 16 / 32 / 64, uncounted). Each chain end is now memoized per node
        (attrChainWork counts each wrapper link a walk reads). Sibling: the same chain in a spliced function's body."""
        def top_level(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            body = ("[scriptblock]" * size + "$b = { 7 }\n") if size else ""
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        def spliced_body(run_dir, size):
            body = ("    " + "[scriptblock]" * size + "$b = { 7 }\n") if size else ""
            text = standard_extractor_module() + "function Probe {\n" + body + "    Get-Date\n}\n"
            (run_dir / "Extractor.psm1").write_text(text, encoding="utf-8")
            (run_dir / "src.ps1").write_text(self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        self.assert_linear({"r18-a3-stacked-constraints": (top_level, ("attrChainWork",)),
                            "r18-a3-stacked-constraints-spliced": (spliced_body, ("attrChainWork",))})

    def test_r18_a3_a_shared_chain_keeps_each_verdict(self) -> None:
        """The per-node chain memo must not change a verdict. Stacked [scriptblock] constraints on a literal store bind (the finding's
        control: PowerShell accepts it and the block returns 7); the same chain storing a string, a later string store, a stacked
        conversion that is not an assignment target, and a [ValidateNotNull()] wrapper over a string store are runtime code."""
        rows = {
            "stacked-literal": ("[scriptblock][scriptblock][scriptblock]$b = { 7 }\n& $b\n", []),
            "stacked-string": ("[scriptblock][scriptblock]$b = 'Write-Output 8'\n& $b\n", ["unproven-binding"]),
            "stacked-later-store": ("[scriptblock][scriptblock]$b = { 7 }\n$b = 'Write-Output 8'\n& $b\n", ["unproven-binding"]),
            "stacked-not-target": ("$s = 'Write-Output 8'\n$x = [scriptblock][scriptblock]$s\n", ["unproven-binding"]),
            "validate-string": ("[ValidateNotNull()][scriptblock]$b = 'Write-Output 8'\n& $b\n", ["unproven-binding"]),
            "control-validate-literal": ("[ValidateNotNull()][scriptblock]$b = { 7 }\n& $b\n", []),
        }
        self.assert_rows(rows, "attr3-r18-a3-")

    def test_r18b_a1_s2_needs_a_definition_that_runs_before_the_read(self) -> None:
        """sol r18 pass 1 A1 verbatim core: `if ($false) { function Probe { 7 } }` and then `Take ${function:Probe}`. The definition never
        runs, so the read is the imported module's Probe, a module-bound script block (its .Module reaches the module's session), yet S2
        accepted it because the tree defines Probe somewhere. The read name now needs what the recipient needs: a definition that is a
        direct statement of a named block enclosing the read and ends before it, and no function: drive write of the name. Siblings: a
        later definition, one inside an uncalled function, and a removal through the function: drive. Control: a definition directly
        before the read."""
        take = "function Take { param($b) $b }\n"
        rows = {
            "verbatim": ("if ($false) { function Probe { 7 } }\n" + take + "$leaked = Take ${function:Probe}\n", ["unproven-binding"]),
            "later": (take + "$leaked = Take ${function:Probe}\nfunction Probe { 7 }\n", ["unproven-binding"]),
            "uncalled-function": ("function Outer { function Probe { 7 } }\n" + take + "$leaked = Take ${function:Probe}\n", ["unproven-binding"]),
            "removed": ("function Probe { 7 }\nRemove-Item -LiteralPath function:Probe\n" + take + "$leaked = Take ${function:Probe}\n", ["unproven-binding"]),
            "control": ("function Probe { 7 }\n" + take + "$leaked = Take ${function:Probe}\n", []),
        }
        self.assert_rows(rows, "attr3-r18b-a1-")

    def test_r18b_a2_nested_import_switch_values_stay_linear(self) -> None:
        """sol r18 pass 1 A2 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): E(1) = `Import-Module Microsoft.PowerShell.Utility
        -PassThru`, E(k+1) = `Import-Module Microsoft.PowerShell.Utility -PassThru:([bool](E(k)))`, tested by `if (E(n)) {}`. Every
        enclosing import's switch value was searched whole for a script block literal before the safe evaluator ran (n(n-1)/2 nested
        nodes, uncounted). The search now stops at the first command or script block (the safe evaluator reads neither), and
        safeValueWork counts each node it visits. Sizes are size // 5 (10 / 20 / 40 levels)."""
        def build(run_dir, size):
            size //= 5
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            expr = "Import-Module Microsoft.PowerShell.Utility -PassThru"
            for _ in range(max(size, 1) - 1):
                expr = f"Import-Module Microsoft.PowerShell.Utility -PassThru:([bool]({expr}))"
            body = f"if ({expr}) {{}}\n" if size else ""
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
        self.assert_linear({"r18b-a2-nested-import-switch-values": (build, ("safeValueWork",))})

    def test_r18c_a1_s2_refuses_a_file_that_imports_a_module(self) -> None:
        """sol r18 pass 2 A1 verbatim core: `function Probe { 7 }`, then `Import-Module '...Extractor.psm1' -Force`, then `Take
        ${function:Probe}`. A module imported from a script lands in the script's scope and replaces its Probe (probed on PowerShell 7.6:
        the read's .Module is the module), so the read hands out a module-bound block. S2 is not proven in a file that imports a module
        (Import-Module, ipmo, New-Module, Import-PSSession) or dot-sources a script. Siblings: ipmo, a dot-sourced file. Control: the same
        file without the import."""
        head = "function Probe { 7 }\nfunction Take { param($b) $b }\n"
        read = "$leaked = Take ${function:Probe}\n"
        rows = {
            "verbatim": (head + "Import-Module 'C:\\fixture\\Extractor.psm1' -Force\n" + read, ["unproven-binding"]),
            "ipmo": (head + "ipmo 'C:\\fixture\\Extractor.psm1'\n" + read, ["unproven-binding"]),
            "dot-source": (head + ". 'C:\\fixture\\Other.ps1'\n" + read, ["unproven-binding"]),
            "control": (head + read, []),
        }
        self.assert_rows(rows, "attr3-r18c-a1-")

    def test_r20_r18p2_a1_sib_a_computed_import_name_is_an_import(self) -> None:
        """R18P2-A1-SIB (carried OPEN from r18): `& ('Import-' + 'Module') M -Force` between `function Probe { 7 }` and `Take
        ${function:Probe}` imports M as `Import-Module M -Force` does, so the read may hand out M's module-bound Probe. A command name
        built at run time that reduces to an import command (through the file's aliases), or one built from literals the scan cannot
        read, is an import site for S2. Siblings: a reduced name held in a variable, New-Module and Import-PSSession aliases, an
        alias the file defines, a -join of literals. Controls: a reduced name that runs Get-Date, and the plain file."""
        head = "function Probe { 7 }\nfunction Take { param($b) $b }\n"
        read = "$leaked = Take ${function:Probe}\n"
        module = "'C:\\fixture\\Extractor.psm1'"
        rows = {
            "verbatim": (head + "& ('Import-' + 'Module') " + module + " -Force\n" + read, ["unproven-binding"]),
            "variable": (head + "$c = 'Import-' + 'Module'\n& $c " + module + "\n" + read, ["unproven-binding"]),
            "ipmo": (head + "& ('ip' + 'mo') " + module + "\n" + read, ["unproven-binding"]),
            "nmo": (head + "$null = & ('n' + 'mo') -ScriptBlock { function Probe { 8 } }\n" + read, ["unproven-binding"]),
            "ipsn": (head + "& ('Import-' + 'PSSession') -Session $null\n" + read, ["unproven-binding"]),
            "alias": ("Set-Alias Load Import-Module\n" + head + "& ('Lo' + 'ad') " + module + "\n" + read, ["unproven-binding"]),
            "join": (head + "& (('Import', 'Module') -join '-') " + module + "\n" + read, ["unproven-binding"]),
            "control-get-date": (head + "$null = & ('Get-' + 'Date')\n" + read, []),
            "control": (head + read, []),
        }
        self.assert_rows(rows, "attr3-r20-sib-")

    def test_r18c_a2_a_splatted_session_root_or_provider_read_is_an_origin(self) -> None:
        """sol r18 pass 2 A2 verbatim: `$leaked = Write-Output @Host` emits the host (probed on PowerShell 7.6), but Get-EngineOrigin returned
        '' for any splatted variable. Siblings: `Write-Output @function:Probe`, `@ExecutionContext`. Control: a splatted hashtable."""
        rows = {
            "verbatim": ("$leaked = Write-Output @Host\n", ["unproven-binding"]),
            "function-read": ("$leaked = Write-Output @function:Probe\n", ["unproven-binding"]),
            "execution-context": ("$leaked = Write-Output @ExecutionContext\n", ["unproven-binding"]),
            "control": ("$p = @{ InputObject = 1 }\n$leaked = Write-Output @p\n", []),
        }
        self.assert_rows(rows, "attr3-r18c-a2-")

    # r19 (sol r18 pass 3 A1, A3): assembly-qualified spellings of a type. The parser keeps the assembly in TypeName.FullName
    # ('System.Char,System.Private.CoreLib') and not in TypeName.Name, and PowerShell resolves the type the same way (probed on 7.6:
    # `[System.Char, System.Private.CoreLib]102` is 'f'; `[System.Management.Automation.ScriptBlock, System.Management.Automation]::Create`
    # returns a ScriptBlock; `[ref, System.Management.Automation]$z` passed to a [ref] parameter writes $z).
    R19_SCRIPTBLOCK_SPELLINGS = (
        "System.Management.Automation.ScriptBlock, System.Management.Automation",
        "Management.Automation.ScriptBlock,System.Management.Automation",
        " System.Management.Automation.ScriptBlock ,System.Management.Automation ",
        "System.Management.Automation.ScriptBlock, System.Management.Automation, Version=7.0.0.0, Culture=neutral, PublicKeyToken=31bf3856ad364e35",
    )
    R19_CHAR_SPELLINGS = (
        "System.Char, System.Private.CoreLib",
        "char, System.Private.CoreLib",
        " System.Char ,System.Private.CoreLib ",
        "System.Char, System.Private.CoreLib, Version=9.0.0.0, Culture=neutral",
    )

    def test_r19_a1_an_assembly_qualified_scriptblock_type_is_runtime_code(self) -> None:
        """sol r18 pass 3 A1 verbatim: `$b = [System.Management.Automation.ScriptBlock, System.Management.Automation]::Create('Write-Output
        7')` then `1 | ForEach-Object $b`. The anchored script-block type pattern read TypeName.FullName, which carries the assembly, so
        ::Create was not runtime code and the extractor call bound. Siblings (each spelling): a conversion that is not an assignment target,
        an -as conversion, and a later string store into a typed variable. Controls: a typed variable that holds only a literal block, and
        an untyped literal block."""
        rows = {}
        for k, spelling in enumerate(self.R19_SCRIPTBLOCK_SPELLINGS):
            rows[f"create-{k}"] = (f"$b = [{spelling}]::Create('Write-Output 7')\n1 | ForEach-Object $b\n", ["unproven-binding"])
            rows[f"convert-{k}"] = (f"$s = 'Write-Output 7'\n$x = [{spelling}]$s\n", ["unproven-binding"])
            rows[f"as-{k}"] = (f"$s = 'Write-Output 7'\n$x = $s -as [{spelling}]\n", ["unproven-binding"])
            rows[f"typed-later-store-{k}"] = (f"[{spelling}]$b = {{ 7 }}\n$b = 'Write-Output 8'\n& $b\n", ["unproven-binding"])
            rows[f"control-typed-literal-{k}"] = (f"[{spelling}]$b = {{ 7 }}\n& $b\n", [])
        rows["control-untyped-literal"] = ("$b = { Write-Output 7 }\n1 | ForEach-Object $b\n", [])
        self.assert_rows(rows, "attr3-r19-a1-")

    def test_r19_a3_an_assembly_qualified_char_cast_is_its_character_against_an_exact_oracle(self) -> None:
        """sol r18 pass 3 A3 verbatim: `Get-Item -LiteralPath (([System.Char, System.Private.CoreLib]102)+...+':Probe')` is function:Probe,
        an engine origin, but folding and the [char] census matched TypeName.FullName, which carries the assembly, and saw only ':Probe'.
        Property (an exact oracle, Python chr): generated code points under every spelling of the char type, the scalar and the array cast;
        a path whose characters spell 'function' (any case) is an origin, one that does not is not. Control: 'gunction:Probe'."""
        import random
        rng = random.Random(19)
        rows = {}
        def drive_row(label, codes, spelling, array):
            if array:
                name, comma, assembly = spelling.partition(",")
                operand = f"([string]::new([{name.strip()}[]{comma}{assembly}]@({', '.join(str(c) for c in codes)}))+':Probe')"
            else:
                operand = "(" + "+".join(f"([{spelling}]{c})" for c in codes) + "+':Probe')"
            spelled = "".join(chr(c) for c in codes)
            # r19 pass 1 A5: an assembly-qualified type may name ANOTHER assembly's type of that name, so its cast is a character the
            # scan cannot read: it may spell anything (fail closed). The exact oracle decides the unqualified spellings.
            qualified = "," in spelling
            want = ["unproven-binding"] if qualified or spelled.lower() == "function" else []
            rows[label] = (f"Get-Item -LiteralPath {operand} -ErrorAction SilentlyContinue\n", want)
        word = [ord(ch) for ch in "function"]
        drive_row("verbatim", word, "System.Char, System.Private.CoreLib", False)
        for k, spelling in enumerate(self.R19_CHAR_SPELLINGS + ("char", "System.Char", "Char")):
            drive_row(f"spelling-{k}", word, spelling, False)
            drive_row(f"array-{k}", word, spelling, True)
            upper = [ord(ch) if rng.random() < 0.5 else ord(ch.upper()) for ch in "function"]
            drive_row(f"mixed-case-{k}", upper, spelling, False)
            other = list(word)
            # Not the 'o' (index 6): ':Probe' holds one, and the array census counts letters in any order (an -f may reorder them).
            other[rng.choice([0, 1, 2, 3, 4, 5, 7])] = ord(rng.choice("gqxz"))
            drive_row(f"other-word-{k}", other, spelling, False)
        drive_row("control-gunction", [ord(ch) for ch in "gunction"], "System.Char", False)
        drive_row("qualified-gunction", [ord(ch) for ch in "gunction"], "System.Char, System.Private.CoreLib", False)
        for label, (body, want) in list(rows.items()):
            if label.startswith("array-"):
                self.assertIn("[]", body, label)
        self.assert_rows(rows, "attr3-r19-a3-")

    def test_r19_a2_an_alias_named_like_a_dictionary_member_is_an_alias(self) -> None:
        """sol r18 pass 3 A2 verbatim: `Set-Alias Keys Get-Date`. The overlay copy read $InitialMap.own.Keys, and PowerShell's member lookup
        on a hashtable answers a KEY before the property, so it enumerated the alias's targets (get-date) and then read .Count of the
        missing own['get-date'] entry: strict mode threw before the JSON. Siblings (the r12 pass 1 A2 class: every Keys / Values read of a
        map keyed by source names goes through PSBase): an alias named Values hid every other alias's targets, so an alias no command
        answers was not checked; Count; the same names on the module side. Controls: the unresolvable alias alone, and a plain alias."""
        rows = {
            "verbatim": ("Set-Alias Keys Get-Date\n", []),
            "values": ("Set-Alias Values Get-Date\n", []),
            "count": ("Set-Alias Count Get-Date\n", []),
            "values-hides-unresolved": ("Set-Alias Values Get-Date\nSet-Alias Zed Not-AR19-Command\n", ["unproven-binding"]),
            "keys-hides-unresolved": ("Set-Alias Keys Get-Date\nSet-Alias Zed Not-AR19-Command\n", ["unproven-binding"]),
            "control-unresolved": ("Set-Alias Zed Not-AR19-Command\n", ["unproven-binding"]),
            "control-plain": ("Set-Alias Zed Get-Date\n", []),
        }
        self.assert_rows(rows, "attr3-r19-a2-")

    def test_r19_a2_module_aliases_named_like_dictionary_members(self) -> None:
        """sol r18 pass 3 A2, module side: a -ModulePath module's top-level `Set-Alias Values Get-Date` (and Keys) is merged into the
        imported map through `.map.own.Keys` and measured through `.map.Values`, the same key-before-property lookup. The scan must
        finish and the splice must bind; a module alias that no command answers next to it must still make the call unproven."""
        cases = {
            "keys": ("Set-Alias Keys Get-Date\n", []),
            "values": ("Set-Alias Values Get-Date\n", []),
            "values-hides-unresolved": ("Set-Alias Values Get-Date\nSet-Alias Zed Not-AR19-Command\n", ["unproven-binding"]),
        }
        got = {}
        for label, (aliases, _) in cases.items():
            with tempfile.TemporaryDirectory(prefix=f"attr3-r19-a2m-{label}-") as tmp:
                td = _long_path(Path(tmp))
                (td / "Extractor.psm1").write_text(aliases + standard_extractor_module(["Probe"]), encoding="utf-8")
                (td / "src.ps1").write_text(self.CALL, encoding="utf-8")
                result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / "src.ps1"])
                got[label] = sorted(set(self.call_tokens(result, "src.ps1")))
        self.assertEqual(got, {label: want for label, (_, want) in cases.items()})

    def test_r19_r17p2_a2_a_module_that_changes_while_the_scan_runs_ends_the_run(self) -> None:
        """sol r17 pass 2 A2: the splice bodies are captured when the modules are read, at the start of the scan; a module replaced at the
        same path while the templates are scanned (Get-Date -> Write-Verbose 'changed') was reported and spliced with its FIRST body. Every
        module the scan read is read again (Read-ModuleFile) after the last phase, and its bytes must be the bytes it was read with
        (bytesSha256); otherwise the run ends nonzero with no verdict, as a module that changes between resolution and read does. Rows: the
        verbatim rewrite, a byte order mark only (decodes alike), a deleted module. Control: unchanged bytes. The call sits right before
        the verdict (pinned from the scanner's text)."""
        with tempfile.TemporaryDirectory(prefix="attr3-r19-r17p2a2-") as tmp:
            module = _long_path(Path(tmp)) / "Probe.psm1"
            script = self.scanner_function_script(["Assert-ModuleBytesUnchanged", "Read-ModuleFile", "Get-PhysicalPath", "ConvertFrom-DevicePathSpelling",
                                                   "ConvertFrom-LoopbackAdminShare", "Read-AllStreamBytes", "Test-ModuleReadSeen"]) + (
                f"$p = '{module}'\n"
                "$plain = [Text.Encoding]::UTF8.GetBytes(\"function Probe {`n    Get-Date`n}`n\")\n"
                "$changed = [Text.Encoding]::UTF8.GetBytes(\"function Probe {`n    Write-Verbose 'changed'`n}`n\")\n"
                "$out = [ordered]@{}\n"
                "function Test-Row([string]$Label, [scriptblock]$Change) {\n"
                "  [IO.File]::WriteAllBytes($p, $plain)\n"
                "  $seen = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "  $read = Read-ModuleFile $p\n"
                "  $null = Test-ModuleReadSeen $seen $read.physical $read.bytesSha256 'Probe.psm1'\n"
                "  & $Change\n"
                "  try { Assert-ModuleBytesUnchanged $seen; $script:out[$Label] = 'kept' } catch { $script:out[$Label] = 'threw' }\n"
                "}\n"
                "Test-Row 'control' { }\n"
                "Test-Row 'verbatim' { [IO.File]::WriteAllBytes($p, $changed) }\n"
                "Test-Row 'bom' { [IO.File]::WriteAllBytes($p, [byte[]](@(0xEF, 0xBB, 0xBF) + $plain)) }\n"
                "Test-Row 'deleted' { [IO.File]::Delete($p) }\n"
                "$out | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r19-r17p2a2p-"))
        self.assertEqual(got, {"control": "kept", "verbatim": "threw", "bom": "threw", "deleted": "threw"})
        text = SCANNER.read_text(encoding="utf-8")
        self.assertIn("Assert-ModuleBytesUnchanged $modulePhysicalPaths\n$verdict = [ordered]@{", text.replace("\r\n", "\n"))

    def test_r19_r17p2_a2_siblings_inputs_and_call_paths_that_change_while_the_scan_runs_end_the_run(self) -> None:
        """sol r17 pass 2 A2 siblings (the same stale read): a generator, template or splice source is read once and its verdict describes
        those bytes, and a call's spelled -ModulePath is bound mid-scan to the file it opens. Each read is recorded (Register-ScannedInput,
        Register-CallPathBinding) and checked again after the last phase (Assert-ScanInputsUnchanged): a rewritten or deleted input, a
        second read of one path with other bytes, and a spelling that no longer opens its bound file end the run. Controls: unchanged
        input and binding. The three read sites and the end-of-scan call are pinned from the scanner's text."""
        with tempfile.TemporaryDirectory(prefix="attr3-r19-r17p2a2s-") as tmp:
            td = _long_path(Path(tmp))
            source, module = td / "src.ps1", td / "Probe.psm1"
            # r19 pass 1 A1: a registered input is now HELD (read sharing only), so the change of each input row is made with the hold
            # released (Close-ScannedInputs), the end check after it; the hold itself is test_r19p1_a1.
            script = self.scanner_function_script(["Assert-ScanInputsUnchanged", "Get-ScannedInputHash", "Register-ScannedInput", "Register-CallPathBinding",
                                                   "Register-HeldInput", "Read-AllStreamBytes", "Close-ScannedInputs", "Get-PhysicalPath",
                                                   "ConvertFrom-DevicePathSpelling", "ConvertFrom-LoopbackAdminShare"]) + (
                f"$src = '{source}'; $mod = '{module}'\n"
                "$out = [ordered]@{}\n"
                "$script:heldInputs = [System.Collections.Generic.List[object]]::new()\n"
                "function Test-Row([string]$Label, [scriptblock]$Change) {\n"
                "  [IO.File]::WriteAllText($src, \"Get-Date`n\"); [IO.File]::WriteAllText($mod, \"function Probe { 7 }`n\")\n"
                "  $script:scannedInputBytes = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)\n"
                "  $script:scannedInputHashes = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "  $script:callPathBindings = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "  try {\n"
                "    $null = Register-ScannedInput $src\n"
                "    Register-CallPathBinding $mod (Get-PhysicalPath $mod)\n"
                "    Close-ScannedInputs\n"
                "    & $Change\n"
                "    Assert-ScanInputsUnchanged; $script:out[$Label] = 'kept'\n"
                "  } catch { $script:out[$Label] = 'threw' } finally { Close-ScannedInputs }\n"
                "}\n"
                "Test-Row 'control' { }\n"
                "Test-Row 'input-rewritten' { [IO.File]::WriteAllText($src, \"Write-Verbose 'changed'`n\") }\n"
                "Test-Row 'input-deleted' { [IO.File]::Delete($src) }\n"
                "Test-Row 'input-read-twice' { [IO.File]::WriteAllText($src, \"Get-Date; 1`n\"); $null = Register-ScannedInput $src }\n"
                "Test-Row 'call-path-gone' { [IO.File]::Delete($mod) }\n"
                "Test-Row 'call-path-rebound' { Register-CallPathBinding $mod 'C:\\elsewhere\\Probe.psm1' }\n"
                "$out | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r19-r17p2a2sp-"))
        self.assertEqual(got, {"control": "kept", "input-rewritten": "threw", "input-deleted": "threw", "input-read-twice": "threw",
                               "call-path-gone": "threw", "call-path-rebound": "threw"})
        text = SCANNER.read_text(encoding="utf-8").replace("\r\n", "\n")
        # r19 pass 2 A1: the three reads now decode the held bytes (Get-ScannedInputText; pinned in test_r19p2_a1).
        for needle in ("$text = Get-ScannedInputText $generator", "Invoke-Scan $file (Get-ScannedInputText $file)",
                       "ParseInput((Get-ScannedInputText $Path), $sourcePath, [ref]$tokens, [ref]$errors)",
                       "Register-CallPathBinding ([string]$site.bind.path) $physical",
                       "Assert-ScanInputsUnchanged\nAssert-ModuleBytesUnchanged $modulePhysicalPaths\n$verdict = [ordered]@{"):
            self.assertIn(needle, text)

    def test_r19p1_a1_an_input_is_held_from_its_first_read_to_the_verdict(self) -> None:
        """r19 adversary pass 1 A1: a check at the end cannot see an edit saved after it (while another module is checked) or an edit
        undone before it (the text scanned was never hashed). Every input the scan reads is now opened when it is first read and HELD,
        read sharing only, until the verdict is written, and its hash is taken from that handle: no writer can change it in between.
        Rows: a write and a replace-by-rename of a registered input are refused while it is held; after the handles are released the
        write succeeds (control). The module loop holds each module the same way, and the release follows the verdict."""
        with tempfile.TemporaryDirectory(prefix="attr3-r19p1-a1-") as tmp:
            td = _long_path(Path(tmp))
            source, other = td / "src.ps1", td / "other.ps1"
            script = self.scanner_function_script(["Get-ScannedInputHash", "Register-ScannedInput", "Register-HeldInput", "Close-ScannedInputs",
                                                   "Register-CallPathBinding", "Read-AllStreamBytes", "Get-PhysicalPath",
                                                   "ConvertFrom-DevicePathSpelling", "ConvertFrom-LoopbackAdminShare"]) + (
                f"$src = '{source}'; $other = '{other}'\n"
                "[IO.File]::WriteAllText($src, \"Get-Date`n\"); [IO.File]::WriteAllText($other, \"Get-Culture`n\")\n"
                "$script:scannedInputHashes = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "$script:scannedInputBytes = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)\n"
                "$script:callPathBindings = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "$script:heldInputs = [System.Collections.Generic.List[object]]::new()\n"
                "$null = Register-ScannedInput $src\n"
                "$out = [ordered]@{ text = [IO.File]::ReadAllText($src) }\n"
                "try { [IO.File]::WriteAllText($src, \"Get-Culture`n\"); $out.write = 'written' } catch { $out.write = 'refused' }\n"
                "try { [IO.File]::Move($other, $src, $true); $out.rename = 'replaced' } catch { $out.rename = 'refused' }\n"
                "Close-ScannedInputs\n"
                "try { [IO.File]::WriteAllText($src, \"Get-Culture`n\"); $out.after = 'written' } catch { $out.after = 'refused' }\n"
                "$out | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r19p1-a1p-"))
        self.assertEqual(got, {"text": "Get-Date\n", "write": "refused", "rename": "refused", "after": "written"})
        text = SCANNER.read_text(encoding="utf-8").replace("\r\n", "\n")
        # r20 pass 2 A2: the holds are released in the finally that closes the scan, after the verdict and on every path without one
        # (test_r20b_a2).
        self.assertIn("$verdict | ConvertTo-Json -Depth 6\n} finally {\n", text)
        self.assertRegex(text, r"\} finally \{\n(?:    #[^\n]*\n)*    Close-ScannedInputs\n\}\n")
        # r19 pass 2 A1: the module keeps Read-ModuleFile's own handle (no gap between the read and the hold).
        self.assertIn("Register-HeldInput $physical $moduleFile.held $moduleFile.bytes $moduleFile.bytesSha256\n", text)

    def test_r19p1_a2_every_module_spelling_must_open_its_file_at_the_end(self) -> None:
        """r19 adversary pass 1 A2 verbatim shape: -ModulePath C:\\fixture\\Current\\Probe.psm1 where Current is a junction to A; after the
        module read, Current is retargeted to B (the same Probe returning 8). The end check re-read A by its physical path, which still
        matched. Each -ModulePath spelling (a deduplicated second spelling and template-only mode too) is now bound to the file it opened
        (Register-CallPathBinding) and re-resolved at the end. Row: the retarget is refused. Control: no retarget."""
        with tempfile.TemporaryDirectory(prefix="attr3-r19p1-a2-") as tmp:
            td = _long_path(Path(tmp))
            for leaf, value in (("A", 7), ("B", 8)):
                (td / leaf).mkdir()
                (td / leaf / "Probe.psm1").write_text(f"function Probe {{\n    {value}\n}}\n", encoding="utf-8")
            script = self.scanner_function_script(["Assert-ScanInputsUnchanged", "Get-ScannedInputHash", "Register-CallPathBinding", "Get-PhysicalPath",
                                                   "ConvertFrom-DevicePathSpelling", "ConvertFrom-LoopbackAdminShare"]) + (
                f"$dir = '{td}'\n"
                "$out = [ordered]@{}\n"
                "foreach ($row in @('control', 'retarget')) {\n"
                "  $cur = Join-Path $dir \"Current-$row\"\n"
                "  $null = New-Item -ItemType Junction -Path $cur -Target (Join-Path $dir 'A')\n"
                "  $script:scannedInputHashes = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "  $script:callPathBindings = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "  $spelled = Join-Path $cur 'Probe.psm1'\n"
                "  Register-CallPathBinding $spelled (Get-PhysicalPath $spelled)\n"
                "  if ($row -eq 'retarget') { [IO.Directory]::Delete($cur); $null = New-Item -ItemType Junction -Path $cur -Target (Join-Path $dir 'B') }\n"
                "  try { Assert-ScanInputsUnchanged; $out[$row] = 'kept' } catch { $out[$row] = 'threw' }\n"
                "}\n"
                "$out | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r19p1-a2p-"))
        self.assertEqual(got, {"control": "kept", "retarget": "threw"})
        text = SCANNER.read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertIn("Register-CallPathBinding $moduleSpelling $physical\n", text)

    def test_r19p1_a3_s2_reads_the_definition_in_force_after_an_import(self) -> None:
        """r19 adversary pass 1 A3 verbatim: `function LocalProbe { 3 }; Import-Module Microsoft.PowerShell.Utility; function LocalProbe { 7 }`
        then `Take ${function:LocalProbe}`. The read takes the LAST definition before it (the one in force), which the import precedes; the
        first one was compared and S2 refused. Recipient variant: Take defined before and after the import. Controls: the only definition
        before the import is still refused (r18 pass 2 A1), and a definition after the read does not count."""
        rows = {
            "verbatim": ("function LocalProbe { 3 }\nImport-Module Microsoft.PowerShell.Utility\nfunction LocalProbe { 7 }\n"
                         "function Take { param($b) [void]$b }\nTake ${function:LocalProbe}\n", []),
            "recipient": ("function Take { param($b) [void]$b }\nImport-Module Microsoft.PowerShell.Utility\nfunction LocalProbe { 7 }\n"
                          "function Take { param($b) [void]$b }\nTake ${function:LocalProbe}\n", []),
            "control-import-after": ("function LocalProbe { 7 }\nfunction Take { param($b) [void]$b }\nImport-Module 'C:\\fixture\\Extractor.psm1' -Force\n"
                                     "Take ${function:LocalProbe}\n", ["unproven-binding"]),
            "control-later-definition": ("function LocalProbe { 3 }\nImport-Module 'C:\\fixture\\Extractor.psm1' -Force\nfunction Take { param($b) [void]$b }\n"
                                         "Take ${function:LocalProbe}\nfunction LocalProbe { 7 }\n", ["unproven-binding"]),
        }
        self.assert_rows(rows, "attr3-r19p1-a3-")

    def test_r19p1_a4_an_oversized_imported_wildcard_list_is_not_copied_per_tree(self) -> None:
        """r19 adversary pass 1 A4 (TB-01 scaling, counts at n, 2n, 4n): the r12c fixture (one module, n `[Alias('Review*')]` targets, n
        sources). Get-AliasContext copied the imported wildcard list into a new array for every tree, and the module alias pass and the
        module prefix census copied it per module, before the size refusal, uncounted. The list is now passed as the one shared object,
        every enumeration of it is charged to aliasWork, and a tree that already has a problem does not enumerate it."""
        def build(run_dir, size):
            module = standard_extractor_module(["Probe"]) + "".join(f"function ReviewTarget{i:04d} {{ [Alias('Review*')] param() 7 }}\n" for i in range(size))
            (run_dir / "Extractor.psm1").write_text(module, encoding="utf-8")
            for i in range(max(size, 1)):
                (run_dir / f"s{i:03d}.ps1").write_text(self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / f"s{i:03d}.ps1" for i in range(max(size, 1))]
        text = SCANNER.read_text(encoding="utf-8")
        for copy in ("@($script:importedAliases.wildcard)", "$wildcard = @(if ($Imported) { $script:importedAliases.wildcard })"):
            self.assertNotIn(copy, text)
        self.assert_linear({"r19p1-a4-imported-wildcard-copies": (build, ("aliasWork",))})

    def test_r19p1_a5_an_assembly_qualified_type_is_never_an_allowlisted_one(self) -> None:
        """r19 adversary pass 1 A5 verbatim: `$null = [System.Collections.Specialized.OrderedDictionary, System.Collections.Specialized]::new()`.
        The base refused it (R4: the assembly-qualified name is not the allowlisted one), and r19 stripped the assembly for EVERY type
        comparison, so it matched the allowlist. An assembly-qualified spelling may name another assembly's type of that name: it is
        stripped only where the scan REFUSES (script block, [ref], session types, the [char] census), never where it allows or folds.
        Siblings: the [string] look-through, the 'constructed:' origin and a [bool] discard. Control: the unqualified constructor."""
        cases = {
            "verbatim": "$null = [System.Collections.Specialized.OrderedDictionary, System.Collections.Specialized]::new()\n",
            "control": "$null = [System.Collections.Specialized.OrderedDictionary]::new()\n",
        }
        got = {}
        with tempfile.TemporaryDirectory(prefix="attr3-r19p1-a5-") as tmp:
            td = _long_path(Path(tmp))
            for label, line in cases.items():
                template = td / f"{label}.ps1"
                template.write_text("$Work = Join-Path 'C:\\mlvtmp' $JobId\n" + line, encoding="utf-8")
            result = run_scan(templates=[td / f"{label}.ps1" for label in cases])
            for label in cases:
                got[label] = sorted({v["rule"] for v in result["violations"] if str(v["source"]).endswith(f"{label}.ps1")})
        shown = json.dumps(result["violations"], indent=1)
        self.assertIn("R4", got["verbatim"], f"{got}\n{shown}")
        self.assertNotIn("R4", got["control"], f"{got}\n{shown}")
        text = SCANNER.read_text(encoding="utf-8")
        for needle in ("return 'constructed:' + $node.Expression.TypeName.FullName", "$Ast.Type.TypeName.FullName -ieq 'string'",
                       "-icontains $parent.Type.TypeName.FullName"):
            self.assertIn(needle, text)

    def test_r19p2_a1_an_input_is_read_from_the_bytes_held_not_by_its_spelling(self) -> None:
        """r19 adversary pass 2 A1 verbatim shape: -TemplateFile C:\\fixture\\Current\\T.ps1, Current a junction to A (Get-Date); it is
        retargeted to B (Get-Culture) after the hold and restored before the end check. The hold was on A's file, but ReadAllText and
        ParseFile reopened the SPELLING and read B. The text is now decoded from the bytes held at the first read (Get-ScannedInputText,
        the file its spelling opened then), every later read of that spelling reads them too, and the spelling is bound to that file
        (a retarget left in place ends the run). The module loop keeps Read-ModuleFile's own hold (-Keep), so there is no gap between the
        read and the hold. Rows: retargeted (text stays A's; end check throws), control (no retarget)."""
        with tempfile.TemporaryDirectory(prefix="attr3-r19p2-a1-") as tmp:
            td = _long_path(Path(tmp))
            for leaf, line in (("A", "Get-Date"), ("B", "Get-Culture")):
                (td / leaf).mkdir()
                (td / leaf / "T.ps1").write_text(line + "\n", encoding="utf-8")
            script = self.scanner_function_script(["Get-ScannedInputText", "Register-ScannedInput", "Get-ScannedInputHash", "Close-ScannedInputs",
                                                   "Register-HeldInput", "Read-AllStreamBytes",
                                                   "Register-CallPathBinding", "Assert-ScanInputsUnchanged", "Get-PhysicalPath",
                                                   "ConvertFrom-DevicePathSpelling", "ConvertFrom-LoopbackAdminShare"]) + (
                f"$dir = '{td}'\n"
                "$out = [ordered]@{}\n"
                "foreach ($row in @('control', 'retarget')) {\n"
                "  $script:scannedInputHashes = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "  $script:scannedInputBytes = [System.Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)\n"
                "  $script:callPathBindings = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)\n"
                "  $script:heldInputs = [System.Collections.Generic.List[object]]::new()\n"
                "  $script:scanCost = [ordered]@{ inputReadWork = 0L }\n"
                "  $cur = Join-Path $dir \"Current-$row\"\n"
                "  $null = New-Item -ItemType Junction -Path $cur -Target (Join-Path $dir 'A')\n"
                "  $spelled = Join-Path $cur 'T.ps1'\n"
                "  $first = (Get-ScannedInputText $spelled).Trim()\n"
                "  if ($row -eq 'retarget') { [IO.Directory]::Delete($cur); $null = New-Item -ItemType Junction -Path $cur -Target (Join-Path $dir 'B') }\n"
                "  $second = (Get-ScannedInputText $spelled).Trim()\n"
                "  try { Assert-ScanInputsUnchanged; $end = 'kept' } catch { $end = 'threw' }\n"
                "  Close-ScannedInputs\n"
                "  $out[$row] = \"$first|$second|$end\"\n"
                "}\n"
                "$out | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r19p2-a1p-"))
        self.assertEqual(got, {"control": "Get-Date|Get-Date|kept", "retarget": "Get-Date|Get-Date|threw"})
        text = SCANNER.read_text(encoding="utf-8").replace("\r\n", "\n")
        for needle in ("$text = Get-ScannedInputText $generator\n", "Invoke-Scan $file (Get-ScannedInputText $file)",
                       "ParseInput((Get-ScannedInputText $Path), $sourcePath, [ref]$tokens, [ref]$errors)",
                       "$moduleFile = Read-ModuleFile $modulePath -Keep\n"):
            self.assertIn(needle, text)
        for gone in ("[IO.File]::ReadAllText((Register-ScannedInput", "ParseFile((Register-ScannedInput"):
            self.assertNotIn(gone, text)

    def test_r19p2_a3_one_module_named_n_times_is_read_once(self) -> None:
        """r19 adversary pass 2 A3 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): one module of n lines named n times as -ModulePath.
        Each repeat was read in full (two stream copies and a hash read) before it was found to be the same module, and the end check
        repeated that: 6n(n+1) bytes, uncounted. A repeated spelling is now skipped before any read, a new spelling of a module already
        read is bound without reading it again (its bytes are held), and every byte the scan reads from an input is charged to
        inputReadWork."""
        def build(run_dir, size):
            module = run_dir / "M.psm1"
            module.write_text(standard_extractor_module(["Probe"]) + "#\n" * size, encoding="utf-8")
            (run_dir / "src.ps1").write_text(self.CALL, encoding="utf-8")
            return [module] * max(size, 1), [run_dir / "src.ps1"]
        self.assert_linear({"r19p2-a3-one-module-named-n-times": (build, ("inputReadWork",))})

    R20_CHAIN_LINKS = 20000

    def test_r20_a1_a_deep_assignment_chain_ends_in_a_verdict(self) -> None:
        """r20 adversary pass A1 verbatim: `$v0 = 'Get-Date'`, then `$v<i> = $v<i-1>` for i = 1 .. 20000, then `& $v20000`. The reducer
        followed each link by recursion before any link was memoized, so PowerShell ended the scan with CallDepthOverflow before its
        verdict. A chain is now reduced deepest first by a loop (Invoke-ReducePriming), so the verbatim chain reduces to Get-Date and
        binds; expression nesting past the depth bound has no value and fails closed. Siblings (each call site of the reducer, and the
        constant folder's own recursion): the chain naming Invoke-Expression (E4), the chain naming function:Probe under Set-Item before
        an S2 read (the engine drive operand), the chain naming the extractor (the unnamed extractor call check), and a '+' of 20000
        empty strings and 'Get-Date' as a command name (past the bound: refused). Control: a chain of 100 links."""
        n = self.R20_CHAIN_LINKS

        def chain(first: str, links: int) -> str:
            return f"$v0 = '{first}'\n" + "".join(f"$v{i} = $v{i - 1}\n" for i in range(1, links + 1))

        plus = "& (" + " + ".join(["''"] * n) + " + 'Get-Date')\n"
        s2 = "function Probe { 7 }\nfunction Take { param($b) $b }\n"
        rows = {
            "verbatim": (chain("Get-Date", n) + f"& $v{n}\n", []),
            "iex": (chain("Invoke-Expression", n) + f"& $v{n} 'Write-Output 7'\n", ["unproven-binding"]),
            # The write replaces Probe before the S2 read, so the read may hand out another block: a write the scan cannot read is one.
            "drive": (s2 + chain("function:Probe", n) + f"Set-Item -LiteralPath $v{n} -Value {{ 8 }}\n$leaked = Take ${{function:Probe}}\n",
                      ["unproven-binding"]),
            "extractor": (chain("Get-AttrCudaEmbeddedFunctionSource", n) + f"$x = & $v{n} -Name 'Probe'\n", ["unproven-binding"]),
            "plus": (plus, ["unproven-binding"]),
            "control": (chain("Get-Date", 100) + "& $v100\n", []),
        }
        self.assert_rows(rows, "attr3-r20-a1-")

    def test_r20_a2_reason_text_stays_linear_in_the_source(self) -> None:
        """r20 adversary pass A2 verbatim shape (TB-01 scaling, at n, 2n, 4n): `Get-Command Get-Date | ForEach-Object { '<8n a>'; $_ }`
        and n extractor calls. The whole pipeline line entered the file's shared escape reason, and every call's finding copied it: n
        findings of 8n characters each, n squared characters of JSON. Each source line a reason names is now a bounded snippet, the
        file-wide reasons are bounded where they are kept, and each finding's reason is bounded where it is added, so the reason text
        grows with n. Siblings: the escape through an argument of a long command line, through an assignment used as a value, and
        through an assignment to a long member target."""
        shapes = {
            "pipeline": lambda pad: "Get-Command Get-Date | ForEach-Object { '" + pad + "'; $_ }\n",
            "argument": lambda pad: "Write-Output (Get-Command Get-Date) '" + pad + "'\n",
            "value": lambda pad: "Write-Output ($null = Get-Command Get-Date) '" + pad + "'\n",
            "member": lambda pad: "$o = [pscustomobject]@{}\n$o." + pad + " = Get-Command Get-Date\n",
        }
        for label, head in shapes.items():
            with self.subTest(shape=label):
                totals = []
                for size in (ENGINE_COUNT_N, 2 * ENGINE_COUNT_N, 4 * ENGINE_COUNT_N):
                    with tempfile.TemporaryDirectory(prefix=f"attr3-r20-a2-{label}-") as tmp:
                        td = _long_path(Path(tmp))
                        (td / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                        (td / "src.ps1").write_text(head("a" * (8 * size)) + self.CALL * size, encoding="utf-8")
                        result = run_scan(modules=[td / "Extractor.psm1"], splice_sources=[td / "src.ps1"])
                    reasons = [f["reason"] for f in result["splicedViolations"]]
                    self.assertGreaterEqual(len(reasons), size, f"{label}: every call is refused at n={size}")
                    totals.append(sum(len(r) for r in reasons))
                print(f"SCALING r20-a2-{label}: reason characters at n, 2n, 4n = {totals}")
                self.assertLessEqual(totals[1] / totals[0], ENGINE_COUNT_DOUBLING_RATIO, f"{label}: reason characters {totals}")
                self.assertLessEqual(totals[2] / totals[0], ENGINE_COUNT_QUADRUPLING_RATIO, f"{label}: reason characters {totals}")

    def test_r20b_a1_a_format_bound_reads_its_arguments_once(self) -> None:
        """r20 adversary pass 2 A1 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): `& ('Get-Date' + n copies of '{0}' -f n empty
        strings)`. Get-FormatLengthBound copied the whole argument list (`@($Arguments)`) twice per format item, n squared element
        copies, uncounted. The list is now read once, and formatBoundWork counts each argument read and each format item. Sibling: the
        same format as a -LiteralPath operand of Get-Item (Test-EngineDriveOperand's reduction)."""
        def command(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            body = ("& ('Get-Date" + "{0}" * size + "' -f " + ", ".join(["''"] * size) + ")\n") if size else ""
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        def operand(run_dir, size):
            (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            body = ("$null = Get-Item -LiteralPath ('C:\\Windows" + "{0}" * size + "' -f " + ", ".join(["''"] * size) + ")\n") if size else ""
            (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
            return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]

        self.assert_linear({"r20b-a1-format-command": (command, ("formatBoundWork",)),
                            "r20b-a1-format-operand": (operand, ("formatBoundWork",))})

    def test_r20b_a2_a_scan_that_throws_releases_its_input_holds(self) -> None:
        """r20 adversary pass 2 A2 verbatim shape: the scanner dot-sourced in a try/catch with -ModulePath M.psm1 and an absent
        -TemplateFile. The module was held (read sharing only) from its read, the missing template threw, and only the success path
        released the holds, so the caught failure left M.psm1 locked against writers in the caller's session. Every hold is now released
        when the scan ends, with or without a verdict. Control: the same scan with the template present also releases them."""
        with tempfile.TemporaryDirectory(prefix="attr3-r20b-a2-") as tmp:
            td = _long_path(Path(tmp))
            module = td / "M.psm1"
            module.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            present = td / "T.ps1"
            present.write_text("Get-Date\n", encoding="utf-8")
            script = ("$out = [ordered]@{}\n"
                      f"foreach ($row in @(@('absent', '{td / 'Absent.ps1'}'), @('present', '{present}'))) {{\n"
                      f"  try {{ $null = . '{SCANNER}' -ModulePath '{module}' -TemplateFile $row[1]; $end = 'verdict' }} catch {{ $end = 'threw' }}\n"
                      f"  try {{ $s = [IO.File]::Open('{module}', 'Open', 'ReadWrite', 'None'); $s.Dispose(); $lock = 'free' }} catch {{ $lock = 'held' }}\n"
                      "  $out[$row[0]] = \"$end|$lock\"\n"
                      "}\n"
                      "$out | ConvertTo-Json -Compress\n")
            got = json.loads(self.run_probe(script, "attr3-r20b-a2p-"))
        self.assertEqual(got, {"absent": "threw|free", "present": "verdict|free"})

    def test_r21_a1_an_input_whose_read_throws_is_released(self) -> None:
        """r20 adversary pass 3 A1 verbatim: the scanner dot-sourced in a try/catch with -ModulePath M.psm1 and -TemplateFile T.ps1, byte
        0 of T.ps1 locked by a read-only handle that shares reads. Register-ScannedInput opened T.ps1 (read sharing only), CopyTo threw
        on the locked byte before the handle was registered, and the scan's finally (Close-ScannedInputs) closes only registered handles:
        after the caller released its lock, T.ps1 stayed locked against writers. Every handle Register-ScannedInput opens is now released
        on every path that does not register it. Siblings (each caller of Get-ScannedInputText, and the module read): a locked generator,
        a locked splice source, a locked module. Control: the same scan with nothing locked. r21 adversary pass A2: a splice source the
        read cannot complete is a splice finding (a verdict), as ParseFile's read error was on the base (test_r21b_a2)."""
        with tempfile.TemporaryDirectory(prefix="attr3-r21-a1-") as tmp:
            td = _long_path(Path(tmp))
            module = td / "M.psm1"
            module.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            locked_module = td / "L.psm1"
            locked_module.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for name in ("T.ps1", "G.ps1", "S.ps1", "C.ps1"):
                (td / name).write_text("Get-Date\n", encoding="utf-8")
            rows = [
                ("verbatim", f"@{{ ModulePath = '{module}'; TemplateFile = '{td / 'T.ps1'}' }}", td / "T.ps1"),
                ("generator", f"@{{ ModulePath = '{module}'; GeneratorPath = '{td / 'G.ps1'}' }}", td / "G.ps1"),
                ("splice", f"@{{ ModulePath = '{module}'; SpliceSource = '{td / 'S.ps1'}' }}", td / "S.ps1"),
                ("module", f"@{{ ModulePath = '{locked_module}'; TemplateFile = '{td / 'C.ps1'}' }}", locked_module),
                ("control", f"@{{ ModulePath = '{module}'; TemplateFile = '{td / 'C.ps1'}' }}", None),
            ]
            script = "$out = [ordered]@{}\n"
            for label, splat, target in rows:
                probe_target = target if target is not None else td / "C.ps1"
                script += (f"$splat = {splat}\n"
                           "$lock = $null\n"
                           + (f"$lock = [IO.FileStream]::new('{target}', 'Open', 'Read', 'Read'); $lock.Lock(0, 1)\n" if target is not None else "")
                           + f"try {{ $null = . '{SCANNER}' @splat; $end = 'verdict' }} catch {{ $end = 'threw' }}\n"
                           "if ($null -ne $lock) { $lock.Unlock(0, 1); $lock.Dispose() }\n"
                           f"try {{ $s = [IO.File]::Open('{probe_target}', 'Open', 'ReadWrite', 'None'); $s.Dispose(); $held = 'free' }} catch {{ $held = 'held' }}\n"
                           f"$out['{label}'] = \"$end|$held\"\n")
            script += "$out | ConvertTo-Json -Compress\n"
            got = json.loads(self.run_probe(script, "attr3-r21-a1p-"))
        self.assertEqual(got, {"verbatim": "threw|free", "generator": "threw|free", "splice": "verdict|free",
                               "module": "threw|free", "control": "verdict|free"})

    def test_r21b_a1_priming_reads_a_reassigned_variable_once(self) -> None:
        """r21 adversary pass A1 verbatim shape (TB-01 scaling, counts at n, 2n, 4n): n copies of `$shared = 'Get-Date'`, then for each i
        `$v<i> = $shared -join ''` and `& $v<i>`. Invoke-ReducePriming read every assignment to $shared (Get-AssignmentsTo copies the
        index list) for each of the n variables it primed, and the rejected name was never memoized: n squared assignment records,
        uncounted. assignmentReadWork now counts each record read from the index. Siblings (each reducer entry point the adversary
        named): the same variables as a Get-Item -LiteralPath operand (Test-EngineDriveOperand), and a two-hop chain (`$w<i> = $v<i>`,
        `& $w<i>`) whose priming walks through $v<i> to $shared."""
        def shape(use):
            def build(run_dir, size):
                (run_dir / "Extractor.psm1").write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
                body = "$shared = 'Get-Date'\n" * size + "".join(f"$v{i:05d} = $shared -join ''\n" + use(f"$v{i:05d}") for i in range(size))
                (run_dir / "src.ps1").write_text(body + self.CALL, encoding="utf-8")
                return [run_dir / "Extractor.psm1"], [run_dir / "src.ps1"]
            return build

        self.assert_linear({
            "r21b-a1-command": (shape(lambda v: f"& {v}\n"), ("assignmentReadWork",)),
            "r21b-a1-drive-operand": (shape(lambda v: f"$null = Get-Item -LiteralPath {v}\n"), ("assignmentReadWork",)),
            "r21b-a1-two-hop": (shape(lambda v: f"$w{v[2:]} = {v}\n& $w{v[2:]}\n"), ("assignmentReadWork",)),
        })

    def test_r21b_a2_a_splice_source_that_cannot_be_read_is_a_splice_finding(self) -> None:
        """r21 adversary pass A2 verbatim: -ModulePath M.psm1 and -SpliceSource S.ps1 (`Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'`),
        byte 0 of S.ps1 locked by a read-only handle that shares reads. On the base, ParseFile reported the unreadable file as a parse
        error, a splice finding ('splice source does not parse'); since the read moved to the held bytes (Get-ScannedInputText), CopyTo
        threw past it and the scan ended with no verdict. A read error is a splice finding again (and the handle is released). Control:
        the same source unlocked."""
        with tempfile.TemporaryDirectory(prefix="attr3-r21b-a2-") as tmp:
            td = _long_path(Path(tmp))
            module = td / "M.psm1"
            module.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for name in ("S.ps1", "C.ps1"):
                (td / name).write_text("$null = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            script = "$out = [ordered]@{}\n"
            for label, source, locked in (("verbatim", td / "S.ps1", True), ("control", td / "C.ps1", False)):
                script += (f"$splat = @{{ ModulePath = '{module}'; SpliceSource = '{source}' }}\n"
                           "$lock = $null\n"
                           + (f"$lock = [IO.FileStream]::new('{source}', 'Open', 'Read', 'Read'); $lock.Lock(0, 1)\n" if locked else "")
                           + f"try {{ $text = . '{SCANNER}' @splat; $v = ($text -join \"`n\") | ConvertFrom-Json\n"
                           "  $end = 'verdict:' + @($v.splicedViolations | Where-Object { $_.reason -like '*splice source does not parse*' }).Count }\n"
                           "catch { $end = 'threw' }\n"
                           "if ($null -ne $lock) { $lock.Unlock(0, 1); $lock.Dispose() }\n"
                           f"try {{ $s = [IO.File]::Open('{source}', 'Open', 'ReadWrite', 'None'); $s.Dispose(); $held = 'free' }} catch {{ $held = 'held' }}\n"
                           f"$out['{label}'] = \"$end|$held\"\n")
            script += "$out | ConvertTo-Json -Compress\n"
            got = json.loads(self.run_probe(script, "attr3-r21b-a2p-"))
        self.assertEqual(got, {"verbatim": "verdict:1|free", "control": "verdict:0|free"})

    def test_r21c_a1_a_splice_source_that_cannot_be_opened_is_a_splice_finding(self) -> None:
        """r21 adversary pass 2 A1 verbatim: -ModulePath M.psm1 and -SpliceSource S.ps1, S.ps1 held by another handle with FileShare.None.
        The open failed inside Get-PhysicalPath (no identity), Register-ScannedInput threw an untyped error, and the splice read's catch
        rethrew it: no verdict, where ParseFile's read error on the base was a splice finding. An open that fails on an existing file is
        now an I/O error (its cause kept), so the splice source is a finding. Sibling: a handle that shares reads only (a writer's view),
        which the scan's own read-sharing open also cannot share. Control: the same source unheld."""
        with tempfile.TemporaryDirectory(prefix="attr3-r21c-a1-") as tmp:
            td = _long_path(Path(tmp))
            module = td / "M.psm1"
            module.write_text(standard_extractor_module(["Probe"]), encoding="utf-8")
            for name in ("S.ps1", "W.ps1", "C.ps1"):
                (td / name).write_text("$null = Get-AttrCudaEmbeddedFunctionSource -Name 'Probe'\n", encoding="utf-8")
            rows = (("verbatim", td / "S.ps1", "'Read', 'None'"), ("writer", td / "W.ps1", "'ReadWrite', 'ReadWrite'"), ("control", td / "C.ps1", None))
            script = "$out = [ordered]@{}\n"
            for label, source, mode in rows:
                script += (f"$splat = @{{ ModulePath = '{module}'; SpliceSource = '{source}' }}\n"
                           "$lock = $null\n"
                           + (f"$lock = [IO.FileStream]::new('{source}', 'Open', {mode})\n" if mode else "")
                           + f"try {{ $text = . '{SCANNER}' @splat; $v = ($text -join \"`n\") | ConvertFrom-Json\n"
                           "  $end = 'verdict:' + @($v.splicedViolations | Where-Object { $_.reason -like '*splice source does not parse*' }).Count }\n"
                           "catch { $end = 'threw' }\n"
                           "if ($null -ne $lock) { $lock.Dispose() }\n"
                           f"$out['{label}'] = $end\n")
            script += "$out | ConvertTo-Json -Compress\n"
            got = json.loads(self.run_probe(script, "attr3-r21c-a1p-"))
        self.assertEqual(got, {"verbatim": "verdict:1", "writer": "verdict:1", "control": "verdict:0"})


class SpliceInventoryCallShapeTests(unittest.TestCase):
    """The census of splice sources, and the bound on the subprocesses, in a throwaway tree (never the real one)."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="attr3-splice-inventory-")
        self.addCleanup(self._tmp.cleanup)
        self.tools = _long_path(Path(self._tmp.name)) / "tools"
        self.tools.mkdir()

    def census(self, files: dict[str, str], excluded=()) -> set[str]:
        for name, text in files.items():
            (self.tools / name).write_text(text, encoding="utf-8")
        return {p.name for p in files_that_call_the_extractor(self.tools, {self.tools / e for e in excluded})}

    def test_every_spelling_and_argument_shape_of_the_call_is_found(self) -> None:
        found = self.census({
            "exact.ps1": "$e = Get-AttrCudaEmbeddedFunctionSource -Name @('A')\n",
            "lower.ps1": "$e = get-attrcudaembeddedfunctionsource -Name @('A')\n",
            "upper.psm1": "$e = GET-ATTRCUDAEMBEDDEDFUNCTIONSOURCE -Name @('A')\n",
            "positional.ps1": "$e = Get-AttrCudaEmbeddedFunctionSource @('A')\n",
            "splat.ps1": "$e = Get-AttrCudaEmbeddedFunctionSource @splat\n",
            "bare.ps1": "$e = Get-AttrCudaEmbeddedFunctionSource\n",
            "qualified.ps1": "$e = AttrCudaArtifacts\\Get-AttrCudaEmbeddedFunctionSource @('A')\n",
            "qualified-lower.psm1": "$e = attrcudaartifacts\\get-attrcudaembeddedfunctionsource $names\n",
            "parenthesised.ps1": "$j = $a + (Get-AttrCudaEmbeddedFunctionSource -ModulePath $m -Name @('A'))\n",
        })
        self.assertEqual(found, {
            "exact.ps1", "lower.ps1", "upper.psm1", "positional.ps1", "splat.ps1", "bare.ps1",
            "qualified.ps1", "qualified-lower.psm1", "parenthesised.ps1",
        })

    def test_a_file_that_only_mentions_the_name_or_is_not_powershell_is_not_a_splice_source(self) -> None:
        found = self.census({
            "comment.ps1": "# splices come from Get-AttrCudaEmbeddedFunctionSource\nGet-Date\n",
            "other-command.ps1": "Get-AttrCudaEmbeddedFunctionSourceCount\nInvoke-Get-AttrCudaEmbeddedFunctionSource\n",
            "notes.md": "Get-AttrCudaEmbeddedFunctionSource @splat\n",
            "defines.ps1": "function Get-AttrCudaEmbeddedFunctionSource { }\n",
        }, excluded=("defines.ps1",))
        self.assertEqual(found, set())

    def test_every_subprocess_run_in_this_file_carries_a_timeout(self) -> None:
        tree = ast.parse(Path(__file__).read_text(encoding="utf-8"))
        calls = [n for n in ast.walk(tree) if isinstance(n, ast.Call) and isinstance(n.func, ast.Attribute)
                 and n.func.attr == "run" and isinstance(n.func.value, ast.Name) and n.func.value.id == "subprocess"]
        self.assertGreaterEqual(len(calls), 1)
        for call in calls:
            self.assertIn("timeout", [k.arg for k in call.keywords], f"subprocess.run at line {call.lineno} has no timeout=")

    def test_a_process_that_outlives_its_bound_fails_the_test_instead_of_hanging(self) -> None:
        with self.assertRaises(AssertionError) as caught:
            run_bounded([sys.executable, "-I", "-c", "import time; time.sleep(60)"], 1)
        self.assertIn("did not finish within 1s", str(caught.exception))


if __name__ == "__main__":
    unittest.main()
