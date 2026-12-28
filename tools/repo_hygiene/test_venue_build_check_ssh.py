"""VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1: the staged build is hashed ON the venue over one bounded ssh call, and the hub compares.

Over the agent share the hash of a staged build pulls every byte at about 195 ms a round trip to Bachelor and often did not end in 300 s, so no lease batch could start. The ssh
route (venues.json stagedBuildCheck, VenueChain.psm1 Resolve-VenueBuildCheckRoute / Invoke-VenueBuildCheckSsh, venue-staged-build-remote.ps1) returns the manifest bytes and the
digests in one answer. A check that cannot be made is a refusal, never a pass, and a failed ssh check never falls back to the share.

NO TEST HERE CONTACTS A VENUE. "ssh" is a local Python program (SSH_STUB) that hands the one stdin line to a local `pwsh -NoProfile -Command -`, so the REAL remote script runs, against
a temp agent root and with this PC's own name as the expected host. The stub logs each request it gets and can change, replace or withhold the answer.

Rows A1-A20 are the card's. The share under test holds a build that differs from the one in the agent root wherever a row must show which of the two was read.
"""
from __future__ import annotations

import base64
import hashlib
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta, timezone
from pathlib import Path

from tools.repo_hygiene import test_venue_lease_batch as vlb

ROOT = Path(__file__).resolve().parents[2]
DV = ROOT / "tools" / "profiling" / "dual-venue"
MODULE = DV / "VenueChain.psm1"
REMOTE = DV / "venue-staged-build-remote.ps1"
PWSH = vlb.PWSH
HOST = os.environ.get("COMPUTERNAME", "")
IDLE_NAME = "NoSuchProcess-venue-build-check*"
LABELS = ("packageZip", "exe", "dll")

# The "ssh" of these tests: argv = <modes, one per call, the last one repeats> <request log> <pwsh>.
SSH_STUB = r"""
import base64, json, os, re, subprocess, sys, time
modes, log, pwsh = sys.argv[1].split(","), sys.argv[2], sys.argv[3]
calls = len(open(log, encoding="utf-8").read().splitlines()) if os.path.exists(log) else 0
mode = modes[min(calls, len(modes) - 1)]
def note(req):
    with open(log, "a", encoding="utf-8") as f:
        f.write(json.dumps(req) + "\n")
if mode == "deaf":   # never reads its stdin
    note({"mode": mode})
    time.sleep(600)
line = sys.stdin.readline()
req = json.loads(base64.b64decode(re.search(r"-Request '([^']+)'", line).group(1)))
note(req)
if mode == "hang":
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(600)"])
    with open(log + ".pids", "w", encoding="utf-8") as f:
        f.write(f"{os.getpid()} {child.pid}")
    time.sleep(600)
if mode == "orphan":   # ends at once with exit 0, while its child holds the output open
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(600)"])
    with open(log + ".pids", "w", encoding="utf-8") as f:
        f.write(str(child.pid))
    sys.exit(0)
if mode == "exit255":
    sys.stderr.write("ssh: connect to host bachelor port 22: Connection timed out\n")
    sys.exit(255)
if mode == "noline":
    print("Welcome to the venue")
    sys.exit(0)
TAG = "VENUE_STAGED_BUILD_REMOTE "
if mode == "garbage":
    print(TAG + "{not json")
    sys.exit(0)
if mode == "literal":   # the test's own text, character for character, with this request's nonce put in
    print(TAG + open(log + ".reply", encoding="utf-8").read().replace("@NONCE@", req["nonce"]))
    sys.exit(0)
if mode == "requestlist":
    line = re.sub(r"-Request '[^']+'", "-Request '" + base64.b64encode(json.dumps([req]).encode()).decode() + "'", line)
    mode = "pass"
r = subprocess.run([pwsh, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "-"], input=line, capture_output=True, text=True, timeout=300)
if mode == "pass":
    sys.stdout.write(r.stdout); sys.stderr.write(r.stderr)
    sys.exit(r.returncode)
a = json.loads(next(l for l in r.stdout.splitlines() if l.startswith(TAG))[len(TAG):])
if mode == "nonce": a["nonce"] = "0" * 32
elif mode == "host": a["host"] = "SOME-OTHER-PC"
elif mode == "extra": a["files"].append({"label": "pdb", "name": "x.pdb", "state": "OK", "length": 1, "sha256": "0" * 64})
elif mode == "dup": a["files"].append(dict(a["files"][1]))
elif mode == "absent": a["files"].pop()
elif mode == "wrongname": a["files"][1]["name"] = "MLVApp-other.exe"
elif mode == "nodigest": a["files"][1]["sha256"] = ""
elif mode == "badmanifest": a["manifest"]["bytesBase64"] = base64.b64encode(b"{}").decode()
elif mode == "nobusy": a["busyChecks"] = []
elif mode == "schema": a["schema"] = "something/else"
elif mode == "state": a["state"] = "FINE"
elif mode == "rootarray": a = [a]
elif mode == "schemalist": a["schema"] = [a["schema"]]
elif mode == "busylist": a["state"], a["reason"], a["busyChecks"] = ["BUSY"], None, []
elif mode == "hostlist": a["host"] = [a["host"]]
elif mode == "manifestlist": a["manifest"]["sha256"] = [a["manifest"]["sha256"]]
elif mode == "digestlist": a["files"][1]["sha256"] = [a["files"][1]["sha256"]]
elif mode == "fewchecks": a["busyChecks"] = [a["busyChecks"][0], a["busyChecks"][-1]]
elif mode == "nullfile": a["files"].append(None)
elif mode == "neglength": a["files"][1]["length"] = -1
elif mode == "manifestname": a["manifest"]["name"] = "playback-attr-3-cuda-000000000000-build.json"
elif mode == "nolast": a["manifestLast"] = None
elif mode in ("onecheck", "joinedcheck"):   # one record whose state is the text of all of them: an object, or a list of one
    one = {"at": a["busyChecks"][0]["at"], "state": " ".join(f'{c["at"]}={c["state"]}' for c in a["busyChecks"]).split("=", 1)[1]}
    a["busyChecks"] = one if mode == "onecheck" else [one]
elif mode == "missingcheck": del a["busyChecks"][2]
elif mode == "extracheck": a["busyChecks"].append(dict(a["busyChecks"][-1]))
elif mode == "repeatcheck": a["busyChecks"][2] = dict(a["busyChecks"][1])
elif mode == "swappedcheck": a["busyChecks"][1:3] = a["busyChecks"][2:0:-1]
elif mode == "busycheck": a["busyChecks"][3]["state"] = "busy"
elif mode == "manifeststate": a["manifest"]["state"] = "READY"
elif mode == "laststate": a["manifestLast"]["state"] = "READY"
elif mode == "filestate": a["files"][1]["state"] = "READY"
elif mode.startswith("gone"):   # says the manifest is missing, in the whole shape of such an answer, plus at most ONE thing that contradicts it
    was = dict(a)
    a["manifest"] = {"state": "MISSING", "name": was["manifest"]["name"]}
    a["busyChecks"], a["manifestLast"], a["files"] = [was["busyChecks"][0], was["busyChecks"][-1]], None, []
    if mode == "gonefiles": a["files"] = was["files"]
    elif mode == "gonelast": a["manifestLast"] = was["manifestLast"]
    elif mode == "gonelastmissing": a["manifestLast"] = {"state": "MISSING"}
    elif mode == "gonedigest": a["manifest"]["sha256"] = was["manifest"]["sha256"]
    elif mode != "gone": sys.exit("unknown mode " + mode)
elif mode == "lastgonedigest": a["manifestLast"]["state"] = "MISSING"
elif mode == "filegonedigest": a["files"][1]["state"] = "MISSING"
elif mode == "manifestlength": a["manifest"]["length"] += 1
elif mode in ("okreason", "okerror", "okerrorfile"): a[{"okreason": "reason", "okerror": "error", "okerrorfile": "errorFile"}[mode]] = "exe"
elif mode != "twolines": sys.exit("unknown mode " + mode)
print(TAG + json.dumps(a))
if mode == "twolines": print(TAG + json.dumps(a))
"""

# Module-level caller: the case file names the seam, the call's arguments and the module limits it lowers.
CALLER = r"""
param([string]$Module, [string]$CasePath)
$ErrorActionPreference = 'Stop'
Import-Module $Module -Force -DisableNameChecking
$c = [IO.File]::ReadAllText($CasePath) | ConvertFrom-Json
foreach ($p in $c.limits.PSObject.Properties) { & (Get-Module VenueChain) { param($n, $v) Set-Variable -Scope Script -Name $n -Value $v } $p.Name $(if ($p.Value -is [string]) { $p.Value } else { [double]$p.Value }) }
$a = @{ AgentShare = $c.share; SourceCommit = $c.commit; TimeoutSec = [double]$c.timeoutSec; VerifyArtifacts = $true }
if ($c.artifactTimeoutSec) { $a.ArtifactTimeoutSec = [int]$c.artifactTimeoutSec }
if ($c.artifactProbe) { $a.ArtifactProbeScript = [scriptblock]::Create($c.artifactProbe) }
if ($c.seam) { $a.BuildCheck = Resolve-VenueBuildCheckRoute -Venue bachelor -SeamPath $c.seam; $a.AllowLeaseId = [string]$c.allowLeaseId }
foreach ($p in $c.more.PSObject.Properties) { $a[$p.Name] = $p.Value }
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Get-VenueStagedBuildManifest @a
$o = [ordered]@{ sec = $sw.Elapsed.TotalSeconds }
# how many of the stub's processes were left running (they are ended here: they hold this process's own output open)
if ($c.pidsFile) { $o.alive = @(foreach ($id in ([IO.File]::ReadAllText($c.pidsFile) -split ' ')) { try { [Diagnostics.Process]::GetProcessById([int]$id).Kill(); $id } catch { } }).Count }
foreach ($k in 'state', 'kind', 'sha256', 'error', 'contentProblem', 'artifactProblem', 'wallMs', 'remote') { $o[$k] = $r.$k }
'CASE_RESULT=' + ($o | ConvertTo-Json -Compress -Depth 6)
Complete-VenueProcess -ExitCode 0
"""

# Many calls of Invoke-VenueBuildCheckSsh on a clock the case drives: from its Nth read on, JumpClock says `to` and not `at` (the caller was held up there). Its Elapsed hides Stopwatch's
# own, so the module needs no seam for it, and no point of a sweep waits.
CLOCK_CALLER = r"""
param([string]$Module, [string]$CasePath)
$ErrorActionPreference = 'Stop'
Import-Module $Module -Force -DisableNameChecking
Add-Type -TypeDefinition 'public class JumpClock : System.Diagnostics.Stopwatch { public double At, To; public int Read, Reads; public new System.TimeSpan Elapsed { get { Reads++; return System.TimeSpan.FromSeconds(Reads >= Read ? To : At); } } }'
$c = [IO.File]::ReadAllText($CasePath) | ConvertFrom-Json
$check = Resolve-VenueBuildCheckRoute -Venue bachelor -SeamPath $c.seam
if ($c.remoteScript) { & (Get-Module VenueChain) { param($v) $script:VenueBuildCheckRemoteScript = $v } $c.remoteScript }
$rows = foreach ($q in $c.points) {
    $clock = [JumpClock]::new(); $clock.At = $q.at; $clock.To = $q.to; $clock.Read = $q.read
    $r = & (Get-Module VenueChain) { param($a) Invoke-VenueBuildCheckSsh @a } @{ Check = $check; SourceCommit = $c.commit; ManifestName = $c.manifestName; Clock = $clock; EndSec = [double]$q.end }
    [ordered]@{ kind = $r.kind; endSec = $r.endSec; detail = $r.detail }
}
'CASE_RESULT=' + (ConvertTo-Json -InputObject @($rows) -Compress)
Complete-VenueProcess -ExitCode 0
"""

# Get-VenueStagedBuildManifest with the ssh call and its clock stood in for: the answer is in on time (or `answered` s past the call's end), and the clock reads `later` s past that end
# once the last comparison is made. No point waits.
LATE_CALLER = r"""
param([string]$Module, [string]$CasePath)
$ErrorActionPreference = 'Stop'
Import-Module $Module -Force -DisableNameChecking
$c = [IO.File]::ReadAllText($CasePath) | ConvertFrom-Json
$check = Resolve-VenueBuildCheckRoute -Venue bachelor -SeamPath $c.seam
& (Get-Module VenueChain) {
    function script:Get-VenueBuildCheckSec { param($Clock) $script:tSec }
    # 'nohash': a facts read that answers with no digest, the one way to the last return of the public check
    $script:tRead = ${function:Invoke-VenueBoundedRead}
    function script:Invoke-VenueBoundedRead { param($ScriptText, $Argument, $TimeoutSec, $Clock, $EndSec, [switch]$EndIsBoundEnd)
        if ($script:tCase.how -ceq 'nohash') { $script:tSec = $script:tEnd + $script:tCase.later; return [pscustomobject]@{ answered = $true; value = @(); error = '' } }
        & $script:tRead @PSBoundParameters }
    function script:Invoke-VenueBuildCheckSsh { param($Check, $SourceCommit, $ManifestName, $AllowLeaseId, $Clock, $EndSec)
        if ($script:tCase.how -cin 'busy', 'none') {
            # the call judged this on time; the thread is then held until `later` s past the call's end, before the public check returns it
            $script:tSec = $script:tEnd + $script:tCase.later
            $state, $kind = $(if ($script:tCase.how -ceq 'busy') { 'VENUE_BUSY', 'busy' } else { 'BUILD_CHECK_NO_ANSWER', 'exit' })
            return [pscustomobject]@{ state = $state; kind = $kind; detail = "kind=$kind"; answer = $null; bytes = $null; wallMs = 1L; endSec = $script:tEnd } }
        $script:tSec = $script:tEnd + $script:tCase.answered
        $b = $null; if ($script:tCase.bytes) { $b = [Convert]::FromBase64String($script:tCase.bytes) }   # no bytes: the manifest is missing
        [pscustomobject]@{ state = 'OK'; kind = 'ok'; detail = ''; answer = $script:tCase.answer; bytes = $b; wallMs = 1L; endSec = $script:tEnd } }
    # the last step of the comparison moves the clock, so a look at it taken before that step still reads on time
    $script:tProblem = ${function:Get-VenueArtifactProblem}
    function script:Get-VenueArtifactProblem { param($Missing, $Differs, $CacheDir) $script:tSec = $script:tEnd + $script:tCase.later; & $script:tProblem -Missing $Missing -Differs $Differs -CacheDir $CacheDir }
}
$rows = foreach ($q in $c.points) {
    & (Get-Module VenueChain) { param($q) $script:tCase = $q; $script:tEnd = [double]$q.end } $q
    $r = Get-VenueStagedBuildManifest -AgentShare $c.share -SourceCommit $c.commit -TimeoutSec 120 -VerifyArtifacts -BuildCheck $check
    [ordered]@{ state = $r.state; kind = $r.kind; sha256 = $r.sha256; contentProblem = $r.contentProblem; artifactProblem = $r.artifactProblem }
}
'CASE_RESULT=' + (ConvertTo-Json -InputObject @($rows) -Compress)
Complete-VenueProcess -ExitCode 0
"""

# Get-VenueStagedBuildManifest once per reply text, each handed over by the stub (mode "literal") as it is.
REPLY_CALLER = r"""
param([string]$Module, [string]$CasePath)
$ErrorActionPreference = 'Stop'
Import-Module $Module -Force -DisableNameChecking
$c = [IO.File]::ReadAllText($CasePath) | ConvertFrom-Json
$check = Resolve-VenueBuildCheckRoute -Venue bachelor -SeamPath $c.seam
$rows = foreach ($text in $c.replies) {
    [IO.File]::WriteAllText($c.replyFile, $text)
    $r = Get-VenueStagedBuildManifest -AgentShare $c.share -SourceCommit $c.commit -TimeoutSec 60 -VerifyArtifacts -BuildCheck $check
    [ordered]@{ state = $r.state; kind = $r.kind; sha256 = $r.sha256; error = $r.error; contentProblem = $r.contentProblem; artifactProblem = $r.artifactProblem }
}
'CASE_RESULT=' + (ConvertTo-Json -InputObject @($rows) -Compress)
Complete-VenueProcess -ExitCode 0
"""

# Two healthy replies and a build manifest as TEXT, not objects that are serialized: only text can name a member twice.
ABSENT_REPLY = (r'{"schema":"mlv-app/venue-staged-build-remote/v1","nonce":"@NONCE@","host":"@HOST@","state":"OK","reason":"","error":"","errorFile":"",'
                r'"manifest":{"state":"MISSING","name":"@MANIFEST@"},"manifestLast":null,"files":[],"busyChecks":[{"at":"before","state":"idle"},{"at":"end","state":"idle"}],"elapsedMs":5}')
WHOLE_REPLY = (r'{"schema":"mlv-app/venue-staged-build-remote/v1","nonce":"@NONCE@","host":"@HOST@","state":"OK","reason":"","error":"","errorFile":"",'
               r'"manifest":{"state":"OK","name":"@MANIFEST@","length":@LENGTH@,"mtimeUtc":"2026-12-26T00:00:00.0000000Z","sha256":"@SHA@","bytesBase64":"@BYTES@"},"manifestLast":{"state":"OK","sha256":"@SHA@"},'
               r'"files":[{"label":"packageZip","name":"@packageZip@","state":"OK","length":1,"mtimeUtc":"2026-12-26T00:00:00.0000000Z","sha256":"@packageZip-sha@"},'
               r'{"label":"exe","name":"@exe@","state":"OK","length":1,"mtimeUtc":"2026-12-26T00:00:00.0000000Z","sha256":"@exe-sha@"},'
               r'{"label":"dll","name":"@dll@","state":"OK","length":1,"mtimeUtc":"2026-12-26T00:00:00.0000000Z","sha256":"@dll-sha@"}],'
               r'"busyChecks":[{"at":"before","state":"idle"},{"at":"manifest","state":"idle"},{"at":"packageZip","state":"idle"},{"at":"exe","state":"idle"},{"at":"dll","state":"idle"},{"at":"end","state":"idle"}],'
               r'"elapsedMs":5}')
MANIFEST_TEXT = (r'{"sourceCommit":"@COMMIT@","dllPairManifestSha256":"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff","pendingSymbolPresence":false,'
                 r'"packageZip":{"sha256":"@packageZip-sha@"},"exe":{"sha256":"@exe-sha@"},"dll":{"sha256":"@dll-sha@"}}')

# The remote script's own busy test (taken out of the file -Module names, not copied here) once per lease record text, with nothing else on the "venue". Each row is idle, or what its end says.
LEASE_CALLER = r"""
param([string]$Module, [string]$CasePath)
$ErrorActionPreference = 'Stop'
$c = [IO.File]::ReadAllText($CasePath) | ConvertFrom-Json
$parts = @{}
foreach ($n in [Management.Automation.Language.Parser]::ParseFile($Module, [ref]$null, [ref]$null).EndBlock.Statements) {
    if ($n -is [Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -cin '$testBusy', '$oneLine') { $parts[$n.Left.Extent.Text] = $n.Right.Expression.ScriptBlock.GetScriptBlock() }
}
$testBusy = $parts['$testBusy']; $oneLine = $parts['$oneLine']
$agentRoot = $c.root; $allowLeaseId = ''; $busyProcessNames = @($c.idleName)
$stage = [Text.StringBuilder]::new(); $busyChecks = [Collections.Generic.List[object]]::new()
$stop = { param($State, $Reason, $ErrorFile) $script:said = "$State $Reason"; throw 'VENUE_REMOTE_STOP' }
$rows = foreach ($text in $c.records) {
    [IO.File]::WriteAllText("$agentRoot\slot-holders\lease-x.lease.json", $text)
    $said = 'idle'
    try { & $testBusy 'before' } catch { if ($_.Exception.Message -cne 'VENUE_REMOTE_STOP') { throw } }
    $said
}
'CASE_RESULT=' + (ConvertTo-Json -InputObject @($rows) -Compress)
"""

# Get-VenueClaimForCheck over a claim whose first N reads say nothing, with its waits counted and not slept.
CLAIM_CALLER = r"""
param([string]$Module)
$ErrorActionPreference = 'Stop'
Import-Module $Module -Force -DisableNameChecking
& (Get-Module VenueChain) {
    function script:Get-VenueClaimStatus { param($Venue, $ClaimDir)
        $script:tReads++
        [pscustomobject]@{ claim = $(if ($script:tReads -gt $script:tUnread) { [pscustomobject]@{ state = 'STALE'; reason = 'dead-pid'; claim = 'x' } } elseif ($script:tHow -ceq 'held') { [pscustomobject]@{ state = 'BUSY'; reason = $null; claim = $null } }
                else { [pscustomobject]@{ state = 'LIVE'; reason = 'being-written'; claim = $null } }) }
    }
    function script:Start-Sleep { param([int]$Milliseconds) $script:tSlept += $Milliseconds }
}
foreach ($how in 'held', 'half written') { foreach ($n in 0..13) {
    & (Get-Module VenueChain) { param($H, $N) $script:tHow = $H; $script:tUnread = $N; $script:tReads = 0; $script:tSlept = 0 } $how $n
    $r = Get-VenueClaimForCheck -Venue bachelor -ClaimDir 'C:\none'
    "ROW $how|$n|$($r.unread)|$($r.state)|" + (& (Get-Module VenueChain) { "$($script:tReads)|$($script:tSlept)" })
} }
"""

# um-run stand-in: when the open is submitted, the agent's lease record(s) appear in the agent root, as they do on the venue, held by a live process.
UMRUN_LEASES = r"""
param([string]$ScriptPath, [string]$JobId, [string]$AgentShare, [int]$TimeoutSec, [int]$MaxQueueWaitSec, [int]$MaxClaimedWaitSec, [int]$MaxAdmissionWaitSec, [string]$NotAfterUtc)
if ($JobId -like 'lease-batch-open-*') {
    $ms = [DateTimeOffset]::new([Diagnostics.Process]::GetProcessById([int]$env:VBC_LEASE_PID).StartTime.ToUniversalTime()).ToUnixTimeMilliseconds()
    foreach ($id in ([string]$env:VBC_LEASES -split ',')) {
        [IO.File]::WriteAllText("$env:VBC_AGENT_ROOT\slot-holders\$id.lease.json", (@{ id = $id; jobId = "job-$id"; pid = [int]$env:VBC_LEASE_PID; startEpochMs = $ms } | ConvertTo-Json -Compress))
    }
}
& (Join-Path $PSScriptRoot 'fake-umrun.ps1') @PSBoundParameters
"""


def write_seam(folder: Path, agent_root: Path, modes: str = "pass", **override: object) -> Path:
    stub = folder / "ssh-stub.py"
    stub.write_text(SSH_STUB, encoding="utf-8")
    doc: dict = {"route": "ssh", "sshExe": sys.executable, "sshArgs": [str(stub), modes, str(folder / "ssh-calls.jsonl"), str(PWSH)], "agentRoot": str(agent_root), "expectedHost": HOST,
                 "busyProcessNames": [IDLE_NAME], "busyRetrySec": 1}
    doc.update(override)
    p = folder / "build-check-seam.json"
    p.write_text(json.dumps({k: v for k, v in doc.items() if v is not None}), encoding="utf-8")
    return p


def ssh_calls(folder: Path) -> list[dict]:
    log = folder / "ssh-calls.jsonl"
    return [json.loads(l) for l in log.read_text(encoding="utf-8").splitlines()] if log.exists() else []


def lease_record(agent_root: Path, lease_id: str, pid: int, start_ms: int) -> Path:
    p = agent_root / "slot-holders" / f"{lease_id}.lease.json"
    p.write_text(json.dumps({"id": lease_id, "jobId": f"job-{lease_id}", "pid": pid, "startEpochMs": start_ms}), encoding="utf-8")
    return p


def process_start_ms(pid: int) -> int:
    r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                        f"[DateTimeOffset]::new([Diagnostics.Process]::GetProcessById({pid}).StartTime.ToUniversalTime()).ToUnixTimeMilliseconds()"], capture_output=True, text=True, timeout=60)
    return int(r.stdout.strip())


def hollow_file(path: Path, size: int) -> None:
    """A file of `size` zero bytes that takes under 1 MB of disk, or an AssertionError with the file removed.

    Not by truncate(): on Windows that writes the zeros, and written zeros take disk in a sparse file too (32 GB filled a hosted runner's disk). Only the end of the file is moved here.
    """
    import ctypes
    import msvcrt
    from ctypes import wintypes
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.SetFilePointerEx.argtypes = [wintypes.HANDLE, ctypes.c_longlong, ctypes.c_void_p, wintypes.DWORD]
    k.SetEndOfFile.argtypes = [wintypes.HANDLE]
    k.GetCompressedFileSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
    k.GetCompressedFileSizeW.restype = wintypes.DWORD
    try:
        path.write_bytes(b"")
        r = subprocess.run(["fsutil", "sparse", "setflag", str(path)], capture_output=True, text=True, timeout=60)
        if r.returncode != 0:
            raise AssertionError(f"{path.name} could not be marked sparse: {r.stdout}{r.stderr}")
        with open(path, "r+b") as f:
            handle = msvcrt.get_osfhandle(f.fileno())
            if not k.SetFilePointerEx(handle, size, None, 0) or not k.SetEndOfFile(handle):
                raise AssertionError(f"the end of {path.name} could not be moved to {size}: {ctypes.WinError(ctypes.get_last_error())}")
            os.fsync(f.fileno())   # before the flush, written zeros are not counted as allocated yet
        high = wintypes.DWORD(0)
        ctypes.set_last_error(0)
        low = k.GetCompressedFileSizeW(str(path), ctypes.byref(high))
        if low == 0xFFFFFFFF and ctypes.get_last_error():
            raise AssertionError(f"the disk use of {path.name} could not be read: {ctypes.WinError(ctypes.get_last_error())}")
        allocated = (high.value << 32) + low
        if path.stat().st_size != size or allocated >= 1024 ** 2:
            raise AssertionError(f"{path.name} is {path.stat().st_size} bytes long and takes {allocated} bytes of disk; wanted: {size} long, under 1 MB of disk")
    except BaseException:
        path.unlink(missing_ok=True)
        raise


def generated_object(rng: random.Random, depth: int) -> str:
    """JSON text of an object: names with and without escapes and in both cases, some of them twice, at any depth down to `depth`."""
    def name() -> str:
        n = rng.choice(("a", "b", "c", "d", "state", "at"))
        n = n.upper() if rng.random() < 0.15 else n
        return "".join(f"\\u{ord(ch):04x}" if rng.random() < 0.25 else ch for ch in n)

    def value(depth: int) -> str:
        kind = rng.random()
        if depth == 0 or kind < 0.4:
            return rng.choice(("1", "null", "true", '"a"', r'"\"a\":1,\"a\":2"', "[]", "{}"))
        if kind < 0.6:
            return "[" + ",".join(value(depth - 1) for _ in range(rng.randint(1, 3))) + "]"
        return obj(depth - 1)

    def obj(depth: int) -> str:
        return "{" + ",".join(f'"{name()}":{value(depth)}' for _ in range(rng.randint(1, 3))) + "}"
    return obj(depth)


def names_one_twice(text: str) -> bool:
    """Whether any object of the text names a member twice, by Python's own reader, which hands over every pair."""
    found = []

    def pairs(items: list) -> dict:
        names = [k.lower() for k, _ in items]
        found.append(len(set(names)) != len(names))
        return dict(items)
    json.loads(text, object_pairs_hook=pairs)
    return any(found)


@vlb.requires_windows_pwsh
class VenueBuildCheckModuleTests(unittest.TestCase):
    """Get-VenueStagedBuildManifest -BuildCheck and Resolve-VenueBuildCheckRoute, one call each."""

    commit = "5" * 40

    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = Path(tempfile.mkdtemp(prefix="venue-build-check-"))
        for name, text in (("caller", CALLER), ("clock-caller", CLOCK_CALLER), ("claim-caller", CLAIM_CALLER), ("late-caller", LATE_CALLER), ("reply-caller", REPLY_CALLER), ("lease-caller", LEASE_CALLER)):
            (cls.tmp / f"{name}.ps1").write_text(text, encoding="utf-8")

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self) -> None:
        self.fresh()

    def fresh(self) -> None:
        self.case = Path(tempfile.mkdtemp(prefix="case-", dir=self.tmp))
        self.root = self.case / "agent"
        self.cache = self.root / "cache"
        for d in ("cache", "running", "slot-holders"):
            (self.root / d).mkdir(parents=True)
        self.sha = self.stage()

    def names(self) -> dict[str, str]:
        s = self.commit[:12]
        return {"packageZip": f"MLVApp-playback-attr-3-cuda-{s}-pkg.zip", "exe": f"MLVApp-playback-attr-3-cuda-{s}.exe", "dll": f"igpu_recon_cuda-playback-attr-3-cuda-{s}.dll"}

    @property
    def manifest(self) -> Path:
        return self.cache / f"playback-attr-3-cuda-{self.commit[:12]}-build.json"

    def stage(self) -> str:
        digests = {}
        for label, name in self.names().items():
            body = f"{label} of {self.commit}".encode()
            (self.cache / name).write_bytes(body)
            digests[label] = {"sha256": hashlib.sha256(body).hexdigest()}
        self.manifest.write_text(json.dumps({"sourceCommit": self.commit, "dllPairManifestSha256": "f" * 64, "pendingSymbolPresence": False, **digests}), encoding="utf-8")
        return hashlib.sha256(self.manifest.read_bytes()).hexdigest()

    def call(self, modes: str = "pass", seam: Path | None = None, share: Path | None = None, limits: dict | None = None, use_seam: bool = True, module: Path | None = None, **case: object) -> dict:
        doc = {"share": str(share or self.case / "no-share"), "commit": self.commit, "timeoutSec": 60, "limits": limits or {}, **case}
        if use_seam:
            doc["seam"] = str(seam or write_seam(self.case, self.root, modes))
        p = self.case / "case.json"
        p.write_text(json.dumps(doc), encoding="utf-8")
        return self.run_caller("caller", module or MODULE, p)

    def run_caller(self, name: str, module: Path, case: Path) -> object:
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(self.tmp / f"{name}.ps1"), "-Module", str(module), "-CasePath", str(case)],
                           capture_output=True, text=True, timeout=300)
        lines = [l for l in r.stdout.splitlines() if l.startswith("CASE_RESULT=")]
        self.assertEqual(len(lines), 1, r.stdout + r.stderr)
        return json.loads(lines[0][len("CASE_RESULT="):])

    def on_clock(self, points: list[dict], seam: Path, remote_script: str = "") -> list[dict]:
        """One Invoke-VenueBuildCheckSsh call per point { end, at, to, read }: the caller's clock says `at`, and `to` from its `read`th read on."""
        p = self.case / "clock-case.json"
        p.write_text(json.dumps({"seam": str(seam), "commit": self.commit, "manifestName": self.manifest.name, "remoteScript": remote_script, "points": points}), encoding="utf-8")
        rows = self.run_caller("clock-caller", MODULE, p)
        self.assertEqual(len(rows), len(points))
        return rows

    def assert_no_answer(self, got: dict, kind: str) -> None:
        self.assertEqual((got["state"], got["kind"]), ("BUILD_CHECK_NO_ANSWER", kind), got)
        self.assertTrue(got["error"].startswith(f"kind={kind} "), got)
        self.assertIsNone(got["sha256"], got)

    def injected_text(self, events: dict[str, str]) -> str:
        """The real remote script with, per event, ONE line put before the line that starts with the event's key."""
        text = REMOTE.read_text(encoding="utf-8")
        for before, line in events.items():
            hits = [l for l in text.splitlines() if l.strip().startswith(before)]
            self.assertEqual(len(hits), 1, before)
            text = text.replace(hits[0], line + "\n" + hits[0])
        return text

    def injected_remote(self, before: str, line: str) -> dict:
        """The real remote script with ONE line put before the line that starts with `before` (an event that happens at that point of its run)."""
        p = self.case / "remote-injected.ps1"
        p.write_text(self.injected_text({before: line}), encoding="utf-8")
        return {"VenueBuildCheckRemoteScript": str(p)}

    def test_a1_a_share_too_slow_to_hash_is_unreachable_and_the_ssh_route_is_staged_inside_its_bound(self) -> None:
        slow = "param($i) [Threading.Thread]::Sleep(60000); 'late'"
        control = self.call(use_seam=False, share=self.root, artifactProbe=slow, timeoutSec=30, artifactTimeoutSec=3)
        self.assertEqual(control["state"], "UNREACHABLE", control)
        got = self.call(share=self.root, artifactProbe=slow, timeoutSec=30, artifactTimeoutSec=3)
        self.assertEqual((got["state"], got["sha256"], got["contentProblem"] or "", got["artifactProblem"]), ("STAGED", self.sha, "", ""), got)
        self.assertLess(got["sec"], 33, got)
        self.assertEqual(len(ssh_calls(self.case)), 1)
        self.assertEqual([(f["label"], f["length"]) for f in got["remote"]["files"]], [(k, (self.cache / n).stat().st_size) for k, n in self.names().items()])

    def test_a6_a_manifest_replaced_or_retired_while_its_files_are_hashed_is_refused_as_over_the_share(self) -> None:
        m = str(self.manifest).replace("'", "''")
        for line, code in ((f"[IO.File]::AppendAllText('{m}', ' ')", "BUILD_ARTIFACT_MISMATCH"), (f"[IO.File]::Delete('{m}')", "BUILD_ARTIFACT_MISSING")):
            with self.subTest(code):
                self.stage()
                got = self.call(limits=self.injected_remote("$again = ", line))
                self.assertEqual(got["state"], "STAGED", got)
                self.assertTrue(got["artifactProblem"].startswith(f"{code} the build manifest was retired or replaced while its artifacts were hashed"), got)

    def test_a7_a8_an_answer_that_is_not_whole_or_not_to_this_request_is_no_answer(self) -> None:
        for mode, kind in {"nonce": "wrong-nonce", "host": "wrong-host", "extra": "file-entry", "dup": "file-entry", "absent": "file-entry", "wrongname": "file-entry", "nodigest": "file-entry",
                           "badmanifest": "manifest-digest", "nobusy": "busy-unknown", "twolines": "two-lines", "schema": "unparsable", "state": "unparsable",
                           "rootarray": "unparsable", "schemalist": "unparsable", "busylist": "unparsable", "hostlist": "unparsable", "manifestlist": "unparsable", "digestlist": "unparsable",
                           "requestlist": "wrong-nonce", "fewchecks": "busy-unknown", "nullfile": "file-entry", "neglength": "file-entry", "manifestname": "file-entry", "nolast": "file-entry"}.items():
            with self.subTest(mode):
                self.assert_no_answer(self.call(mode), kind)

    def test_a10_the_idle_proof_is_one_record_per_busy_test_in_order(self) -> None:
        for mode in ("onecheck", "joinedcheck", "missingcheck", "extracheck", "repeatcheck", "swappedcheck", "busycheck"):
            with self.subTest(mode):
                self.assert_no_answer(self.call(mode), "busy-unknown")
        self.manifest.unlink()   # a missing manifest has two busy tests, and each is its own record too
        for mode in ("onecheck", "joinedcheck"):
            with self.subTest(f"missing manifest, {mode}"):
                self.assert_no_answer(self.call(mode), "busy-unknown")
        self.assertEqual(self.call()["state"], "NOT_STAGED")

    def test_a7_an_answer_that_contradicts_itself_is_refused_and_each_row_turns_red_without_its_check(self) -> None:
        tree = self.case / "tree" / "profiling"
        shutil.copytree(DV.parent, tree)
        mutant = tree / "dual-venue" / MODULE.name
        text = mutant.read_text(encoding="utf-8")
        accepts = " -cnotin @('OK', 'MISSING')"
        looser = " -cnotin @('OK', 'MISSING', 'READY')"
        facts = ("if ([string]$e.state -ceq 'MISSING' -and", "if ($false -and")
        named = ("if ($a.reason -or $a.error -or $a.errorFile) {", "if ($false) {")
        rows = {"manifeststate": ("[string]$a.manifest.state" + accepts, "[string]$a.manifest.state" + looser, "file-entry"),
                "laststate": ("[string]$a.manifestLast.state" + accepts, "[string]$a.manifestLast.state" + looser, "file-entry"),
                "filestate": ("[string]$e[0].state" + accepts, "[string]$e[0].state" + looser, "file-entry"),
                "gonefiles": ("if ($files.Count) {", "if ($false) {", "file-entry"),
                "gonelast": ("if ($null -ne $a.manifestLast -and", "if ($false -and", "file-entry"),
                "gonedigest": (*facts, "file-entry"), "lastgonedigest": (*facts, "file-entry"), "filegonedigest": (*facts, "file-entry"),
                "manifestlength": ("if ($a.manifest.length -ne $bytes.Length) {", "if ($false) {", "file-entry"),
                "okreason": (*named, "unparsable"), "okerror": (*named, "unparsable"), "okerrorfile": (*named, "unparsable")}
        for mode, (old, new, kind) in rows.items():
            with self.subTest(mode):
                self.assert_no_answer(self.call(mode), kind)
                self.assertEqual(text.count(old), 1, old)
                mutant.write_text(text.replace(old, new), encoding="utf-8")
                (self.case / "ssh-calls.jsonl").unlink()
                got = self.call(mode, module=mutant)
                self.assertIn(got["state"], ("STAGED", "NOT_STAGED"), "without its check the row is not refused")
                (self.case / "ssh-calls.jsonl").unlink()
        # (the shape the "gone" rows start from is itself a whole answer, and a last read that says MISSING contradicts nothing)
        for mode in ("gone", "gonelastmissing"):
            with self.subTest(mode):
                self.assertEqual(self.call(mode)["state"], "NOT_STAGED")

    def replies(self, texts: list[str], module: Path = MODULE, manifest: str = MANIFEST_TEXT) -> list[dict]:
        """One public check per reply TEXT; the placeholders are filled in by plain text replacement."""
        fills = {"@HOST@": HOST, "@MANIFEST@": self.manifest.name, "@COMMIT@": self.commit}
        for label, name in self.names().items():
            fills |= {f"@{label}@": name, f"@{label}-sha@": hashlib.sha256((self.cache / name).read_bytes()).hexdigest()}

        def fill(text: str) -> str:
            for k, v in fills.items():
                text = text.replace(k, v)
            return text
        body = fill(manifest).encode("utf-8")
        fills |= {"@LENGTH@": str(len(body)), "@SHA@": hashlib.sha256(body).hexdigest(), "@BYTES@": base64.b64encode(body).decode()}
        p = self.case / "reply-case.json"
        p.write_text(json.dumps({"seam": str(write_seam(self.case, self.root, "literal")), "commit": self.commit, "share": str(self.case / "no-share"),
                                 "replyFile": str(self.case / "ssh-calls.jsonl.reply"), "replies": [fill(t) for t in texts]}), encoding="utf-8")
        rows = self.run_caller("reply-caller", module, p)
        self.assertEqual(len(rows), len(texts))
        return rows

    def mutant_tree(self, name: str, old: str, new: str) -> Path:
        """A copy of the tools with ONE text of ONE file replaced; returns its module."""
        tree = self.case / "tree" / "profiling"
        shutil.copytree(DV.parent, tree)
        p = tree / "dual-venue" / name
        text = p.read_text(encoding="utf-8")
        self.assertEqual(text.count(old), 1, old)
        p.write_text(text.replace(old, new), encoding="utf-8")
        return tree / "dual-venue" / MODULE.name

    def test_a7_a_reply_that_names_a_member_twice_is_refused_and_each_row_turns_red_without_the_check(self) -> None:
        # The parser keeps the last value and says nothing, so what stands first is gone before any check sees it. (reply, its healthy text, that text with the member twice, what the last value reads as)
        a64 = "a" * 64
        rows = {
            "a busy last test": (ABSENT_REPLY, '{"at":"end","state":"idle"}', '{"at":"end","state":"busy","state":"idle"}', "NOT_STAGED"),
            "a present last manifest read": (ABSENT_REPLY, '"manifestLast":null', '"manifestLast":{"state":"OK","sha256":"' + a64 + '"},"manifestLast":null', "NOT_STAGED"),
            "an error": (ABSENT_REPLY, '"error":""', '"error":"read failed","error":""', "NOT_STAGED"),
            "the outer state": (ABSENT_REPLY, '"state":"OK"', '"state":"BUSY","state":"OK"', "NOT_STAGED"),
            "written with an escape": (ABSENT_REPLY, '{"at":"end","state":"idle"}', r'{"at":"end","\u0073tate":"busy","state":"idle"}', "NOT_STAGED"),
            "deep in a member nobody reads": (ABSENT_REPLY, '"elapsedMs":5', '"elapsedMs":5,"extra":{"a":[[{"b":1,"b":1}]]}', "NOT_STAGED"),
            "a whole reply, a busy test": (WHOLE_REPLY, '{"at":"exe","state":"idle"}', '{"at":"exe","state":"busy","state":"idle"}', "STAGED"),
            "a whole reply, a missing file": (WHOLE_REPLY, '"name":"@exe@","state":"OK"', '"name":"@exe@","state":"MISSING","state":"OK"', "STAGED"),
            "a whole reply, a file's digest": (WHOLE_REPLY, '"sha256":"@exe-sha@"', '"sha256":"' + a64 + '","sha256":"@exe-sha@"', "STAGED"),
        }
        # (the parser itself refuses two names that differ in case, so this row has no mutant that accepts it; the reason is the check's all the same)
        case_row = (ABSENT_REPLY, '{"at":"end","state":"idle"}', '{"at":"end","State":"busy","state":"idle"}', "")
        controls = {"the healthy whole reply": (WHOLE_REPLY, "STAGED"), "the healthy absence reply": (ABSENT_REPLY, "NOT_STAGED"),
                    "one name in different objects": (ABSENT_REPLY.replace('"elapsedMs":5', '"elapsedMs":5,"extra":{"a":{"a":1},"b":[{"a":1},{"a":2}]}'), "NOT_STAGED")}

        def twice(reply: str, once: str, repeated: str, _: str) -> str:
            self.assertEqual(reply.count(once), 1, once)
            return reply.replace(once, repeated)
        texts = [twice(*r) for r in rows.values()]
        got = self.replies([*texts, twice(*case_row), *(t for t, _ in controls.values())])
        for label, r in zip((*rows, "in another letter case"), got):
            with self.subTest(label):
                self.assert_no_answer(r, "unparsable")
                self.assertRegex(r["error"], r"the answer names the member \$\.\S+ twice")
        for (label, (_, state)), r in zip(controls.items(), got[len(rows) + 1:]):
            with self.subTest(label):
                self.assertEqual((r["state"], r["contentProblem"] or "", r["artifactProblem"] or ""), (state, "", ""), r)
        mutant = self.mutant_tree(MODULE.name, "$twice = Find-VenueJsonDuplicateMember -Text $json -All; ", "")
        for (label, row), r in zip(rows.items(), self.replies(texts, module=mutant)):
            with self.subTest(label, mutant=True):
                self.assertEqual(r["state"], row[3], "without its check the row is not refused")

    def test_a7_a_reply_is_refused_exactly_when_an_independent_reader_finds_a_name_twice(self) -> None:
        rng = random.Random(20261227)
        texts = [ABSENT_REPLY.replace('"elapsedMs":5', '"elapsedMs":5,"extra":' + generated_object(rng, 3)) for _ in range(40)]
        want = [names_one_twice(t) for t in texts]
        self.assertGreater(min(want.count(True), want.count(False)), 9, "both answers are tried")
        for text, twice, r in zip(texts, want, self.replies(texts)):
            with self.subTest(text[text.index('"extra"'):]):
                self.assertEqual((r["state"], r["kind"]), ("BUILD_CHECK_NO_ANSWER", "unparsable") if twice else ("NOT_STAGED", "ok"), r)

    def test_a7_a_build_manifest_that_names_a_member_twice_is_no_sound_build(self) -> None:
        zeros = "0" * 40
        rows = {"the commit": ('"sourceCommit":"@COMMIT@"', f'"sourceCommit":"{zeros}","sourceCommit":"@COMMIT@"'),
                "a file's digest": ('"exe":{"sha256":"@exe-sha@"}', '"exe":{"sha256":"","sha256":"@exe-sha@"}'),
                "the commit, in text only a lenient reader takes": ('"sourceCommit":"@COMMIT@"', f'"sourceCommit":"{zeros}",/**/"sourceCommit":"@COMMIT@"')}
        texts = {label: MANIFEST_TEXT.replace(once, repeated) for label, (once, repeated) in rows.items()}
        for label, text in texts.items():
            with self.subTest(label):
                self.assertNotEqual(text, MANIFEST_TEXT)
                [r] = self.replies([WHOLE_REPLY], manifest=text)
                self.assertTrue((r["contentProblem"] or "").startswith("ATTRCUDA_BUILD_MANIFEST_UNPARSEABLE "), r)
        mutant = self.mutant_tree(MODULE.name, " -or $p.unsound", "")
        for label, text in texts.items():
            with self.subTest(label, mutant=True):
                [r] = self.replies([WHOLE_REPLY], module=mutant, manifest=text)
                self.assertEqual((r["state"], r["contentProblem"], r["artifactProblem"]), ("STAGED", "", ""), r)

    def test_a10_a_lease_record_that_names_a_member_twice_is_unknown_never_idle(self) -> None:
        me, start, dead = os.getpid(), process_start_ms(os.getpid()), 2147483647
        records = {"lease-pid": f'{{"id":"lease-pid","pid":{me},"pid":{dead},"startEpochMs":{start}}}',
                   "lease-escape": f'{{"id":"lease-escape","\\u0070id":{me},"pid":{dead},"startEpochMs":{start}}}',
                   "lease-start": f'{{"id":"lease-start","pid":{me},"startEpochMs":{start},"startEpochMs":{start - 60000}}}',
                   "lease-own": f'{{"id":"lease-other","id":"lease-own","pid":{me},"startEpochMs":{start}}}'}
        put = lambda name, text: (self.root / "slot-holders" / f"{name}.lease.json").write_text(text, encoding="utf-8")
        for name, text in records.items():
            with self.subTest(name):
                self.fresh()
                put(name, text)
                got = self.call(allowLeaseId="lease-own")
                self.assert_no_answer(got, "busy-unknown")
                self.assertIn(f"lease record {name}.lease.json is not one JSON object that names each member once", got["error"])
        self.fresh()
        for name in ("lease-a", "lease-b"):   # the same names in two records, and one of them again in an object inside
            put(name, f'{{"id":"{name}","pid":{dead},"startEpochMs":1,"more":{{"pid":{me}}}}}')
        self.assertEqual(self.call()["state"], "STAGED")
        for name, text in records.items():
            put(name, text)
        mutant = self.mutant_tree(REMOTE.name, "if (-not $seen.Add($m.Name)) { throw 'twice' }", "")
        self.assertEqual(self.call(allowLeaseId="lease-own", module=mutant)["state"], "STAGED", "without the check every one of the records reads idle")

    def busy_tests(self, records: list[str], old: str = "", new: str = "") -> list[str]:
        """What the remote script's own busy test says of each lease record text alone; `old` -> `new` makes a mutant of the script first."""
        text = REMOTE.read_text(encoding="utf-8")
        if old:
            self.assertEqual(text.count(old), 1, old)
        script, case = self.case / "remote-under-test.ps1", self.case / "lease-case.json"
        script.write_text(text.replace(old, new) if old else text, encoding="utf-8")
        case.write_text(json.dumps({"root": str(self.root), "idleName": IDLE_NAME, "records": records}), encoding="utf-8")
        rows = self.run_caller("lease-caller", script, case)
        self.assertEqual(len(rows), len(records))
        return rows

    # a lease whose process is gone, so the record reads idle unless the search refuses it
    LEASE_WITH = '{"id":"lease-x","pid":2147483647,"startEpochMs":1,"more":%s}'
    LEASE_UNKNOWN = "UNKNOWN lease record lease-x.lease.json is not one JSON object that names each member once (at the before test)"

    def test_a10_a_lease_record_is_searched_as_deep_as_the_parser_reads_it(self) -> None:
        def deep(levels: int, inner: str = "") -> str:   # a record of `levels` levels, itself the first, in lists and in objects
            n = levels - 1
            return self.LEASE_WITH % ("[" * n + inner + "]" * n)

        def deep_objects(levels: int) -> str:
            n = levels - 1
            return self.LEASE_WITH % ('{"a":' * n + "1" + "}" * n)
        clean = {f"{how.__name__} {n}": how(n) for how in (deep, deep_objects) for n in (64, 65, 1024)}
        for (label, _), said in zip(clean.items(), self.busy_tests(list(clean.values()))):
            with self.subTest(label):
                self.assertEqual(said, "idle")
        refused = {"65 levels, a name twice at the bottom": deep(64, '{"b":1,"b":2}'), "1024 levels, a name twice at the bottom": deep(1023, '{"b":1,"b":2}'), "1025 levels, more than the parser reads": deep(1025)}
        for label, said in zip(refused, self.busy_tests(list(refused.values()))):
            with self.subTest(label):
                self.assertEqual(said, self.LEASE_UNKNOWN)
        self.assertEqual(self.busy_tests([deep(64), deep(65), deep_objects(65)], ", [Text.Json.JsonDocumentOptions]@{ MaxDepth = 1024 }", ""), ["idle", self.LEASE_UNKNOWN, self.LEASE_UNKNOWN],
                         "without the option a sound record of 65 levels is unknown")

    def test_a10_a_lease_record_that_names_a_member_twice_inside_is_unknown_never_idle(self) -> None:
        rows = {"in an object inside": '{"b":1,"b":2}', "in an object inside a list": '[1,{"b":1,"b":2}]', "in a list in a list": '[[],[{"c":{}},{"b":1,"\\u0062":2}]]',
                "after an object that names it once": '[{"b":1},{"b":1,"b":2}]', "in the first of two": '{"p":{"b":1,"b":2},"q":{"b":1}}'}
        healthy = {"one name in two objects of a list": '[{"b":1},{"b":2}]', "one name in an object and in the one inside": '{"b":{"b":{"b":1}}}', "the record's own names inside": '{"id":"y","pid":1,"startEpochMs":2}'}
        texts = [self.LEASE_WITH % inner for inner in (*rows.values(), *healthy.values())]
        got = self.busy_tests(texts)
        for label, said in zip((*rows, *healthy), got):
            with self.subTest(label):
                self.assertEqual(said, self.LEASE_UNKNOWN if label in rows else "idle")
        # the whole public check says the same
        lease = self.root / "slot-holders" / "lease-x.lease.json"
        for label in ("in an object inside", "in an object inside a list"):
            with self.subTest(label, check="public"):
                lease.write_text(self.LEASE_WITH % rows[label], encoding="utf-8")
                got = self.call()
                self.assert_no_answer(got, "busy-unknown")
                self.assertIn(self.LEASE_UNKNOWN.removeprefix("UNKNOWN "), got["error"])
        lease.write_text(self.LEASE_WITH % ("[" * 64 + "]" * 64), encoding="utf-8")
        with self.subTest("65 levels, no name twice", check="public"):
            self.assertEqual(self.call()["state"], "STAGED")
        idle = ["idle"] * len(texts)
        self.assertEqual(self.busy_tests(texts, "; $open.Push($m.Value) }", " }"), idle, "a search of the root object alone reads every one of them idle")
        self.assertEqual(self.busy_tests([self.LEASE_WITH % rows[k] for k in ("in an object inside", "in an object inside a list")], "foreach ($x in $e.EnumerateArray()) { $open.Push($x) }", ""),
                         [self.LEASE_UNKNOWN, "idle"], "a search that skips lists")

    def test_a10_a_lease_record_is_unknown_exactly_when_an_independent_reader_finds_a_name_twice(self) -> None:
        rng = random.Random(20261228)
        texts = [self.LEASE_WITH % generated_object(rng, 4) for _ in range(200)]
        want = [names_one_twice(t) for t in texts]
        self.assertGreater(min(want.count(True), want.count(False)), 49, "both answers are tried")
        for text, twice, said in zip(texts, want, self.busy_tests(texts)):
            with self.subTest(text):
                self.assertEqual(said, self.LEASE_UNKNOWN if twice else "idle")

    def test_a8_the_remote_script_itself_refuses_a_request_for_another_host(self) -> None:
        got = self.call(seam=write_seam(self.case, self.root, expectedHost="SOME-OTHER-PC"))
        self.assert_no_answer(got, "wrong-host")

    def test_a9_a_call_with_no_answer_is_typed_by_its_kind(self) -> None:
        for mode, kind in {"exit255": "exit", "noline": "no-line", "garbage": "unparsable"}.items():
            with self.subTest(mode):
                self.assert_no_answer(self.call(mode), kind)
        with self.subTest("program missing"):
            self.assert_no_answer(self.call(seam=write_seam(self.case, self.root, sshExe=str(self.case / "no-such-ssh.exe"))), "launch")
        with self.subTest("a file held with no sharing"):
            hold = vlb.ExclusiveHold(self.cache / self.names()["exe"])
            try:
                got = self.call()
            finally:
                hold.release()
            self.assert_no_answer(got, "file-read-error")
            self.assertIn(f"file={self.names()['exe']} ", got["error"])

    def test_a9_a_program_that_never_answers_ends_at_the_wall_limit_with_its_whole_process_tree(self) -> None:
        for mode in ("hang", "deaf", "orphan"):
            with self.subTest(mode):
                self.fresh()
                # (a shortened wall limit needs the minimum under it: no call starts with less than the minimum left of its own limit)
                got = self.call(mode, limits={"VenueBuildCheckWallSec": 8.0, "VenueBuildCheckReserveSec": 2.0, "VenueBuildCheckMinSec": 4.0})
                self.assert_no_answer(got, "timeout")
                self.assertIn("(its process tree was ended)", got["error"])
                self.assertLessEqual(got["wallMs"], 8000, "the end of the process tree is inside the wall limit too")
                if mode != "deaf":
                    for pid in (self.case / "ssh-calls.jsonl.pids").read_text(encoding="utf-8").split():
                        self.assertTrue(vlb._wait_pid_gone(int(pid), 5), f"pid {pid} outlived the call")

    def test_a2_a_tree_that_outlives_the_kill_is_never_said_to_have_ended_and_the_wait_for_it_stays_in_the_limit(self) -> None:
        # the module with its kills replaced: by nothing, as a kill that fails or has no effect (the root, hang, or only its child, orphan, is still there), or by one that takes 4 s
        tree = self.case / "tree" / "profiling"
        shutil.copytree(DV.parent, tree)
        module = tree / "dual-venue" / MODULE.name
        text = module.read_text(encoding="utf-8")
        start, stop = text.index("function Invoke-VenueBuildCheckSsh"), text.index("function Get-VenueArtifactProblem")
        for mode, on_pool, in_line in (("hang", "[Threading.Tasks.Task]::CompletedTask", "[void]$p"), ("orphan", "[Threading.Tasks.Task]::CompletedTask", "[void]$p"),
                                       ("hang", "[Threading.Tasks.Task]::Delay(4000)", "[Threading.Thread]::Sleep(4000)")):
            with self.subTest(mode, kill=on_pool):
                body = text[start:stop].replace("& $killTree", on_pool).replace("$p.Kill($true)", in_line)
                self.assertNotEqual(body, text[start:stop])
                module.write_text(text[:start] + body + text[stop:], encoding="utf-8")
                (self.case / "ssh-calls.jsonl").unlink(missing_ok=True)
                got = self.call(mode, module=module, limits={"VenueBuildCheckWallSec": 8.0, "VenueBuildCheckReserveSec": 2.0, "VenueBuildCheckMinSec": 4.0}, pidsFile=str(self.case / "ssh-calls.jsonl.pids"))
                self.assert_no_answer(got, "timeout")
                self.assertGreaterEqual(got["alive"], 1, got)
                self.assertIn("(its process tree may still run: ", got["error"])
                self.assertLess(got["sec"], 9.0, "5 s for the answer and one wait of 2 s: a second wait of 2 s would end at 9 s, past the limit")

    def test_a1_a9_no_call_starts_with_under_25_s_left_wherever_the_caller_was_held_up(self) -> None:
        # the program does not exist, so a start that is tried reads "launch". Quarters of a second are exact in a double.
        seam = write_seam(self.case, self.root, sshExe=str(self.case / "no-such-ssh.exe"))
        points = [{"at": 3.5, "end": 3.5 + room, "to": 3.5 + held, "read": read}
                  for room in (24.5, 24.75, 25.0, 25.25, 26.0, 40.0, 60.0, 90.0, 90.25, 120.0, 330.0) for read in (1, 2, 3)
                  for held in sorted({h for h in (0.0, 0.25, 0.5, room - 25.25, room - 25.0, room - 24.75, room, room + 5.0, 64.75, 65.0, 65.25, 89.75, 90.25, 91.0) if h >= 0})]
        for q, r in zip(points, self.on_clock(points, seam)):
            with self.subTest(**q):
                # the third read is the one right before the start: the call's own 90 s count there too, not only the caller's budget
                started = q["to"] if q["read"] <= 2 else q["at"]
                self.assertEqual(r["kind"], "launch" if min(started + 90.0, q["end"]) - q["to"] >= 25.0 else "no-room", r)
                if r["kind"] == "launch":
                    self.assertEqual(r["endSec"], min(started + 90.0, q["end"]), "the whole check ends at the call's limit")
        # with a remote script that cannot be read, a budget already spent is still said to be that: a busy venue's repeat keeps its answer by it
        for q, r in zip(points, self.on_clock(points, seam, str(self.case / "no-such-script.ps1"))):
            with self.subTest("unreadable script", **q):
                asked = q["to"] if q["read"] <= 2 else q["at"]   # (the second read comes after the failed read of the script)
                self.assertEqual(r["kind"], "launch" if q["end"] - asked >= 25.0 else "no-room", r)
                self.assertEqual("the remote script could not be read" in r["detail"], r["kind"] == "launch", r)

    def test_a1_an_answer_first_seen_after_the_limit_is_no_answer(self) -> None:
        # reads 1-3 come before the start, 4-6 bound the three waits, 7 is the look at the clock once the answer is in, 8 the one when it was judged
        def points(reads: tuple[int, ...]) -> list[dict]:
            return [{"at": 0.0, "end": end, "to": limit + late, "read": read} for end, limit in ((40.0, 40.0), (330.0, 90.0)) for read in reads
                    for late in ((-0.25, 0.0, 0.25, 10.0, 300.0) if read >= 7 else (0.25, 10.0, 300.0))]
        late = lambda q: q["to"] > min(q["end"], 90.0)
        quick = write_seam(self.case, self.root, sshExe=os.path.join(os.environ["SystemRoot"], "System32", "cmd.exe"), sshArgs=["/d", "/c", "exit 0"])
        sweep = points((4, 5, 6, 7))
        for q, r in zip(sweep, self.on_clock(sweep, quick)):
            with self.subTest(**q):
                self.assertEqual(r["kind"], "timeout" if late(q) else "no-line", r)   # (no-line: the answer was read)
        near = [q for q in points((7, 8)) if q["to"] - min(q["end"], 90.0) in (0.0, 0.25)]
        for label, kind, arrange in (("a whole answer", "ok", lambda: None), ("no manifest there", "ok", self.manifest.unlink),
                                     ("busy", "busy", lambda: (self.root / "running" / "j1.started.json").write_text("{}", encoding="utf-8"))):
            arrange()
            for q, r in zip(near, self.on_clock(near, write_seam(self.case, self.root))):
                with self.subTest(label, **q):
                    self.assertEqual(r["kind"], "timeout" if late(q) else kind, r)

    def test_a1_what_is_done_with_the_answer_ends_at_the_ssh_limit_too(self) -> None:
        # the caller has 330 s, the call 12 s: a read of the manifest facts that blocks for 20 s, and a caller held up past the limit before that read, are no answer
        limits = {"VenueBuildCheckWallSec": 12.0, "VenueBuildCheckReserveSec": 2.0, "VenueBuildCheckMinSec": 4.0}
        for label, more, why in (("a slow facts read", {"TestReadDelayMs": 20000}, ""), ("held up before it", {"TestPreReadDelayMs": 12500}, "no time is left of -TimeoutSec"),
                                 ("and under a cap", {"TestPreReadDelayMs": 12500, "CallCapSec": 12.0}, "no time is left of -CallCapSec")):
            with self.subTest(label):
                self.fresh()
                got = self.call(limits=limits, timeoutSec=30, artifactTimeoutSec=300, more=more)
                self.assertEqual(len(ssh_calls(self.case)), 1)
                self.assert_no_answer(got, "timeout")
                self.assertIn(why, got["error"])
                if not why:
                    self.assertLess(got["sec"], 15.0, "the 12 s limit, not the end of the read")

    def test_a1_a_staged_answer_compared_after_the_ssh_limit_is_no_answer(self) -> None:
        files = [{"label": k, "name": n, "state": "OK", "length": 1, "sha256": hashlib.sha256((self.cache / n).read_bytes()).hexdigest()} for k, n in self.names().items()]
        good = self.manifest.read_bytes()
        unsound = good.replace(b'"pendingSymbolPresence": false', b'"pendingSymbolPresence": 0')   # STAGED with a contentProblem: nothing is compared
        self.assertNotEqual(unsound, good)

        def point(how: str, end: float, late: float) -> dict:
            body = unsound if how == "content" else good
            got = [dict(f, sha256="0" * 64) if how == "differs" and f["label"] == "exe" else f for f in files]
            answer = {"files": got, "manifestLast": {"state": "OK", "sha256": hashlib.sha256(body).hexdigest()}}
            return {"how": how, "end": end, "answered": late if how == "content" else -1.0, "later": late, "bytes": base64.b64encode(body).decode(), "answer": answer}

        points = [point(how, end, late) for how in ("match", "differs", "content") for end in (40.0, 90.0) for late in (-0.5, -0.25, 0.0, 0.25, 10.0, 300.0)]
        # a missing manifest too: the answer was judged on time, and the absence is said `late` s past the call's end
        points += [{"how": "missing", "end": end, "answered": late, "later": late, "bytes": None, "answer": {"files": [], "manifestLast": None}}
                   for end in (40.0, 90.0) for late in (-0.5, -0.25, 0.0, 0.25, 10.0, 300.0)]
        p = self.case / "late-case.json"
        p.write_text(json.dumps({"seam": str(write_seam(self.case, self.root)), "commit": self.commit, "share": str(self.case / "no-share"), "points": points}), encoding="utf-8")
        rows = self.run_caller("late-caller", MODULE, p)
        self.assertEqual(len(rows), len(points))
        for q, r in zip(points, rows):
            with self.subTest(q["how"], end=q["end"], late=q["later"]):
                if q["later"] > 0:
                    self.assertEqual((r["state"], r["kind"], r["sha256"]), ("BUILD_CHECK_NO_ANSWER", "timeout", None), r)
                    continue
                self.assertEqual(r["state"], "NOT_STAGED" if q["how"] == "missing" else "STAGED", r)
                self.assertEqual(bool(r["contentProblem"]), q["how"] == "content", r)
                self.assertEqual((r["artifactProblem"] or "").startswith("BUILD_ARTIFACT_MISMATCH "), q["how"] == "differs", r)

    def test_a1_every_verdict_of_the_ssh_branch_is_judged_against_the_call_end_right_before_it_is_returned(self) -> None:
        # busy, and the last return (a facts read with no digest): late is a timeout. An answer that already is no answer keeps its own kind, however late.
        points = [{"how": how, "end": end, "answered": -1.0, "later": later, "bytes": base64.b64encode(self.manifest.read_bytes()).decode() if how == "nohash" else None,
                   "answer": {"files": [], "manifestLast": None}}
                  for how in ("busy", "none", "nohash") for end in (40.0, 90.0) for later in (-0.5, -0.25, 0.0, 0.25, 10.0, 300.0) if how != "nohash" or later > 0]
        p = self.case / "late-case.json"
        p.write_text(json.dumps({"seam": str(write_seam(self.case, self.root)), "commit": self.commit, "share": str(self.case / "no-share"), "points": points}), encoding="utf-8")
        rows = self.run_caller("late-caller", MODULE, p)
        self.assertEqual(len(rows), len(points))
        for q, r in zip(points, rows):
            with self.subTest(q["how"], end=q["end"], late=q["later"]):
                if q["how"] == "none":
                    want = ("BUILD_CHECK_NO_ANSWER", "exit")
                else:
                    want = ("BUILD_CHECK_NO_ANSWER", "timeout") if q["later"] > 0 else ("VENUE_BUSY", "busy")
                self.assertEqual((r["state"], r["kind"], r["sha256"]), (*want, None), r)

    def test_a12_the_remote_hard_end_counts_from_the_scripts_start_and_needs_no_reader_of_stderr(self) -> None:
        # a limit of 5 s, so a hard end at 7 s however late the timer is set, or at once when it is set after that; 1 s later when the report blocks. The script says when it started.
        request = {"nonce": "a" * 32, "expectedHost": HOST, "agentRoot": str(self.root), "manifestName": self.manifest.name, "artifacts": self.names(), "allowLeaseId": "",
                   "busyProcessNames": [IDLE_NAME], "maxSec": 5}
        b64 = lambda s: base64.b64encode(s.encode("utf-8")).decode()

        def ends_after(case: tuple[float, float, str]) -> float | None:
            delay, between, block = case
            text = self.injected_text({"$timer = $null": "[Console]::Out.WriteLine('T0 ' + [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()); [Console]::Out.Flush()",
                                       "$x = [Linq.Expressions.Expression]": f"[Threading.Thread]::Sleep({int(delay * 1000)})",
                                       "$exitOnly = ": f"[Threading.Thread]::Sleep({int(between * 1000)})", "$m = & $readFile": block})
            p = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "-"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                p.stdin.write(f"& ([scriptblock]::Create([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('{b64(text)}')))) -Request '{b64(json.dumps(request))}'\n")
                p.stdin.close()
                started = int(p.stdout.readline().split()[1]) / 1000.0
                try:
                    p.wait(timeout=25)   # (stderr is read by nobody)
                except subprocess.TimeoutExpired:
                    return None
                self.assertEqual(p.returncode, 3)
                return time.time() - started
            finally:
                p.kill()
                p.wait(timeout=60)
                p.stdout.close()
                p.stderr.close()

        sleeps, full = "[Threading.Thread]::Sleep(600000)", "[Console]::Error.Write([string]::new('x', 4194304))"
        cases = {(0.0, 0.0, sleeps): 7.0, (4.0, 0.0, sleeps): 7.0, (6.5, 0.0, sleeps): 7.0, (9.0, 0.0, sleeps): 9.0, (0.0, 0.0, full): 8.0, (0.0, 5.0, full): 8.0}
        with ThreadPoolExecutor(len(cases)) as pool:
            took = list(pool.map(ends_after, cases))
        for (delay, between, block), want, sec in zip(cases, cases.values(), took):
            with self.subTest(timer_set_after=delay, second_timer_later_by=between, stderr_blocked=block == full):
                self.assertIsNotNone(sec, "it never ended")
                self.assertGreater(sec, want - 0.2)
                self.assertLess(sec, want + 3.5)

    def test_a14_a_claim_nobody_could_read_is_unknown_and_one_read_late_is_what_it_says(self) -> None:
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(self.tmp / "claim-caller.ps1"), "-Module", str(MODULE)], capture_output=True, text=True, timeout=120)
        want = []
        for how, state in (("held", "BUSY"), ("half written", "LIVE")):
            for n in range(14):   # ten reads, 200 ms apart
                want.append(f"{how}|{n}|False|STALE|{n + 1}|{200 * n}" if n < 10 else f"{how}|{n}|True|{state}|10|1800")
        self.assertEqual([l[4:] for l in r.stdout.splitlines() if l.startswith("ROW ")], want, r.stdout + r.stderr)

    def test_a9_with_under_25_s_left_no_call_is_made(self) -> None:
        got = self.call(timeoutSec=20, artifactTimeoutSec=4)
        self.assert_no_answer(got, "no-room")
        self.assertEqual(ssh_calls(self.case), [])

    def test_the_remote_limit_is_15_s_under_the_local_one_and_the_local_one_never_passes_90_s_or_the_callers_budget(self) -> None:
        self.call(timeoutSec=30, artifactTimeoutSec=300)
        self.call(timeoutSec=30, artifactTimeoutSec=10)
        first, second = [c["maxSec"] for c in ssh_calls(self.case)]
        self.assertEqual(first, 75)
        self.assertIn(second, (23, 24), "40 s less 15 s, and less what the call spent before it asked")
        # the script is read before the room is measured: a slow read is then no part of a call that already has its limit
        text = MODULE.read_text(encoding="utf-8")
        body = text[text.index("function Invoke-VenueBuildCheckSsh"):text.index("function Get-VenueArtifactProblem")]
        self.assertLess(body.index("ReadAllText($script:VenueBuildCheckRemoteScript)"), body.index("$left = $EndSec"))

    def test_a10_a_busy_venue_is_busy_and_no_build_file_is_opened(self) -> None:
        me, start = os.getpid(), process_start_ms(os.getpid())
        cases = {
            "active job marker": (lambda: (self.root / "running" / "j1.started.json").write_text("{}", encoding="utf-8"), {}, "active job marker j1.started.json"),
            "unresolved marker tmp": (lambda: (self.root / "running" / f"j1.started.json.{'a' * 32}.tmp").write_text("{}", encoding="utf-8"), {}, f"active job marker j1.started.json.{'a' * 32}.tmp"),
            "legacy marker tmp": (lambda: (self.root / "running" / "j1.started.json.tmp").write_text("{}", encoding="utf-8"), {}, "active job marker j1.started.json.tmp"),
            "foreign lease": (lambda: lease_record(self.root, "lease-x", me, start), {}, "active lease lease-x.lease.json"),
            "matching process": (lambda: None, {"busyProcessNames": [Path(sys.executable).stem + "*"]}, "running process "),
        }
        for label, (arrange, over, why) in cases.items():
            with self.subTest(label):
                self.fresh()
                arrange()
                holds = [vlb.ExclusiveHold(p) for p in (self.manifest, *(self.cache / n for n in self.names().values()))]   # an open of any of them is a file-read-error
                try:
                    got = self.call(seam=write_seam(self.case, self.root, **over))
                finally:
                    for h in holds:
                        h.release()
                self.assertEqual(got["state"], "VENUE_BUSY", got)
                self.assertIn(why, got["error"])

    def test_a10_a_lease_whose_process_is_gone_or_reused_and_the_callers_own_lease_do_not_count(self) -> None:
        me, start = os.getpid(), process_start_ms(os.getpid())
        lease_record(self.root, "lease-reused", me, start - 60000)
        gone = subprocess.Popen([sys.executable, "-c", "pass"])
        gone.wait(timeout=60)
        lease_record(self.root, "lease-gone", gone.pid, start)
        lease_record(self.root, "lease-own", me, start)
        # markers the agent has set aside are resolved, as the quiet gate reads them
        for name in (f"j1.started.json.{'a' * 32}.tmp.stale-638000000000000000", "j2.started.json.corrupt-638000000000000000", "j3.started.json.tmp.stale-638000000000000000"):
            (self.root / "running" / name).write_text("{}", encoding="utf-8")
        self.assertEqual(self.call(allowLeaseId="lease-own")["state"], "STAGED")
        self.assertEqual(self.call(allowLeaseId="lease-other")["state"], "VENUE_BUSY")
        # a record of another name that says it is the caller's lease is a foreign one
        (self.root / "slot-holders" / "lease-own.lease.json").rename(self.root / "slot-holders" / "lease-foreign.lease.json")
        got = self.call(allowLeaseId="lease-own")
        self.assertEqual(got["state"], "VENUE_BUSY", got)
        self.assertIn("active lease lease-foreign.lease.json", got["error"])

    def test_a11_a_venue_that_turns_busy_between_two_files_stops_the_hash_there(self) -> None:
        marker = str(self.root / "running" / "late.started.json").replace("'", "''")
        holds = [vlb.ExclusiveHold(self.cache / self.names()[k]) for k in ("exe", "dll")]   # opened after the zip, either would be a file-read-error
        try:
            got = self.call(limits=self.injected_remote("& $testBusy $k", f"if ($k -ceq 'packageZip') {{ [IO.File]::WriteAllText('{marker}', '{{}}') }}"))
        finally:
            for h in holds:
                h.release()
        self.assertEqual(got["state"], "VENUE_BUSY", got)
        self.assertIn("active job marker late.started.json (at the packageZip test)", got["error"])

    def test_a12_a_busy_state_that_cannot_be_read_is_no_answer_never_idle(self) -> None:
        def hold_lease():
            return vlb.ExclusiveHold(lease_record(self.root, "lease-x", os.getpid(), 1))
        cases = {
            "no running folder": lambda: shutil.rmtree(self.root / "running"),
            "no slot-holders folder": lambda: shutil.rmtree(self.root / "slot-holders"),
            "lease record held": hold_lease,
            "lease record not JSON": lambda: (self.root / "slot-holders" / "lease-x.lease.json").write_text("{", encoding="utf-8") and None,
            "lease record in a list": lambda: (self.root / "slot-holders" / "lease-x.lease.json").write_text('[{"id": "lease-x", "pid": 2147483647, "startEpochMs": 1}]', encoding="utf-8") and None,
            "lease record with no pid":lambda: (self.root / "slot-holders" / "lease-x.lease.json").write_text('{"id": "lease-x"}', encoding="utf-8") and None,
        }
        for label, arrange in cases.items():
            with self.subTest(label):
                self.fresh()
                hold = arrange()
                try:
                    self.assert_no_answer(self.call(), "busy-unknown")
                finally:
                    if hold is not None:
                        hold.release()

    def test_a16_a_route_that_is_missing_unknown_or_malformed_throws_typed(self) -> None:
        good = {"agentShare": "\\\\b\\s", "agentRoot": "C:\\a", "expectedHost": "B"}
        cases = {"missing": good, "unknown": {**good, "stagedBuildCheck": {"route": "smb"}}, "malformed": {**good, "stagedBuildCheck": "ssh"}, "a list": {**good, "stagedBuildCheck": [{"route": "ssh"}]},
                 "case": {**good, "stagedBuildCheck": {"route": "SSH", "sshHost": "b"}}, "no host": {**good, "stagedBuildCheck": {"route": "ssh"}},
                 "a host that is an option": {**good, "stagedBuildCheck": {"route": "ssh", "sshHost": "-oProxyCommand=x"}},
                 "no expectedHost": {"agentShare": "\\\\b\\s", "agentRoot": "C:\\a", "stagedBuildCheck": {"route": "ssh", "sshHost": "b"}}}
        lines = [f"Import-Module '{vlb.psq(MODULE)}' -Force -DisableNameChecking"]
        for i, (label, entry) in enumerate(cases.items()):
            t = self.case / f"table-{i}.json"
            t.write_text(json.dumps({"venues": {"bachelor": entry}}), encoding="utf-8")
            lines.append(f"try {{ $r = Resolve-VenueBuildCheckRoute -Venue bachelor -TablePath '{vlb.psq(t)}'; 'ROW {label}|resolved ' + $r.route }} catch {{ 'ROW {label}|' + $_.Exception.Message }}")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "\n".join(lines)], capture_output=True, text=True, timeout=120)
        rows = dict(l[4:].split("|", 1) for l in r.stdout.splitlines() if l.startswith("ROW "))
        self.assertEqual(sorted(rows), sorted(cases), r.stdout + r.stderr)
        for label, text in rows.items():
            self.assertTrue(text.startswith("BUILD_CHECK_ROUTE_UNKNOWN venue=bachelor: "), f"{label}: {text}")

    def test_a8_a15_a_settings_file_that_is_a_list_and_a_retry_time_that_is_no_usable_number_are_refused(self) -> None:
        # (one good seam first: the refusals below are not about the rest of the file)
        seam = json.loads(write_seam(self.case, self.root).read_text(encoding="utf-8"))
        good = {"agentShare": "\\\\b\\s", "agentRoot": "C:\\a", "expectedHost": "B", "stagedBuildCheck": {"route": "ssh", "sshHost": "b"}}
        cases = {"good": ("SeamPath", seam), "a seam in a list": ("SeamPath", [seam]), "a table in a list": ("TablePath", [{"venues": {"bachelor": good}}]),
                 **{f"busyRetrySec {v!r}": ("SeamPath", {**seam, "busyRetrySec": v}) for v in (-1, 0, 0.0004, -2147483.649, 601, 1e300, "1", True, [1])}}
        lines = [f"Import-Module '{vlb.psq(MODULE)}' -Force -DisableNameChecking"]
        for i, (label, (param, doc)) in enumerate(cases.items()):
            f = self.case / f"route-{i}.json"
            f.write_text(json.dumps(doc), encoding="utf-8")
            lines.append(f"try {{ $r = Resolve-VenueBuildCheckRoute -Venue bachelor -{param} '{vlb.psq(f)}'; 'ROW {vlb.psq(label)}|resolved' }} catch {{ 'ROW {vlb.psq(label)}|' + $_.Exception.Message }}")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "\n".join(lines)], capture_output=True, text=True, timeout=120)
        rows = dict(l[4:].split("|", 1) for l in r.stdout.splitlines() if l.startswith("ROW "))
        self.assertEqual(sorted(rows), sorted(cases), r.stdout + r.stderr)
        for label, text in rows.items():
            with self.subTest(label):
                self.assertTrue(text == "resolved" if label == "good" else text.startswith("BUILD_CHECK_ROUTE_UNKNOWN venue=bachelor: "), text)

    def test_a13_the_venues_own_share_in_any_spelling_takes_the_ssh_route_and_a_folder_of_it_does_not(self) -> None:
        own = "\\\\venue-host.invalid\\build-share"
        table = self.case / "venues.json"
        table.write_text(json.dumps({"venues": {"bachelor": {"agentShare": own, "agentRoot": "C:\\a", "expectedHost": "B", "stagedBuildCheck": {"route": "ssh", "sshHost": "b"}}}}), encoding="utf-8")
        same = [own, own.upper(), own + "\\", own + "\\\\", own.replace("\\", "/"), own.replace("\\", "/") + "/", own + "\\.", own + "\\.\\", own + "\\sub\\..", own + "/./sub/../",
                "\\\\?\\UNC" + own[1:], "\\\\.\\UNC" + own[1:] + "\\.", "//?/unc/" + own[2:].replace("\\", "/")]
        other = [own + "\\sub", own + "\\.\\sub", own + "\\sub\\..\\sub2", own + "2", "\\\\?\\UNC" + own[1:] + "\\sub", "\\\\other-host.invalid\\build-share", "C:\\build-share"]
        script = (f"Import-Module '{vlb.psq(MODULE)}' -Force -DisableNameChecking\nforeach ($s in ('{'|'.join(same + other)}' -split '\\|')) {{\n"
                  f"$r = Resolve-VenueBuildCheckRoute -Venue bachelor -TablePath '{vlb.psq(table)}' -AgentShare $s; \"ROW $s|$($r.route)|$($r.reason)\" }}")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual([l[4:] for l in r.stdout.splitlines() if l.startswith("ROW ")],
                         [f"{s}|ssh|venue-setting" for s in same] + [f"{s}|share|agent-share-override" for s in other], r.stdout + r.stderr)

    def test_a17_the_committed_routes_and_an_agent_share_that_is_not_the_venues_own(self) -> None:
        script = (f"Import-Module '{vlb.psq(MODULE)}' -Force -DisableNameChecking\n"
                  "foreach ($a in @(@{Venue='bachelor'}, @{Venue='bachelor';AgentShare='\\\\BACHELOR\\mlv-agent\\'}, @{Venue='bachelor';AgentShare='C:\\x'}, @{Venue='ultra-magnus'})) {\n"
                  "$r = Resolve-VenueBuildCheckRoute @a; \"ROW $($r.venue)|$($r.route)|$($r.reason)|$($r.sshHost)|$($r.sshArgs -join ' ')\" }")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        # the check never writes known_hosts, whatever the user's ssh config says: an unknown key is refused, and no address or further key is added
        ssh = ("bachelor|-o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=yes -o CheckHostIP=no -o UpdateHostKeys=no -o PermitLocalCommand=no -o KnownHostsCommand=none "
               "-o VerifyHostKeyDNS=no -o NoHostAuthenticationForLocalhost=no -o ProxyJump=none -o ProxyCommand=none -o ControlMaster=no -o ControlPath=none -o ClearAllForwardings=yes "
               "-o ForwardAgent=no bachelor pwsh -NoProfile -Command -")
        self.assertEqual([l[4:] for l in r.stdout.splitlines() if l.startswith("ROW ")],
                         [f"bachelor|ssh|venue-setting|{ssh}", f"bachelor|ssh|venue-setting|{ssh}", f"bachelor|share|agent-share-override|{ssh}", "ultra-magnus|share|venue-setting||"], r.stdout + r.stderr)

    def test_a17_the_built_arguments_beat_a_user_config_that_would_save_a_new_host_key(self) -> None:
        # `ssh -G` prints what a connection would use and connects to nothing
        config = self.case / "ssh_config"
        config.write_text("Host bachelor\n  HostName venue-host.invalid\n  StrictHostKeyChecking accept-new\n  CheckHostIP yes\n  UpdateHostKeys yes\n", encoding="utf-8")
        script = (f"Import-Module '{vlb.psq(MODULE)}' -Force -DisableNameChecking\n"
                  "$r = Resolve-VenueBuildCheckRoute -Venue bachelor\n"
                  "'ROW ' + (ConvertTo-Json -Compress -InputObject @(@($r.sshExe) + @($r.sshArgs)))")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        exe, *args = json.loads(next(l for l in r.stdout.splitlines() if l.startswith("ROW "))[4:])
        self.assertEqual(args[-2:], ["bachelor", "pwsh -NoProfile -Command -"], args)

        def effective(options: list[str]) -> dict[str, str]:
            g = subprocess.run([exe, "-G", "-F", str(config), *options, "bachelor"], capture_output=True, text=True, timeout=60)
            self.assertEqual(g.returncode, 0, g.stdout + g.stderr)
            return dict(l.split(" ", 1) for l in g.stdout.splitlines() if " " in l)

        without, built = effective([]), effective(args[:-2])
        self.assertEqual(without["stricthostkeychecking"], "accept-new", "the config above was read")
        self.assertIn(built["stricthostkeychecking"], ("true", "yes"))
        self.assertIn(built["checkhostip"], ("no", "false"))
        self.assertIn(built["updatehostkeys"], ("no", "false"))

    def test_a17_the_built_arguments_beat_a_user_config_in_every_setting_the_check_decides(self) -> None:
        # `ssh -G` only. A proxy jump and a proxy command shut each other out, so each has its own config; everything else is in both.
        script = (f"Import-Module '{vlb.psq(MODULE)}' -Force -DisableNameChecking\n"
                  "$r = Resolve-VenueBuildCheckRoute -Venue bachelor\n"
                  "'ROW ' + (ConvertTo-Json -Compress -InputObject @(@($r.sshExe) + @($r.sshArgs)))")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        exe, *args = json.loads(next(l for l in r.stdout.splitlines() if l.startswith("ROW "))[4:])
        opposite = ["Host bachelor", "  HostName venue-host.invalid", "  PermitLocalCommand yes", "  LocalCommand echo local", "  KnownHostsCommand /opt/khc %H", "  VerifyHostKeyDNS yes",
                    "  NoHostAuthenticationForLocalhost yes", "  ControlMaster auto", "  ControlPath /tmp/cm-%h", "  ClearAllForwardings no", "  LocalForward 10001 venue-host.invalid:80", "  ForwardAgent yes"]
        # key -> (what the config above makes it, what the built arguments make it); None = `ssh -G` prints no line for it
        keys = {"permitlocalcommand": (("yes",), ("no",)), "knownhostscommand": (("/opt/khc %H",), (None, "none")), "verifyhostkeydns": (("yes", "true"), ("no", "false")),
                "nohostauthenticationforlocalhost": (("yes",), ("no",)), "controlmaster": (("auto",), ("no", "false")), "controlpath": (("/tmp/cm-venue-host.invalid",), (None, "none")),
                "clearallforwardings": (("no",), ("yes",)), "localforward": (("10001 [venue-host.invalid]:80",), (None,)), "forwardagent": (("yes",), ("no",))}
        for proxy, line, value in (("proxyjump", "ProxyJump jump.invalid", "jump.invalid"), ("proxycommand", "ProxyCommand C:/proxy.exe %h %p", "C:/proxy.exe %h %p")):
            config = self.case / f"ssh_config-{proxy}"
            config.write_text("\n".join([*opposite, "  " + line]) + "\n", encoding="utf-8")

            def effective(options: list[str]) -> dict[str, str]:
                g = subprocess.run([exe, "-G", "-F", str(config), *options, "bachelor"], capture_output=True, text=True, timeout=60)
                self.assertEqual(g.returncode, 0, g.stdout + g.stderr)
                return dict(l.split(" ", 1) for l in g.stdout.splitlines() if " " in l)

            without, built = effective([]), effective(args[:-2])
            for key, (was, now) in {**keys, proxy: ((value,), (None, "none"))}.items():
                with self.subTest(key, config=proxy):
                    self.assertIn(without.get(key), was, "the config above was read")
                    self.assertIn(built.get(key), now)

    def test_a17_the_share_route_reads_the_share_as_before_and_makes_no_ssh_call(self) -> None:
        for label, spoil in (("good", None), ("wrong exe", "exe")):
            with self.subTest(label):
                self.fresh()
                if spoil:
                    (self.cache / self.names()[spoil]).write_bytes(b"another build")
                before = self.call(use_seam=False, share=self.root)
                got = self.call(seam=write_seam(self.case, self.root, route="share"), share=self.root)
                drop = lambda d: {k: v for k, v in d.items() if k != "sec"}
                self.assertEqual(drop(got), drop(before))
                self.assertEqual((got["state"], got["sha256"]), ("STAGED", self.sha))
                self.assertEqual(bool(got["artifactProblem"]), bool(spoil), got)
                self.assertEqual(ssh_calls(self.case), [])

    def test_a20_the_remote_script_ends_itself_at_its_limit_inside_a_large_file(self) -> None:
        zip_path = self.cache / self.names()["packageZip"]
        hollow_file(zip_path, 32 * 1024 ** 3)   # more than SHA-256 takes in the 6 s the remote script gets here
        try:   # (6 s, not 1: on a loaded host the first busy test and the manifest alone can take a second)
            got = self.call(limits={"VenueBuildCheckWallSec": 50.0, "VenueBuildCheckReserveSec": 44.0})
        finally:
            zip_path.unlink()
        self.assert_no_answer(got, "remote-time-limit")
        self.assertRegex(got["error"], f"the remote limit of [56] s was reached in {zip_path.name} after ")
        self.assertLess(got["sec"], 45, "it ended by itself, not at the local limit (a 47 s wait)")

    def test_a20_the_remote_script_ends_itself_when_a_call_outside_the_file_reads_blocks(self) -> None:
        limits = {"VenueBuildCheckWallSec": 30.0, "VenueBuildCheckReserveSec": 29.0, **self.injected_remote("$m = & $readFile", "[Threading.Thread]::Sleep(600000)")}
        got = self.call(limits=limits)
        self.assert_no_answer(got, "exit")
        self.assertIn("ssh exit 3: VENUE_REMOTE_HARD_LIMIT blocked in the before busy test", got["error"])
        self.assertLess(got["sec"], 25, "it ended by itself, not at the local 30 s limit")


@vlb.requires_windows_pwsh
class VenueBuildCheckBatchTests(vlb.VenueLeaseBatchLegPlanTests):
    """The lease batch on the ssh route, whole runs over the lease-batch fakes: the plan preflight, the claim guard and the open guard."""

    @classmethod
    def setUpClass(cls) -> None:
        super().setUpClass()
        (cls.tmp / "umrun-leases.ps1").write_text(UMRUN_LEASES, encoding="utf-8")

    def setUp(self) -> None:
        super().setUp()
        self.fresh()

    def fresh(self) -> None:
        self._init_case(Path(tempfile.mkdtemp(prefix="case-", dir=self.tmp)))
        self._stage_case()
        # the venue's own disk: what the remote script reads. The share keeps the manifests only, so a hash over the share would find no artifact there.
        self.agent_root = self.case / "agent"
        shutil.copytree(self.share / "cache", self.agent_root / "cache")
        for d in ("running", "slot-holders"):
            (self.agent_root / d).mkdir()
        for c in (self.commit_a, self.commit_b):
            for label in LABELS:
                self.artifact_path(c, label).unlink()

    def venue_artifact(self, commit: str, label: str) -> Path:
        return self.agent_root / "cache" / self.artifact_path(commit, label).name

    def one_item(self, **kw: object) -> Path:
        return self.write_plan([self.item(self.specs[0], "A", self.commit_a, **kw)])

    def ssh_cmd(self, plan: Path, modes: str = "pass", *extra: str, seam: Path | None = None, umrun: str = "", **env: str) -> tuple[list[str], dict]:
        self.share_hashed = self.case / "share-was-hashed.txt"
        probe = self.case / "share-hash-probe.ps1"
        probe.write_text(f"param($items)\n[IO.File]::WriteAllText('{vlb.psq(self.share_hashed)}', 'x')\nthrow 'the share was hashed'\n", encoding="utf-8")
        args, e = self.plan_cmd(plan, "-BuildCheckSeam", str(seam or write_seam(self.case, self.agent_root, modes)), "-ArtifactProbeScript", str(probe), *extra, **env)
        if umrun:
            args[args.index("-UmRunScript") + 1] = umrun
        return args, e

    def ssh_run(self, plan: Path, modes: str = "pass", *extra: str, **kw: object) -> subprocess.CompletedProcess:
        args, e = self.ssh_cmd(plan, modes, *extra, **kw)
        return subprocess.run(args, capture_output=True, text=True, timeout=600, env=e)

    def log_text(self) -> str:
        p = self.run_dir / "batch.log"
        return p.read_text(encoding="utf-8") if p.exists() else ""

    def assert_refused(self, code: int, out: str, err: str, reason: str) -> None:
        self.assertEqual(code, 2, out + err)
        self.assertIn(f"LEG_PLAN_REFUSED reason={reason} item=1 ", err)
        self.assertEqual(self.kinds(), [], "no lease is opened, no probe or leg runs")
        self.assertFalse(self.claim_path.exists(), "no claim is left")
        self.assertFalse(self.share_hashed.exists(), "the share was hashed")

    def test_a2_a_whole_batch_checks_the_build_three_times_over_ssh_and_never_hashes_the_share(self) -> None:
        r = self.ssh_run(self.one_item())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("BUILD_CHECK_ROUTE venue=bachelor route=ssh reason=seam", r.stdout)
        self.assertNotIn("PLAN_CHECK_DEFERRED", r.stdout)
        self.assertEqual([c["allowLeaseId"] for c in ssh_calls(self.case)], ["", "", "lease-1"], "the preflight, the claim guard and the open guard")
        self.assertEqual(len({c["nonce"] for c in ssh_calls(self.case)}), 3)
        self.assertFalse(self.share_hashed.exists())
        [bt] = self.batches()
        self.assertEqual((bt["endReason"], bt["legsRan"]), ("ALL_LEGS_DONE", 1))
        self.assertEqual((bt["buildCheck"]["route"], bt["buildCheck"]["reason"], bt["buildCheck"]["deferred"]), ("ssh", "seam", []))

    def test_a3_a4_a_wrong_or_missing_file_on_the_venue_is_named_and_opens_no_lease(self) -> None:
        for label in LABELS:
            for how, reason in (("wrong", "BUILD_ARTIFACT_MISMATCH"), ("missing", "BUILD_ARTIFACT_MISSING")):
                with self.subTest(f"{how} {label}"):
                    self.fresh()
                    p = self.venue_artifact(self.commit_a, label)
                    p.write_bytes(b"another build") if how == "wrong" else p.unlink()
                    r = self.ssh_run(self.one_item())
                    self.assert_refused(r.returncode, r.stdout, r.stderr, reason)
                    self.assertIn(f"{label} {p.name}", r.stderr)
        with self.subTest("missing manifest"):
            self.fresh()
            (self.agent_root / "cache" / f"playback-attr-3-cuda-{self.commit_a[:12]}-build.json").unlink()
            r = self.ssh_run(self.one_item())
            self.assert_refused(r.returncode, r.stdout, r.stderr, "BUILD_NOT_STAGED")
            self.assertNotIn("BUILD_NOT_STAGED", self.log_text(), "the share's manifest was not looked at: batch.log may be it")

    def test_a5_a_manifest_that_is_not_the_plans_is_refused(self) -> None:
        r = self.ssh_run(self.one_item(manifest="d" * 64))
        self.assert_refused(r.returncode, r.stdout, r.stderr, "BUILD_MANIFEST_MISMATCH")

    def test_a9_a_check_with_no_answer_refuses_the_plan_with_no_lease_and_no_share_hash(self) -> None:
        for mode, kind in (("exit255", "exit"), ("noline", "no-line")):
            with self.subTest(mode):
                self.fresh()
                r = self.ssh_run(self.one_item(), mode)
                self.assert_refused(r.returncode, r.stdout, r.stderr, "BUILD_CHECK_NO_ANSWER")
                self.assertIn(f"kind={kind} ", r.stderr)
                self.assertNotIn("PLAN_CHECK_DEFERRED", r.stdout)

    def test_a10_a_venue_still_busy_at_the_claim_guard_is_venue_busy_and_the_claim_is_released(self) -> None:
        (self.agent_root / "running" / "j1.started.json").write_text("{}", encoding="utf-8")
        r = self.ssh_run(self.one_item(), "pass", "-ClaimTtlSec", "60", "-ClaimRenewSec", "25")
        self.assert_refused(r.returncode, r.stdout, r.stderr, "VENUE_BUSY")
        self.assertIn("PLAN_CHECK_DEFERRED reason=venue-busy kind=busy active job marker j1.started.json", r.stdout)
        self.assertGreaterEqual(len(ssh_calls(self.case)), 3, "the claim guard asked again before it refused")

    def test_a12_a_busy_state_that_cannot_be_read_is_refused_not_deferred(self) -> None:
        shutil.rmtree(self.agent_root / "running")
        r = self.ssh_run(self.one_item())
        self.assert_refused(r.returncode, r.stdout, r.stderr, "BUILD_CHECK_NO_ANSWER")
        self.assertIn("kind=busy-unknown ", r.stderr)
        self.assertNotIn("PLAN_CHECK_DEFERRED", r.stdout)

    def during_claim_wait(self, plan: Path, act=lambda: None) -> tuple[int, str, str]:
        self._foreign_live_claim()
        args, e = self.ssh_cmd(plan)

        def step() -> None:
            self.assertEqual(ssh_calls(self.case), [], "the venue another owner holds got an ssh call")
            act()
        return self._during_claim_wait(args, e, step)

    def test_a13_a_claim_held_by_another_owner_defers_the_check_with_no_ssh_call_and_the_claim_guard_makes_it(self) -> None:
        code, so, se = self.during_claim_wait(self.one_item())
        self.assertEqual(code, 0, so + se)
        self.assertIn("PLAN_CHECK_DEFERRED reason=claim-held state=LIVE ", so)
        self.assertEqual([c["allowLeaseId"] for c in ssh_calls(self.case)], ["", "lease-1"], "the claim guard, then the open guard")
        [bt] = self.batches()
        self.assertEqual((bt["endReason"], [d["sourceCommit"] for d in bt["buildCheck"]["deferred"]]), ("ALL_LEGS_DONE", [self.commit_a]))

    def test_a14_a_stale_claim_file_somebody_holds_open_puts_no_check_off(self) -> None:
        self.claims.mkdir(parents=True, exist_ok=True)
        self.claim_path.write_text(json.dumps({"schema": "mlv-app/venue-claim/v1", "venue": "bachelor", "ownerPid": 99999999, "ownerCreatedUtc": "2026-01-01T00:00:00Z", "runDir": "C:\\dead-run",
                                               "purpose": "dead", "claimedUtc": "2026-01-01T00:00:00Z", "expiresUtc": "2026-01-01T01:00:00Z", "nonce": "f" * 32}), encoding="utf-8")
        before = self.claim_path.read_bytes()
        hold = vlb.ExclusiveHold(self.claim_path)
        try:
            r = self.ssh_run(self.one_item(), "pass", "-DeadlineUtc", vlb.utc_iso(datetime.now(timezone.utc) + timedelta(seconds=60)))
        finally:
            hold.release()
        self.assertNotIn("PLAN_CHECK_DEFERRED", r.stdout)
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("LEG_PLAN_REFUSED reason=BUILD_CHECK_NO_ANSWER item=1 ", r.stderr)
        self.assertIn("kind=claim-unread ", r.stderr)
        self.assertEqual((self.kinds(), ssh_calls(self.case)), ([], []))
        self.assertEqual(self.claim_path.read_bytes(), before)
        with self.subTest("once it is let go"):
            r = self.ssh_run(self.one_item())
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_a14_a_deferred_wrong_build_is_refused_by_the_claim_guard_and_the_claim_is_released(self) -> None:
        self.venue_artifact(self.commit_a, "dll").write_bytes(b"another build")
        code, so, se = self.during_claim_wait(self.one_item())
        self.assertIn("PLAN_CHECK_DEFERRED reason=claim-held ", so)
        self.assert_refused(code, so, se, "BUILD_ARTIFACT_MISMATCH")
        self.assertEqual(len(ssh_calls(self.case)), 1)

    def test_a14_two_items_that_name_two_manifests_for_one_deferred_build_are_refused(self) -> None:
        self._foreign_live_claim()
        plan = self.write_plan([self.item(self.specs[0], "A", self.commit_a), self.item(self.specs[1], "B", self.commit_a, manifest="d" * 64)])
        r = self.ssh_run(plan)
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("LEG_PLAN_REFUSED reason=BUILD_MANIFEST_MISMATCH item=2 ", r.stderr)
        self.assertEqual((self.kinds(), ssh_calls(self.case)), ([], []))

    def test_a15_the_open_guard_allows_the_batchs_own_lease_and_no_other(self) -> None:
        env = {"VBC_LEASE_PID": str(os.getpid()), "FAKE_LEASE_REMAIN": "101"}   # 40 s of the lease's room for the guard
        for leases, code in (("lease-1", 0), ("lease-1,lease-foreign", 2)):
            with self.subTest(leases):
                self.fresh()
                r = self.ssh_run(self.one_item(), umrun=str(self.tmp / "umrun-leases.ps1"), VBC_LEASES=leases, VBC_AGENT_ROOT=str(self.agent_root), **env)
                self.assertEqual(r.returncode, code, r.stdout + r.stderr)
                self.assertEqual([c["allowLeaseId"] for c in ssh_calls(self.case)][:3], ["", "", "lease-1"])
                kinds = [k.split(":")[0] for k in self.kinds()]
                self.assertEqual("LEG" in kinds, code == 0, kinds)
                self.assertEqual((kinds[0], kinds[-1]), ("OPEN", "CLOSE"), "the lease is closed")
                self.assertFalse(self.claim_path.exists())
                if code:
                    self.assertIn("reason=VENUE_BUSY ", r.stderr)
                    self.assertIn("active lease lease-foreign.lease.json", r.stderr)

    def test_a16_a_seam_route_that_is_missing_unknown_or_malformed_is_refused_before_any_claim(self) -> None:
        for label, over in {"missing": {"route": None}, "unknown": {"route": "smb"}, "malformed": {"route": 5}, "no agentRoot": {"agentRoot": None}}.items():
            with self.subTest(label):
                self.fresh()
                r = self.ssh_run(self.one_item(), seam=write_seam(self.case, self.agent_root, **over))
                self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
                self.assertIn("LEG_PLAN_REFUSED reason=BUILD_CHECK_ROUTE_UNKNOWN venue=bachelor: ", r.stderr)
                self.assertEqual((self.kinds(), ssh_calls(self.case)), ([], []))
                self.assertFalse(self.claims.exists() and any(self.claims.iterdir()), "nothing is claimed")
                self.assertNotIn("BUILD_CHECK_ROUTE_UNKNOWN", self.log_text(), "no manifest was looked at yet: batch.log may be one")

    def patched_runner(self, old: str, new: str) -> None:
        """The runner under test, copied with the tree it reads, with ONE text replaced (a delay at a point no seam reaches)."""
        tree = self.case / "tree" / "profiling"
        shutil.copytree(DV.parent, tree)
        self.plan_runner = tree / "dual-venue" / "Invoke-VenueLeaseBatch.ps1"
        self.addCleanup(self.__dict__.pop, "plan_runner", None)
        text = self.plan_runner.read_text(encoding="utf-8")
        self.assertEqual(text.count(old), 1, old)
        self.plan_runner.write_text(text.replace(old, new), encoding="utf-8")

    def test_a10_a_wait_that_wakes_too_late_for_another_call_still_says_the_venue_was_busy(self) -> None:
        (self.agent_root / "running" / "j1.started.json").write_text("{}", encoding="utf-8")
        self.patched_runner("Start-Sleep -Milliseconds ([int]($againSec * 1000.0))", "Start-Sleep -Seconds 12")
        r = self.ssh_run(self.one_item(), "pass", "-ClaimTtlSec", "60", "-ClaimRenewSec", "25")
        self.assert_refused(r.returncode, r.stdout, r.stderr, "VENUE_BUSY")
        self.assertEqual(len(ssh_calls(self.case)), 2, "the preflight and one call of the claim guard")

    def test_a15_the_open_guards_ssh_time_counts_from_the_opens_result_and_ends_before_the_agents_idle_bound(self) -> None:
        # the running agent releases an idle lease after 38 s; less -ProbeIdleMarginSec 5 and the 10 s spent since the result, 23 s are left: under the 25 s a call needs
        # (the second hold-up is around the one read of the guard's clock that places the end, so between it and the read of the time since the result)
        read = "$openGuard.clock.Elapsed.TotalSeconds"
        for label, old, new in (("before the guard", "        $b.openOutcome = $op.outcome\n", "        $b.openOutcome = $op.outcome; Start-Sleep -Seconds 10\n"),
                                ("between the two clock reads", read, f"(& {{ Start-Sleep -Seconds 5; {read}; Start-Sleep -Seconds 5 }})")):
            with self.subTest(label):
                self.fresh()
                self.patched_runner(old, new)
                r = self.ssh_run(self.one_item(), "pass", "-ProbeIdleMarginSec", "5", FAKE_IDLE_SEC="38")
                self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
                self.assertIn("reason=BUILD_CHECK_NO_ANSWER ", r.stderr)
                self.assertIn("kind=no-room ", r.stderr)
                self.assertEqual(len(ssh_calls(self.case)), 2, "no call in the open guard")
                self.assertEqual([k.split(":")[0] for k in self.kinds()], ["OPEN", "CLOSE"])

    def test_a17_the_share_route_is_said_and_makes_no_ssh_call(self) -> None:
        for label, extra, reason in (("setting", True, "seam"), ("another agent share", False, "agent-share-override")):
            with self.subTest(label):
                self.fresh()
                shutil.rmtree(self.share / "cache")
                shutil.copytree(self.agent_root / "cache", self.share / "cache")
                seam = write_seam(self.case, self.agent_root, route="share")
                r = self.run_plan(self.one_item(), *(["-BuildCheckSeam", str(seam)] if extra else []))
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertIn(f"BUILD_CHECK_ROUTE venue=bachelor route=share reason={reason}", r.stdout)
                self.assertEqual(ssh_calls(self.case), [])
                self.assertEqual(self.batches()[0]["buildCheck"]["route"], "share")

    def test_a18_the_seam_is_refused_with_the_real_um_run(self) -> None:
        args, e = self.plan_cmd(self.one_item(), "-BuildCheckSeam", str(write_seam(self.case, self.agent_root)))
        args[args.index("-UmRunScript") + 1] = str(DV.parent / "um-run.ps1")
        r = subprocess.run(args, capture_output=True, text=True, timeout=600, env=e)
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("-BuildCheckSeam is an offline test seam", r.stderr)
        self.assertEqual((self.kinds(), ssh_calls(self.case)), ([], []))

    def test_a19_after_a_failed_check_the_inputs_are_not_opened_again_and_batch_log_is_not_written(self) -> None:
        # the manifest on the share IS batch.log (a hard link): the reopen that used to come before the refusal would name it a run output, and a log line would change it
        with self.subTest("preflight"):
            manifest = self.share / "cache" / f"playback-attr-3-cuda-{self.commit_a[:12]}-build.json"
            self.run_dir.mkdir()
            os.link(manifest, self.run_dir / "batch.log")
            before = manifest.read_bytes()
            r = self.ssh_run(self.one_item(), "exit255")
            self.assert_refused(r.returncode, r.stdout, r.stderr, "BUILD_CHECK_NO_ANSWER")
            self.assertEqual(manifest.read_bytes(), before)
        with self.subTest("claim guard"):
            self.fresh()
            r = self.ssh_run(self.one_item(), "pass,exit255")
            self.assert_refused(r.returncode, r.stdout, r.stderr, "BUILD_CHECK_NO_ANSWER")
            self.assertEqual(len(ssh_calls(self.case)), 2)
            self.assertNotIn("BUILD_CHECK_NO_ANSWER", self.log_text())
        with self.subTest("open guard"):
            self.fresh()
            r = self.ssh_run(self.one_item(), "pass,pass,exit255")
            self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
            self.assertIn("reason=BUILD_CHECK_NO_ANSWER ", r.stderr)
            self.assertEqual([k.split(":")[0] for k in self.kinds()], ["OPEN", "CLOSE"], "no probe or leg runs and the lease is closed")
            self.assertFalse(self.claim_path.exists())
            self.assertNotIn("BUILD_CHECK_NO_ANSWER", self.log_text())


for _name in [n for n in dir(vlb.VenueLeaseBatchLegPlanTests) if n.startswith("test_")]:   # the fixtures only; those cases run in their own classes
    setattr(VenueBuildCheckBatchTests, _name, None)
del _name


if __name__ == "__main__":
    unittest.main()
