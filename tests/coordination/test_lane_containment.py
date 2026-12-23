import hashlib, importlib.util, json, os, re, shutil, subprocess, sys, threading, time, warnings
from datetime import datetime, timezone
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CANDIDATE = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"
DOC = ROOT / "docs" / "lane-containment.md"
pytestmark = pytest.mark.skipif(sys.platform != "win32", reason="Windows Job Object contract")
PWSH = "pwsh.exe"

# CI-FLAKE-LANE-CONTAINMENT-PROBE-TIMEOUT-1: the helper probes below each start a COLD `pwsh -NoProfile` just to
# read or end one process, and a fixed 5 s bound there is a pwsh cold-start race, not a property under test
# (merge_group run 37852625704, #323: subprocess.TimeoutExpired in identity() on windows shard 8/8, 1 failed / 616
# passed). The bound is generous because a healthy probe returns in well under a second -- it only ever binds on a
# loaded host -- and matches the 30 s per-run allowance the #316 startup-budget fixtures give a cold pwsh.
PWSH_PROBE_TIMEOUT_SEC = 30

# CI-FLAKE-LANE-CONTAINMENT-READ-ONLY-ARGV-TIMEOUT-1: every test that runs a fixture Invoke-Lane.ps1 used a bare 20 s
# bound. The FIRST test of the file (test_read_only_argv_json_stdin_and_tool_denial) pays the runner's cold costs --
# first pwsh launch, Defender scanning pwsh/csc/the C# Add-Type of the Job Object type, cold file cache -- and
# raised subprocess.TimeoutExpired on hosted windows runs twice (#555 on 2026-10-21: 1 failed / 166 passed in 509 s;
# #575 head a8a96404, run 39806467571: 1 failed / 166 passed in 511.58 s). Every other test in those runs passed
# on the same 20 s, at ~3.1 s average per test (511.58 s / 167), so the bound is a first-launch race, not a property
# under test. 60 s is twice the 30 s -TimeoutSec the fixture hands the lane itself, ~20x the hosted average and ~6x
# the slowest local run measured on a busy host (10.3 s); it only ever binds on a stalled launch. It applies to every
# prepare()-built Invoke-Lane run that used a 10-30 s bound; runs sized for a hold, a delay or a lane timeout keep
# their own larger bound. A timeout still FAILS the test (run_lane re-raises as AssertionError naming the command and
# the budget); it is never swallowed, skipped or retried.
LANE_RUN_TIMEOUT_SEC = 60


def run_lane(cmd, env, timeout=None, **kwargs):
    budget = LANE_RUN_TIMEOUT_SEC if timeout is None else timeout
    try:
        return subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=budget, **kwargs)
    except subprocess.TimeoutExpired as exc:
        raise AssertionError(
            f"lane run exceeded its {budget} s budget (LANE_RUN_TIMEOUT_SEC): {subprocess.list2cmdline([str(c) for c in cmd])}"
        ) from exc

# LANE-MODEL-CURRENCY-SOL-6-2-1 r11 (r10 verdict, sol): fixture cleanup must end only the process the fixture started. A bare
# `taskkill /F /PID <number read from a file>` kills whatever Windows has since given that number to, when the fixture child exited and
# the pid was reused before the finally block ran. A process that cannot be read (gone, or no access) is never killed blind.
# r19 (sol r18): the process is identified by its recorded creation time, compared exactly (stop_exact), never by a file's write time.
# The write-time predicate below ends no process any more. It stays only for its own r17 row, whose removal the assertion-count hook (NA-6) refused in
# r19; the hub decides about that row, and the two go together.
_PID_REUSE_SLACK_NS = 15_625_000


def _pid_file_names_process(created_ns, written_ns):
    """True when `created_ns` is at or before `written_ns`, within one clock tick (both Unix ns). Not used by any fixture cleanup."""
    return created_ns <= written_ns + _PID_REUSE_SLACK_NS


def _end_pinned_process(pid, accept, tree=False):
    """End `pid` only when accept(creation time as Unix ns) is True, reading that time and ending the process on ONE open handle.

    r12 (F8-siblings): Windows never gives a pid to a new process while any handle to the old one is open, so holding the handle from the
    identity read to the kill leaves no window in which the number can be reused. Never kills blind: a process that cannot be opened, whose
    times cannot be read, or that has already exited is left alone. True when the kill was issued and the process had not exited."""
    import ctypes
    from ctypes import wintypes
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.OpenProcess.restype = wintypes.HANDLE
    k.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    k.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(wintypes.FILETIME)] * 4
    k.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
    k.CloseHandle.argtypes = [wintypes.HANDLE]
    try:
        pid = int(pid)
    except (TypeError, ValueError):
        return False
    if pid <= 0:
        return False
    handle = k.OpenProcess(0x1000 | 0x0001, False, pid)   # PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE
    if not handle:
        return False
    try:
        created, exited, kernel, user = (wintypes.FILETIME() for _ in range(4))
        if not k.GetProcessTimes(handle, ctypes.byref(created), ctypes.byref(exited), ctypes.byref(kernel), ctypes.byref(user)):
            return False
        if exited.dwHighDateTime or exited.dwLowDateTime:
            return False   # already exited (a handle held elsewhere keeps the object readable): nothing left to end
        filetime = (created.dwHighDateTime << 32) | created.dwLowDateTime
        if not accept((filetime - 116444736000000000) * 100):
            return False
        if tree:
            # taskkill resolves the number while this handle is still open, so the number still names the process accepted above.
            # r16 (sol r15 hardening): the result is the taskkill's own exit status, never an assumed success.
            return subprocess.run(["taskkill", "/F", "/T", "/PID", str(pid)], capture_output=True, check=False).returncode == 0
        return bool(k.TerminateProcess(handle, 1))
    finally:
        k.CloseHandle(handle)


_UTC_O_TEXT = re.compile(r"(\d{4})-(\d\d)-(\d\d)T(\d\d):(\d\d):(\d\d)(?:\.(\d{1,7}))?Z")


def _created_ns_from_utc_text(text):
    """A .NET round-trip ('o') UTC time, as identity() and the receipts write it, as Unix ns at its 100 ns precision; None otherwise."""
    import calendar
    m = _UTC_O_TEXT.fullmatch(text) if isinstance(text, str) else None
    if m is None:
        return None
    try:
        # r16 (sol r15 hardening): datetime refuses what calendar.timegm silently rolls over (month 13 raised, 2026-02-30 became March 2).
        datetime(*(int(m.group(i)) for i in range(1, 7)))
    except ValueError:
        return None
    seconds = calendar.timegm(tuple(int(m.group(i)) for i in range(1, 7)))
    return seconds * 1_000_000_000 + int((m.group(7) or "").ljust(7, "0")) * 100


def _kill_fixture_pid(pid_file, tree=False):
    """stop_exact on the {pid, createdUtc} record a fixture process wrote when it started. True when a kill was sent."""
    try:
        text = Path(pid_file).read_text(encoding="utf-8-sig")
    except FileNotFoundError:
        return False   # that fixture process never started
    try:
        item = json.loads(text)
    except ValueError:
        item = None
    return stop_exact(item if isinstance(item, dict) else {"pid": text.strip(), "createdUtc": None}, tree=tree)


# PR #105 round 4: Invoke-Lane.ps1 classifies containment.ownerAbsentReason into a
# CLOSED set of fixed tokens, chosen by WHERE a failure happened rather than by what
# its raw exception message said -- free text is not admissible evidence about a
# safety property. This test file cannot import a .ps1 file, so the tokens are
# pinned here as literals; keep them in sync BY HAND with Invoke-Lane.ps1's own
# $OWNER_ABSENT_* constants (declared beside $hostStarted, ~line 337-346).
NO_HOST_TOKENS = {"launch-budget-exhausted", "start-threw"}
POST_START_UNRECORDED = "post-start-unrecorded"

# PR #105 final: containment.ownerKillOutcome tokens, same hand-duplication problem
# as NO_HOST_TOKENS above -- kept in sync BY HAND with Invoke-Lane.ps1's own
# $OWNER_KILL_OUTCOME_* constants (declared beside $ownerKillAttempted, ~line 365-372).
# The cross-family review that added kill-wait-timeout noted this duplication drifts
# silently unless something pins the full set; test_kill_outcome_token_set_matches_
# producer_constants below asserts this literal against the source directly instead
# of trusting the hand-copy.
KILL_OUTCOME_TOKENS = {"already-exited", "killed", "kill-wait-timeout", "kill-threw"}

# LANE-NO-BACKGROUND-END-TURN-1: the deny list now blocks every tool that hands a
# headless lane a callback it has no later turn to receive, on top of the pre-existing
# nested-agent-fanout denial. Kept as one named constant instead of a literal per
# assertion site so this file has exactly one place to update if the list changes.
# Round 3 (fable minor 1): Workflow (background-orchestrated fan-out) and TaskCreate (the
# same background-promise shape as ScheduleWakeup/CronCreate) joined the list.
DISALLOWED_TOOLS_TOKEN = "Agent,Task,Monitor,ScheduleWakeup,CronCreate,CronDelete,RemoteTrigger,Workflow,TaskCreate"

_NUMBER_WORDS = {1: "one", 2: "two", 3: "three", 4: "four", 5: "five", 6: "six",
                 7: "seven", 8: "eight", 9: "nine", 10: "ten", 11: "eleven", 12: "twelve"}


def assert_owner_absence_is_legitimate(containment, context):
    # The one place round-3, round-4, and round-5 tests all funnel through. Since
    # PR #105 round 5, a POST_START_UNRECORDED receipt carries a NON-NULL ownerPid
    # (captured on its own non-throwing line before the construction that failed),
    # so ownerPid presence/absence no longer distinguishes the states -- only
    # ownerAbsentReason does. See Invoke-Lane.ps1's catch block (~line 679-711, and
    # the pre-assignment kill block around ~line 674-696) for the producer side.
    assert containment is not None, f"ambiguous containment receipt: containment itself is None: {context}"
    reason = containment.get("ownerAbsentReason")
    if reason in NO_HOST_TOKENS:
        assert containment.get("ownerPid") is None, (
            f"a no-host token must never carry a pid -- no host ever existed: {context}"
        )
        return  # legitimate: no host was ever created
    pytest.fail(f"ambiguous or unrecognised containment receipt: ownerAbsentReason is {reason!r}, which is "
                f"not one of the closed-set no-host tokens {NO_HOST_TOKENS!r} -- either it is "
                f"{POST_START_UNRECORDED!r} (a host EXISTED; its pid is recorded so the orphan is never "
                f"invisible, but the receipt is still ambiguous and must never be treated as a legitimate "
                f"absence) or it is unrecognised entirely: {context}")


def wait_json(path, pred=lambda x: True, seconds=12, encoding="utf-8"):
    # Polls for a PARSEABLE document: a file another process is still writing reads as empty or
    # partial (JSONDecodeError at char 0), and that is "not yet", not a failure -- the deadline still is.
    end=time.monotonic()+seconds; last=None
    while time.monotonic()<end:
        try:
            last=json.loads(path.read_text(encoding=encoding))
            if pred(last): return last
        except (FileNotFoundError,PermissionError,json.JSONDecodeError): pass
        time.sleep(.05)
    raise AssertionError(f"timeout {path}: {last!r}")


def identity(pid):
    # 1 s -TimeoutSec deadline race (evidence 2026-09-09): the fallback receipt
    # built in Invoke-Lane.ps1's catch block can carry containment.ownerPid=None
    # when the deadline fires before a contained host was ever started. There is
    # no process to look up in that case, so return None instead of int(None).
    if pid is None: return None
    q=f"$p=Get-Process -Id {int(pid)} -ErrorAction SilentlyContinue;if($null-eq $p){{exit 3}};$p.StartTime.ToUniversalTime().ToString('o')"
    try:
        r=subprocess.run([PWSH,"-NoProfile","-NonInteractive","-Command",q],text=True,capture_output=True,timeout=PWSH_PROBE_TIMEOUT_SEC)
    except subprocess.TimeoutExpired:
        # Never read a timed-out probe as "process absent": that would silently pass wait_absent / stop_exact.
        pytest.fail(f"StartTime probe for pid {int(pid)} did not answer within {PWSH_PROBE_TIMEOUT_SEC} s "
                    "(cold pwsh start); the process identity is UNKNOWN, not absent")
    return r.stdout.strip() if r.returncode==0 else None


def wait_absent(item, seconds=10):
    end=time.monotonic()+seconds
    while time.monotonic()<end:
        if identity(item["pid"]) != item["createdUtc"]: return
        time.sleep(.05)
    raise AssertionError(f"still alive: {item}")


def stop_exact(item, tree=False):
    # r12 (F8-siblings): the identity read and the kill share one pinned handle (_end_pinned_process); an unreadable createdUtc kills nothing.
    if item.get("pid") is None:
        return False
    expected = _created_ns_from_utc_text(item.get("createdUtc"))
    if expected is None:
        warnings.warn(f"fixture process {item['pid']!r} NOT TERMINATED: no recorded creation time ({item.get('createdUtc')!r})")
        return False
    return _end_pinned_process(item["pid"], lambda created: created == expected, tree=tree)


@pytest.fixture
def fixture_tree(tmp_path):
    grand=tmp_path/"grand.ps1"; child=tmp_path/"child.ps1"; shim=tmp_path/"fake-claude.cmd"
    # State files (child.json / grand.json) appear only once COMPLETE: temp + move. Set-Content creates the file EMPTY before its first byte, so a reader -- or a lane timeout that kills the writer in that window -- saw a zero-length file (CI-FLAKE-LANE-CONTAINMENT-OWNER-LOSS-MOVE-1: JSONDecodeError at char 0).
    # MLV_FIXTURE_GRAND_START_DELAY_MS (test-only, unset = no-op) stands in for a loaded host's slow pwsh cold start.
    grand.write_text("if($env:MLV_FIXTURE_GRAND_START_DELAY_MS){Start-Sleep -Milliseconds ([int]$env:MLV_FIXTURE_GRAND_START_DELAY_MS)};$me=Get-Process -Id $PID;$t=$env:MLV_FIXTURE_GRAND+'.tmp';@{pid=$PID;createdUtc=$me.StartTime.ToUniversalTime().ToString('o')}|ConvertTo-Json|Set-Content -Encoding utf8NoBOM $t;Move-Item -LiteralPath $t -Destination $env:MLV_FIXTURE_GRAND;Start-Sleep -Seconds 60\n",encoding="ascii")
    child.write_text(r'''$ErrorActionPreference='Stop'
# CODEX-KEY-MCP-ESCAPE-1: answers the launcher's pre-launch `codex mcp list --json` probe and
# exits BEFORE the child.json/args.json writes below, so it never stands in for the lane itself.
# MLV_FIXTURE_MCP_LIST_OUTPUT / MLV_FIXTURE_MCP_LIST_EXIT (test-only, unset = a readable 2-server list).
if($args.Count -ge 2 -and $args[0] -eq 'mcp' -and $args[1] -eq 'list'){
  $args|ConvertTo-Json|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_MCP_ARGS
  if($env:MLV_FIXTURE_MCP_LIST_OUTPUT){[Console]::Out.Write((Get-Content -LiteralPath $env:MLV_FIXTURE_MCP_LIST_OUTPUT -Raw))}
  else{[Console]::Out.Write('[{"name":"agent_bridge","enabled":true},{"name":"node_repl","enabled":true}]')}
  # MCP-LIST-STREAM-BOUND-1: MLV_FIXTURE_MCP_LIST_HOLD_PIPE_SECONDS (test-only, unset = no-op) leaves a
  # descendant that inherited the redirected stdout/stderr alive for that long AFTER this process exits.
  if($env:MLV_FIXTURE_MCP_LIST_HOLD_PIPE_SECONDS){
    $hp=[System.Diagnostics.ProcessStartInfo]::new([Environment]::ProcessPath); $hp.UseShellExecute=$false
    foreach($x in @('-NoProfile','-NonInteractive','-Command',"@{pid=`$PID;createdUtc=(Get-Process -Id `$PID).StartTime.ToUniversalTime().ToString('o')}|ConvertTo-Json|Set-Content -LiteralPath '$env:MLV_FIXTURE_MCP_HOLD_PID.tmp'; Move-Item -LiteralPath '$env:MLV_FIXTURE_MCP_HOLD_PID.tmp' -Destination '$env:MLV_FIXTURE_MCP_HOLD_PID'; Start-Sleep -Seconds $env:MLV_FIXTURE_MCP_LIST_HOLD_PIPE_SECONDS")){[void]$hp.ArgumentList.Add($x)}
    [void][System.Diagnostics.Process]::Start($hp)
    $end=(Get-Date).AddSeconds(30); while(-not (Test-Path -LiteralPath $env:MLV_FIXTURE_MCP_HOLD_PID) -and (Get-Date) -lt $end){Start-Sleep -Milliseconds 100}
  }
  exit ([int]$env:MLV_FIXTURE_MCP_LIST_EXIT)
}
# CODEX-KEY-PRIVATE-PIN-1: answers the launcher's `codex --version` stamp the same way (version
# from MLV_FIXTURE_CODEX_VERSION, unset = 0.0.0-fixture) and exits before any lane-side write.
if($args.Count -ge 1 -and $args[0] -eq '--version'){
  # VISUAL-JUDGE-TERRA-LANE-1 r14 (test-only, unset = no-op): a version probe that fails.
  if($env:MLV_FIXTURE_CODEX_VERSION_EXIT){exit ([int]$env:MLV_FIXTURE_CODEX_VERSION_EXIT)}
  $v=if($env:MLV_FIXTURE_CODEX_VERSION){$env:MLV_FIXTURE_CODEX_VERSION}else{'0.0.0-fixture'}
  [Console]::Out.Write("codex-cli $v`n")
  exit 0
}
$me=Get-Process -Id $PID
$t=$env:MLV_FIXTURE_CHILD+'.tmp';@{pid=$PID;createdUtc=$me.StartTime.ToUniversalTime().ToString('o')}|ConvertTo-Json|Set-Content -Encoding utf8NoBOM $t;Move-Item -LiteralPath $t -Destination $env:MLV_FIXTURE_CHILD
$args|ConvertTo-Json|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_ARGS
# VISUAL-JUDGE-TERRA-LANE-1 r3 (env-gated, unset = no-op): record the sha256 + length of every file passed as `-i <file>` AT LAUNCH, i.e. the
# bytes codex would consume, so a test can compare them with the receipt and with a source mutated after the snapshot.
if($env:MLV_FIXTURE_IMAGE_BYTES){
  $seen=@(); for($i=0;$i -lt $args.Count-1;$i++){ if($args[$i] -eq '-i'){ $f=[string]$args[$i+1]; $seen+=[ordered]@{path=$f;sha256=(Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash.ToLowerInvariant();bytes=(Get-Item -LiteralPath $f -Force).Length} } }
  ConvertTo-Json -InputObject @($seen) -Depth 4|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_IMAGE_BYTES
}
$env:CLAUDE_CODE_EFFORT_LEVEL|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_EFFORT
$env:CLAUDE_CODE_DISABLE_BACKGROUND_TASKS|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_BGTASKS
# LANE-PROMPT-ENV-DIRECT-DISPATCH-1: records the MLV_LANE_PROMPT the hook's NA-4 would read in this child (env-gated; no other test reads it).
if($env:MLV_FIXTURE_LANEPROMPT){[string]$env:MLV_LANE_PROMPT|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_LANEPROMPT}
# LANE-NO-BACKGROUND-END-TURN-1 round 2: simulate a lane that edits a tracked file WITHOUT
# committing (env-gated no-op for every other test).
if($env:MLV_FIXTURE_DIRTY_TRACKED_PATH){
  'lane-edit-uncommitted'|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_DIRTY_TRACKED_PATH
}
# Round 3 (sol minor / fable minor 2): simulate a lane that FURTHER edits a tracked file the
# test already dirtied BEFORE launch, without ever staging or committing either edit -- the
# porcelain status line for this path (' M path') is identical before and after, so only a
# content-identity comparison can see the lane's own edit landed on top of the pre-existing one.
if($env:MLV_FIXTURE_FURTHER_EDIT_TRACKED_PATH){
  'lane-further-edit-uncommitted'|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_FURTHER_EDIT_TRACKED_PATH
}
# Round 5 (sol minor 2, required case): further-edit a BINARY tracked file (contains a NUL byte,
# so git renders `git diff HEAD -- path` as the fixed text "Binary files a/path and b/path
# differ" no matter what the actual bytes are) with DIFFERENT bytes than whatever pre-dirtied it.
# A content-identity check built on a hash of that diff TEXT cannot see this edit at all -- the
# rendered text is identical regardless of which binary bytes are on disk. A check built on
# `git hash-object` of the working-tree bytes themselves can.
if($env:MLV_FIXTURE_FURTHER_EDIT_BINARY_TRACKED_PATH){
  [byte[]]$bytes=@(0x00,0x11,0x22,0x33,0x44,0x55,0xEE,0xFF)
  [IO.File]::WriteAllBytes($env:MLV_FIXTURE_FURTHER_EDIT_BINARY_TRACKED_PATH,$bytes)
}
# Simulate a lane that commits its edit (HEAD moves) and then leaves a further,
# still-uncommitted edit behind on top of that commit.
if($env:MLV_FIXTURE_COMMIT_TRACKED_PATH){
  $repoDir=Split-Path $env:MLV_FIXTURE_COMMIT_TRACKED_PATH -Parent
  'lane-edit-committed'|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_COMMIT_TRACKED_PATH
  git -C $repoDir add -A | Out-Null
  git -C $repoDir commit -q -m 'fixture lane commit' | Out-Null
  'leftover-dirty-after-commit'|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_COMMIT_TRACKED_PATH
}
# Round 8 (sol minor): simulate a lane that reaches out via its own Bash/Write grant and
# rewrites, or deletes, the per-run hook copy AFTER the launch self-test already proved it
# denies -- the exact tamper shape the post-run re-hash check exists to catch. The copy's path
# is not passed to this fixture directly (env-gated, like the other MLV_FIXTURE_* blocks), so
# it is located the same way the test itself locates it: the one *.lane-no-background.py file
# reserved beside the receipt in the run dir.
if($env:MLV_FIXTURE_TAMPER_HOOK_COPY){
  $hookCopy=Get-ChildItem -Path (Join-Path $env:MLV_BOARD_ROOT 'run') -Filter '*.lane-no-background.py' | Select-Object -First 1
  if($env:MLV_FIXTURE_TAMPER_HOOK_COPY -eq 'modify'){
    '# tampered'|Set-Content -Encoding utf8NoBOM $hookCopy.FullName
  } elseif($env:MLV_FIXTURE_TAMPER_HOOK_COPY -eq 'delete'){
    Remove-Item -LiteralPath $hookCopy.FullName -Force
  }
}
# Round 14 (sol major, r13): the mirror-image simulation for the INTERPRETER -- a lane that
# reaches out via its own Bash/Write grant and rewrites, or deletes, the resolved interpreter
# executable AFTER the launch self-test already proved it denies through that exact file. The
# launcher's self-test already exited (and released any handle) long before this fake provider
# process ever starts, so this is a plain file rewrite/delete, exactly like the hook-copy block
# above. The path is read from $env:MLV_LANE_PYTHON_EXE -- the same override this fixture's
# harness already sets to a disposable interpreter copy for these tests, never the real one.
if($env:MLV_FIXTURE_TAMPER_INTERPRETER){
  $interpreterPath=$env:MLV_LANE_PYTHON_EXE
  if($env:MLV_FIXTURE_TAMPER_INTERPRETER -eq 'modify'){
    [IO.File]::WriteAllBytes($interpreterPath,[Text.Encoding]::ASCII.GetBytes('tampered'))
  } elseif($env:MLV_FIXTURE_TAMPER_INTERPRETER -eq 'delete'){
    Remove-Item -LiteralPath $interpreterPath -Force
  }
}
if($env:MLV_FIXTURE_MODE -ne 'normal'){
  $g=Start-Process pwsh.exe -ArgumentList @('-NoProfile','-NonInteractive','-File',$env:MLV_FIXTURE_GRAND_SCRIPT) -WindowStyle Hidden -PassThru
  while(-not(Test-Path $env:MLV_FIXTURE_GRAND)){Start-Sleep -Milliseconds 20}
}
$text=[Console]::In.ReadToEnd()
$text|Set-Content -Encoding utf8NoBOM $env:MLV_FIXTURE_PROMPT
if($env:MLV_FIXTURE_MODE -ne 'normal'){Start-Sleep -Seconds 60}
# LANE-RUNNER-IDLE-AFTER-CHILD-EXIT-1: MLV_FIXTURE_HOLD_PIPE_SECONDS (test-only, unset = no-op) leaves a
# descendant that inherited this child's redirected stdout/stderr alive for that long AFTER this process exits.
if($env:MLV_FIXTURE_HOLD_PIPE_SECONDS){
  $hp=[System.Diagnostics.ProcessStartInfo]::new([Environment]::ProcessPath); $hp.UseShellExecute=$false
  foreach($x in @('-NoProfile','-NonInteractive','-Command',"@{pid=`$PID;createdUtc=(Get-Process -Id `$PID).StartTime.ToUniversalTime().ToString('o')}|ConvertTo-Json|Set-Content -LiteralPath '$env:MLV_FIXTURE_HOLD_PID.tmp'; Move-Item -LiteralPath '$env:MLV_FIXTURE_HOLD_PID.tmp' -Destination '$env:MLV_FIXTURE_HOLD_PID'; Start-Sleep -Seconds $env:MLV_FIXTURE_HOLD_PIPE_SECONDS")){[void]$hp.ArgumentList.Add($x)}
  [void][System.Diagnostics.Process]::Start($hp)
  $end=(Get-Date).AddSeconds(30); while(-not (Test-Path -LiteralPath $env:MLV_FIXTURE_HOLD_PID) -and (Get-Date) -lt $end){Start-Sleep -Milliseconds 100}
}
# VISUAL-JUDGE-TERRA-LANE-1 r13 (Dot B2; test-only, unset = no-op): MLV_FIXTURE_READER_SCRIPT leaves a descendant, handed the -i snapshot path, alive AFTER this process exits.
if($env:MLV_FIXTURE_READER_SCRIPT){
  $snap=$null; for($i=0;$i -lt $args.Count-1;$i++){ if($args[$i] -eq '-i'){ $snap=[string]$args[$i+1] } }
  $hp=[System.Diagnostics.ProcessStartInfo]::new([Environment]::ProcessPath); $hp.UseShellExecute=$false
  foreach($x in @('-NoProfile','-NonInteractive','-File',$env:MLV_FIXTURE_READER_SCRIPT,$snap)){[void]$hp.ArgumentList.Add($x)}
  [void][System.Diagnostics.Process]::Start($hp)
  $end=(Get-Date).AddSeconds(30); while(-not (Test-Path -LiteralPath $env:MLV_FIXTURE_READER_PID) -and (Get-Date) -lt $end){Start-Sleep -Milliseconds 100}
}
# LANE-MODEL-CURRENCY-1: lets a test substitute the child's own JSON result (e.g. to add a
# modelUsage block) without touching the fixed default every other test still relies on.
if($env:MLV_FIXTURE_RESULT_JSON){
  [Console]::Out.Write((Get-Content -LiteralPath $env:MLV_FIXTURE_RESULT_JSON -Raw))
} else {
[Console]::Out.Write('{"type":"result","subtype":"success","is_error":false,"terminal_reason":"completed","result":"fixture-result","total_cost_usd":0,"num_turns":1}')
}
# CODEX-UNELEVATED-OVERRIDE-ACK-1: MLV_FIXTURE_STDERR (test-only, unset = 'fixture-err') substitutes
# the child's stderr, e.g. with codex's own "ignoring ... unrecognized configuration setting" block.
if($env:MLV_FIXTURE_STDERR){[Console]::Error.Write((Get-Content -LiteralPath $env:MLV_FIXTURE_STDERR -Raw))}
else{[Console]::Error.Write('fixture-err')}
exit 0
''',encoding="ascii")
    shim.write_text(f'@echo off\r\n"{PWSH}" -NoProfile -NonInteractive -File "{child}" %*\r\n',encoding="ascii")
    yield {"root":tmp_path,"shim":shim,"child":child,"grand":grand}
    for name in ("child.json","grand.json"):
        p=tmp_path/name
        if p.exists():
            try: stop_exact(json.loads(p.read_text(encoding="utf-8-sig")))
            except Exception: pass


def prepare(tree, mode, assignment_failure=False, editing=False, allowed_tools="", lane="sonnet", mutation=None, allow_bulk_reads=False, result_json=None):
    root=tree["root"]; script=root/"Invoke-Lane.ps1"
    text=CANDIDATE.read_text(encoding="utf-8")
    text=text.replace("$CLAUDE_EXE = Join-Path $env:APPDATA 'npm\\claude.cmd'", "$CLAUDE_EXE = '"+str(tree['shim']).replace("'","''")+"'")
    text=text.replace("$CODEX_EXE  = Join-Path $env:APPDATA 'npm\\codex.cmd'", "$CODEX_EXE = '"+str(tree['shim']).replace("'","''")+"'")
    if assignment_failure:
        text=text.replace("[MlvLaneJob]::AssignOrThrow($jobHandle, $proc.Handle)", "throw [ComponentModel.Win32Exception]::new(5, 'fixture-assignment-failure')")
    if mutation: text=mutation(text)
    script.write_text(text,encoding="utf-8")
    (root/"lane-provider-refusal.ps1").write_bytes((ROOT/"tools"/"coordination"/"lane-provider-refusal.ps1").read_bytes())
    (root/"lane-no-background.py").write_bytes((ROOT/"tools"/"coordination"/"lane-no-background.py").read_bytes())
    (root/"resolve-codex-tier.py").write_bytes((ROOT/"tools"/"coordination"/"resolve-codex-tier.py").read_bytes())
    # HUB-VM-NO-LOCAL-PLAYBACK-1: Invoke-Lane.ps1 dot-sources lane-local-playback-lint.ps1 from its own folder and REFUSES every lane
    # when it is missing (fail closed), so the copy carries the real lint and the real tracked host list. The lint finds the host list
    # at ..\profiling\dual-venue\ beside itself, which would sit outside this fixture root; that one path is rebased into the root.
    lint_text=(ROOT/"tools"/"coordination"/"lane-local-playback-lint.ps1").read_text(encoding="utf-8")
    hosts_needle="(Join-Path $PSScriptRoot '..\\profiling\\dual-venue\\hub-hosts.json')"
    assert hosts_needle in lint_text, "lane-local-playback-lint.ps1's hub-hosts.json default path changed shape; update this fixture's rebase to match"
    (root/"lane-local-playback-lint.ps1").write_text(lint_text.replace(hosts_needle,"(Join-Path $PSScriptRoot 'hub-hosts.json')"),encoding="utf-8")
    (root/"hub-hosts.json").write_bytes((ROOT/"tools"/"profiling"/"dual-venue"/"hub-hosts.json").read_bytes())
    if editing:
        hook=root/"tools"/"hooks"/"mlv-never-authorized.py"; hook.parent.mkdir(parents=True); hook.write_text("# fixture hook\n",encoding="ascii")
        rec=root/".claude-state"/"coordination"/"dual-lane"/"receipts"/"0.05-hook-enforced.json"; rec.parent.mkdir(parents=True)
        rec.write_text(json.dumps({"hookSha256":hashlib.sha256(hook.read_bytes()).hexdigest()}),encoding="utf-8")
    run=root/"run"; run.mkdir()
    if result_json is not None:
        result_json_path=root/"result.json"; result_json_path.write_text(result_json,encoding="utf-8")
    default_codex_models_cache=root/"codex-models-cache.default.json"
    write_codex_models_cache(default_codex_models_cache)
    env=os.environ.copy(); env.update({
      "MLV_BOARD_ROOT":str(root),"MLV_FIXTURE_MODE":mode,
      "MLV_FIXTURE_CHILD":str(root/"child.json"),"MLV_FIXTURE_GRAND":str(root/"grand.json"),
      "MLV_FIXTURE_GRAND_SCRIPT":str(tree["grand"]),"MLV_FIXTURE_ARGS":str(root/"args.json"),
      "MLV_FIXTURE_PROMPT":str(root/"prompt.txt"),"MLV_FIXTURE_EFFORT":str(root/"effort.txt"),
      "MLV_FIXTURE_BGTASKS":str(root/"bgtasks.txt"),"MLV_FIXTURE_MCP_ARGS":str(root/"mcp-args.json"),
      "MLV_FIXTURE_LANEPROMPT":str(root/"laneprompt.txt"),
      # Round 10 (sol major 1b): pinned here, not left to whatever Python the launcher's own
      # known-locations/PATH search happens to find on the machine running this suite -- this
      # test process's OWN interpreter is by definition present and working, so every fixture
      # test that does not override MLV_LANE_PYTHON_EXE itself is deterministic regardless of
      # whether the host has a "board Python" installed at the dev-machine known-location or on
      # PATH at all. Round 13: this is the ONLY executable the background gate resolves at all --
      # the exec-form hook registration (command=$PYTHON_EXE, args=[hook copy]) has no shell to
      # resolve, classify, or fall back between.
      "MLV_LANE_PYTHON_EXE":sys.executable,
      # LANE-MODEL-CURRENCY-1 round 1c: pinned to a fixture cache this process writes itself
      # (see write_codex_models_cache above), never the real ~/.codex/models_cache.json -- a
      # hosted CI runner has no such file, so every codex-lane test must be hermetic to it. A
      # test exercising the fail-closed path overrides this entry after prepare() returns.
      "MLV_CODEX_MODELS_CACHE":str(default_codex_models_cache)})
    if result_json is not None:
        env["MLV_FIXTURE_RESULT_JSON"]=str(result_json_path)
    cmd=[PWSH,"-NoLogo","-NoProfile","-NonInteractive","-ExecutionPolicy","Bypass","-File",str(script),"-Lane",lane,"-Prompt","fixture prompt","-WorkDir",str(root),"-RunDir",str(run),"-TimeoutSec","3" if mode=="timeout" else "30","-Card","FIXTURE","-ReasoningEffort","low","-NoWorktreeSweep"]
    # -NoWorktreeSweep: the exit sweep defaults ON against C:\mlvtmp; a fixture lane must never
    # look at the host's real lane worktrees (Retire-LaneWorktree.ps1 is not copied here anyway).
    if editing: cmd += ["-AllowEdits","-AllowedTools",allowed_tools]
    if allow_bulk_reads: cmd += ["-AllowBulkReads"]
    return cmd,env,run/(lane+"-001.receipt.json")


# LANE-MODEL-CURRENCY-1 round 1c (hosted-CI hermeticity fix): every codex-lane launch now
# resolves its tier through resolve-codex-tier.py, which reads ~/.codex/models_cache.json by
# default -- a file that exists on a dev box (so these tests passed locally) but not on a
# hosted CI runner, where the tier resolution correctly fails closed and the launch never
# reaches the point any of these tests actually assert on. prepare() writes this fixture cache
# and points MLV_CODEX_MODELS_CACHE at it for every test, hermetically, regardless of what the
# real environment does or does not have -- a test that wants to exercise the fail-closed path
# instead overrides the env entry afterward (see test_codex_tier_resolution_fails_closed_when_
# the_cache_is_unavailable and test_codex_lane_resolves_tier_to_the_highest_version_slug_in_the_
# cache, both of which already do this).
DEFAULT_CODEX_MODELS_CACHE_SLUGS = ("gpt-6-sol", "gpt-6-luna", "gpt-6-astra")
CODEX_MODELS_CACHE_CLIENT_VERSION = "0.0.1-fixture-cache-writer"


def codex_models_cache_text(slugs=DEFAULT_CODEX_MODELS_CACHE_SLUGS, fetched_at=None):
    # MODEL-POSTURE-R16-1: resolve-codex-tier.py only accepts a FRESH catalogue (fetched_at within
    # 7 days) and only models whose visibility is 'list' with a 'high' reasoning level, so the
    # fixture carries exactly those fields, stamped now.
    import datetime
    stamp = fetched_at or (datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f") + "000Z")
    models = [{"slug": slug, "visibility": "list",
               "supported_reasoning_levels": [{"effort": "low"}, {"effort": "medium"}, {"effort": "high"}]}
              for slug in slugs]
    return json.dumps({"fetched_at": stamp, "client_version": CODEX_MODELS_CACHE_CLIENT_VERSION, "models": models})


def write_codex_models_cache(path, slugs=DEFAULT_CODEX_MODELS_CACHE_SLUGS, fetched_at=None):
    path.write_text(codex_models_cache_text(slugs, fetched_at), encoding="utf-8")


def settings_path_for(receipt):
    # Invoke-Lane.ps1 names every per-run artifact off the same reserved base
    # ("<lane>-NNN"); the settings file sits beside the receipt with the same base.
    assert receipt.name.endswith(".receipt.json")
    return receipt.parent / (receipt.name[: -len(".receipt.json")] + ".settings.json")


def test_read_only_argv_json_stdin_and_tool_denial(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8")); assert q["state"]=="complete" and q["complete"]
    assert q["containment"]["jobAssigned"] and q["containment"]["promptDelivered"]
    assert q["containment"]["childCreatedUtc"].endswith("Z") and "T" in q["containment"]["childCreatedUtc"]
    assert (fixture_tree["root"]/"prompt.txt").read_text(encoding="utf-8-sig").strip()=="fixture prompt"
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    i=argv.index("--disallowedTools"); assert argv[i+1]==DISALLOWED_TOOLS_TOKEN
    j=argv.index("--allowedTools"); assert argv[j+1]=="Read,Grep,Glob"
    assert "--append-system-prompt" in argv
    notice=argv[argv.index("--append-system-prompt")+1]
    assert argv.count("--append-system-prompt")==1
    assert "only Read, Grep, and Glob" in notice and "do not call or retry" in notice
    assert q["authority"]["capabilityNotice"]==notice
    assert q["outputBytes"]>0 and q["spend"]["costUsd"]==0
    assert q["effort"]=="low"
    assert (fixture_tree["root"]/"effort.txt").read_text(encoding="utf-8-sig").strip()=="low"
    # LANE-MODEL-CURRENCY-1: requestedModel is the table alias ('sonnet'); resolvedModel stays
    # the third state 'unknown' -- never the requested string copied over -- because this
    # fixture's child JSON carries no modelUsage field, so nothing proves what actually ran.
    assert q["requestedModel"]=="sonnet"
    assert q["resolvedModel"]=="unknown"
    assert q["auxiliaryModels"]==[]
    assert q["pinnedByOverride"] is False
    # LANE-NO-BACKGROUND-END-TURN-1 round 2 (hub ruling): NA-3 prohibits assigning ANY
    # CLAUDE_CODE_* variable, so the round-1 CLAUDE_CODE_DISABLE_BACKGROUND_TASKS child-env
    # flag was removed rather than narrowed. Assert it never reaches the child and never
    # reappears in the receipt -- a regression here would silently reintroduce NA-3-prohibited
    # behavior.
    assert (fixture_tree["root"]/"bgtasks.txt").read_text(encoding="utf-8-sig").strip()==""
    assert "backgroundTasks" not in q["authority"]


# LANE-PROMPT-ENV-DIRECT-DISPATCH-1: NA-4 (tools/hooks/mlv-never-authorized.py) reads the lane's CLIP_OR_NONE: line from the file named by
# MLV_LANE_PROMPT. Only docs/Start-EditingLane.ps1 used to export it, so a lane started by dispatch-lane.ps1 or a bare Invoke-Lane call had it
# unset. Invoke-Lane.ps1 now sets it on the CHILD's environment to the absolute path of the -PromptFile it read.
def _with_prompt_file(cmd, prompt_file):
    i=cmd.index("-Prompt"); cmd=list(cmd); cmd[i]="-PromptFile"; cmd[i+1]=str(prompt_file); return cmd


def _lane_prompt_seen_by_child(tree):
    return (tree["root"]/"laneprompt.txt").read_text(encoding="utf-8-sig").strip()


def test_prompt_file_path_reaches_the_child_as_mlv_lane_prompt(fixture_tree):
    # The board's own path shape: a space AND a '!' (C:\!Layi Wkspc\...).
    prompt_dir=fixture_tree["root"]/"!Layi Wkspc"/"prompts"; prompt_dir.mkdir(parents=True)
    prompt_file=prompt_dir/"lane prompt!.md"; prompt_file.write_text("- CLIP_OR_NONE: none\nfile prompt body\n",encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal"); env.pop("MLV_LANE_PROMPT",None)
    r=run_lane(_with_prompt_file(cmd,prompt_file),env)
    assert r.returncode==0,(r.stdout,r.stderr)
    assert _lane_prompt_seen_by_child(fixture_tree)==str(prompt_file)
    assert os.path.isabs(_lane_prompt_seen_by_child(fixture_tree))
    # the variable names the SAME file the CLI was fed, not a copy that can drift
    assert (fixture_tree["root"]/"prompt.txt").read_text(encoding="utf-8-sig").strip()==prompt_file.read_text(encoding="utf-8").strip()


def test_relative_prompt_file_is_exported_as_an_absolute_path(fixture_tree):
    # The child's cwd is -WorkDir, so a relative value would not resolve where the hook reads it.
    prompt_dir=fixture_tree["root"]/"rel dir!"; prompt_dir.mkdir()
    (prompt_dir/"p.md").write_text("- CLIP_OR_NONE: none\n",encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal"); env.pop("MLV_LANE_PROMPT",None)
    r=run_lane(_with_prompt_file(cmd,"p.md"),env,cwd=prompt_dir)
    assert r.returncode==0,(r.stdout,r.stderr)
    assert _lane_prompt_seen_by_child(fixture_tree)==str((prompt_dir/"p.md").resolve())


def test_mlv_lane_prompt_is_scoped_to_the_child_and_never_leaks_into_the_caller(fixture_tree):
    prompt_file=fixture_tree["root"]/"p.md"; prompt_file.write_text("- CLIP_OR_NONE: none\n",encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal"); env.pop("MLV_LANE_PROMPT",None)
    cmd=_with_prompt_file(cmd,prompt_file)
    # In-process call (`&`, not a child pwsh), so an `$env:MLV_LANE_PROMPT = ...` inside Invoke-Lane.ps1 WOULD be visible afterwards.
    wrapper=fixture_tree["root"]/"caller.ps1"
    # Parameter NAMES stay bare (a quoted '-Lane' would bind positionally); every value is single-quoted.
    quoted=" ".join(a if re.fullmatch(r"-[A-Za-z]+",a) else "'"+a.replace("'","''")+"'" for a in cmd[cmd.index("-File")+1:])
    wrapper.write_text("$env:MLV_LANE_PROMPT=$null\n& "+quoted+"\n"
                       "'CALLER_AFTER=[' + [string]$env:MLV_LANE_PROMPT + ']'\n",encoding="utf-8")
    r=subprocess.run([PWSH,"-NoLogo","-NoProfile","-NonInteractive","-ExecutionPolicy","Bypass","-File",str(wrapper)],env=env,text=True,capture_output=True,timeout=40)
    assert r.returncode==0,(r.stdout,r.stderr)
    assert _lane_prompt_seen_by_child(fixture_tree)==str(prompt_file)
    assert "CALLER_AFTER=[]" in r.stdout,r.stdout


def test_inline_prompt_drops_an_inherited_mlv_lane_prompt(fixture_tree):
    # No prompt FILE means nothing for NA-4 to read; a stale path from the caller must not authorize clips for a prompt it never described.
    cmd,env,receipt=prepare(fixture_tree,"normal"); env["MLV_LANE_PROMPT"]=str(fixture_tree["root"]/"stale-prompt.md")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    assert _lane_prompt_seen_by_child(fixture_tree)==""


_RESULT_JSON_PREFIX = '{"type":"result","subtype":"success","is_error":false,"terminal_reason":"completed","result":"fixture-result","total_cost_usd":0,"num_turns":1,"modelUsage":'


# LANE-MODEL-CURRENCY-1 round 1b (sol blocker fix): modelUsage is AGGREGATE usage and can
# carry an auxiliary/tool-call model (e.g. haiku) beside the lane's own model. Only the
# entry whose canonicalModel belongs to the REQUESTED ALIAS'S FAMILY may ever become
# resolvedModel; every other entry must land in auxiliaryModels instead, never overwrite
# or get joined into resolvedModel.
def test_resolved_model_ignores_an_auxiliary_model_beside_the_lane_model(fixture_tree):
    result_json = _RESULT_JSON_PREFIX + json.dumps({
        "claude-haiku-4-5-20251001": {"canonicalModel": "claude-haiku-4-5-20251001"},
        "sonnet": {"canonicalModel": "claude-sonnet-5"},
    }) + "}"
    cmd,env,receipt=prepare(fixture_tree,"normal",result_json=result_json)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["requestedModel"]=="sonnet"
    assert q["resolvedModel"]=="claude-sonnet-5"
    assert q["auxiliaryModels"]==["claude-haiku-4-5-20251001"]


# DISK-MERGED-WORKTREE-SWEEP-1: the exit sweep is opt-out, and its outcome is always in the receipt.
def test_no_worktree_sweep_leaves_the_receipt_key_null(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    assert "-NoWorktreeSweep" in cmd
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert "worktreeSweep" in q and q["worktreeSweep"] is None


# The sweep must never block the receipt: here it cannot even load its helper (the fixture dir has
# no Retire-LaneWorktree.ps1), and the lane still exits 0 with the failure recorded, not raised.
def test_worktree_sweep_failure_is_recorded_and_never_blocks_the_receipt(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    cmd=[c for c in cmd if c!="-NoWorktreeSweep"]+["-WorktreeSweepRoot",str(fixture_tree["root"]/"no-lanes")]
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["worktreeSweep"]["error"].startswith("cannot-determine")


# No modelUsage entry's canonicalModel belongs to the requested alias's family (a run that
# silently fell back to a wholly different family) -- resolvedModel must stay 'unknown',
# never the requested alias, never a raw modelUsage key, and never the auxiliary entry's id.
def test_resolved_model_is_unknown_when_the_requested_family_is_absent(fixture_tree):
    result_json = _RESULT_JSON_PREFIX + json.dumps({
        "claude-haiku-4-5-20251001": {"canonicalModel": "claude-haiku-4-5-20251001"},
    }) + "}"
    cmd,env,receipt=prepare(fixture_tree,"normal",result_json=result_json)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["requestedModel"]=="sonnet"
    assert q["resolvedModel"]=="unknown"
    assert q["auxiliaryModels"]==["claude-haiku-4-5-20251001"]


# The matching family entry exists (keyed 'sonnet') but carries no canonicalModel -- the
# blocker sol found copies the raw key ('sonnet') into resolvedModel in this case, which is
# indistinguishable from the requested alias itself proving nothing. resolvedModel must stay
# 'unknown' and the raw key must land in auxiliaryModels, never in resolvedModel.
def test_resolved_model_is_unknown_when_canonical_model_is_missing(fixture_tree):
    result_json = _RESULT_JSON_PREFIX + json.dumps({
        "sonnet": {},
    }) + "}"
    cmd,env,receipt=prepare(fixture_tree,"normal",result_json=result_json)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["requestedModel"]=="sonnet"
    assert q["resolvedModel"]=="unknown"
    assert q["auxiliaryModels"]==["sonnet"]


# LANE-NO-BACKGROUND-END-TURN-1 round 6 (swarm ruling): --disallowedTools cannot reach
# `run_in_background` -- it is a parameter of a tool call, not a separate tool name -- so a
# per-lane Claude Code settings file now wires a per-run COPY of
# tools/coordination/lane-no-background.py as a PreToolUse hook for every Claude-engine lane,
# read-only and editing alike. No env-var mechanism, no NA-3 change: see
# docs/lane-containment.md.
# Round 7 (sol major 1 / fable major): the matcher now covers PowerShell too, which carries
# the same run_in_background parameter and is granted to every editing lane by
# docs/Start-EditingLane.ps1.
def test_read_only_settings_json_wires_lane_no_background_hook(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    i=argv.index("--settings")
    settings=json.loads(settings_path_for(receipt).read_text(encoding="utf-8-sig"))
    assert argv[i+1]==str(settings_path_for(receipt))
    pre=settings["hooks"]["PreToolUse"]
    assert len(pre)==1
    assert pre[0]["matcher"]=="Bash|PowerShell"
    hook=pre[0]["hooks"]
    assert len(hook)==1 and hook[0]["type"]=="command"
    # Round 13: EXEC FORM -- `args` present, `command` is the executable only (never a joined
    # string), and `shell` is absent (ignored when `args` is set per the vendor docs; omitted
    # rather than written misleadingly).
    assert "shell" not in hook[0]
    assert hook[0]["args"]==[hook[0]["args"][0]]
    assert "lane-no-background.py" in hook[0]["args"][0]
    # The Read deny rules stay conditional on -AllowBulkReads exactly as before this round --
    # a read-only lane without -AllowBulkReads still gets them, alongside the new hook.
    assert settings["permissions"]["deny"]
    # Round 7 (sol major 3): the registered command must name a COPY reserved beside this run's
    # receipt, never the source script beside Invoke-Lane.ps1 itself (which sits inside a
    # writable worktree for every editing lane -- docs/Start-EditingLane.ps1 runs Invoke-
    # Lane.ps1 FROM $WorkDir). The copy must actually exist and byte-match the source.
    hook_copy_path = hook[0]["args"][0]
    source_bytes = (fixture_tree["root"]/"lane-no-background.py").read_bytes()
    assert Path(hook_copy_path) != fixture_tree["root"]/"lane-no-background.py"
    assert Path(hook_copy_path).read_bytes() == source_bytes
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert re.fullmatch(r"[0-9a-f]{64}", q["authority"]["backgroundHookSha256"])
    assert q["authority"]["backgroundHookSha256"] == hashlib.sha256(source_bytes).hexdigest()


def test_bulk_reads_lane_still_gets_the_hook_without_the_deny_rules(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",allow_bulk_reads=True)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    settings=json.loads(settings_path_for(receipt).read_text(encoding="utf-8-sig"))
    assert "permissions" not in settings
    assert settings["hooks"]["PreToolUse"][0]["matcher"]=="Bash|PowerShell"
    assert "lane-no-background.py" in settings["hooks"]["PreToolUse"][0]["hooks"][0]["args"][0]


def test_editing_settings_json_also_wires_lane_no_background_hook(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert "--settings" in argv
    settings=json.loads(settings_path_for(receipt).read_text(encoding="utf-8-sig"))
    assert settings["hooks"]["PreToolUse"][0]["matcher"]=="Bash|PowerShell"
    hook_entry=settings["hooks"]["PreToolUse"][0]["hooks"][0]
    assert "lane-no-background.py" in hook_entry["args"][0]
    assert "shell" not in hook_entry
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["backgroundGate"]=="denied-by-settings-hook"
    assert re.fullmatch(r"[0-9a-f]{64}", q["authority"]["backgroundHookSha256"])
    # Round 9: the receipt records the RESOLVED interpreter path and where it came from
    # (override/PATH/known-location) -- never a hardcoded pin -- so a receipt can be audited
    # against what actually ran the gate on the host that produced it. Round 13: there is no
    # shell kind to record any more (exec form has no shell) -- backgroundGateForm records
    # 'exec' instead, and backgroundGateHookArgs names the argv exec form actually spawns.
    assert q["authority"]["backgroundGateInterpreterPath"]==sys.executable
    assert q["authority"]["backgroundGateInterpreterSource"]=="override:MLV_LANE_PYTHON_EXE"
    assert q["authority"]["backgroundGateForm"]=="exec"
    assert q["authority"]["backgroundGateHookArgs"]==hook_entry["args"]
    assert hook_entry["command"]==q["authority"]["backgroundGateInterpreterPath"]


# LANE-AUTO-MEMORY-OFF-1 r2: a headless lane should not use Claude Code auto memory. The key goes in
# the per-lane settings file (settings key ONLY -- no environment variable, NA-3). Measured r1:
# the key is honored through --settings. Every Claude-engine lane writes it, whatever its
# read/edit/bulk-read posture, and the hook and deny rules beside it stay intact.
# LIMIT (r5): these tests pin what the launcher WRITES, not the effective memory state. The generated
# settings turn auto memory off unless the launching environment already carries the inherited
# auto-memory override variable with a value that forces it on. This launcher does not clear that
# variable (NA-3) and no current launcher sets it, so the guarantee covers the default case only.
# An administrator-managed policy settings file that turns memory on would also win over the key.
def test_claude_lane_settings_json_turns_auto_memory_off(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    settings=json.loads(settings_path_for(receipt).read_text(encoding="utf-8-sig"))
    assert settings["autoMemoryEnabled"] is False
    assert settings["hooks"]["PreToolUse"][0]["matcher"]=="Bash|PowerShell"
    assert settings["permissions"]["deny"]


@pytest.mark.parametrize("kwargs",[
    {"allow_bulk_reads":True},
    {"editing":True,"allowed_tools":"Read,Write,Edit"},
],ids=["bulk-reads","editing"])
def test_claude_lane_auto_memory_is_off_in_every_posture(fixture_tree,kwargs):
    cmd,env,receipt=prepare(fixture_tree,"normal",**kwargs)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    settings=json.loads(settings_path_for(receipt).read_text(encoding="utf-8-sig"))
    assert settings["autoMemoryEnabled"] is False
    assert settings["hooks"]["PreToolUse"][0]["matcher"]=="Bash|PowerShell"


def test_codex_lane_writes_no_settings_file_so_the_auto_memory_key_never_reaches_it(fixture_tree):
    cache=fixture_tree["root"]/"models_cache.json"
    cache.write_text(codex_models_cache_text(("gpt-6-sol",)),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert "--settings" not in argv
    assert not settings_path_for(receipt).exists()


def test_codex_lane_resolves_tier_to_the_highest_version_slug_in_the_cache(fixture_tree):
    # LANE-MODEL-CURRENCY-1: the table names a TIER ('sol'), never a pinned slug. A fixture
    # cache (MLV_CODEX_MODELS_CACHE override, never the real ~/.codex/models_cache.json) makes
    # this hermetic: it proves the launch resolves the tier to the CACHE's highest version, not
    # that it merely passes the tier name straight through to `-m`.
    cache=fixture_tree["root"]/"models_cache.json"
    cache.write_text(codex_models_cache_text(("gpt-5.6-sol","gpt-6-sol","gpt-6-solar")),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[argv.index("-m")+1]=="gpt-6-sol"
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["requestedModel"]=="sol"
    assert q["resolvedModel"]=="gpt-6-sol"
    assert q["pinnedByOverride"] is False
    # MODEL-POSTURE-R16-1: the receipt records the catalogue's own fetched_at beside the model.
    assert json.loads(cache.read_text(encoding="utf-8"))["fetched_at"]==q["codexModelsFetchedAt"]
    # ...and the version of the CLI that wrote that shared cache (it can differ from codexExe.version).
    assert q["codexModelsClientVersion"]==CODEX_MODELS_CACHE_CLIENT_VERSION


@pytest.mark.parametrize("prefix,separator,fraction", [
    ("", "T", ""), ("", "T", ".5"), ("", "T", ".707255"), ("", "T", ".7072559"), ("", "T", ".707255900"),
    ("", "t", ".707255900"), ("", " ", ".707255900")])
def test_codex_lane_receipt_keeps_the_catalogue_stamp_text_exactly(fixture_tree, prefix, separator, fraction):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r2, adversary A3 (sibling of A1 in Promote-CodexPin.ps1):
    # ConvertFrom-Json turned a short enough ISO stamp into a [datetime], and [string] then wrote
    # '12/04/2026 03:29:38' (no zone, no fraction) into the receipt. Every accepted stamp shape
    # must reach codexModelsFetchedAt as the cache wrote it.
    # r3 (r2b pass 3 A3): an accepted stamp is RFC 3339 text (T, t or a space between date and time,
    # 1-9 fraction digits, Z/z or +hh:mm); the stamps r2 had to decode (a tab before, a quote or a
    # backslash as the separator) are now refused by the resolver, below.
    stamp=prefix+time.strftime("%Y-%m-%d\x00%H:%M:%S",time.gmtime()).replace("\x00",separator)+fraction+"Z"
    cache=fixture_tree["root"]/"models_cache.json"
    cache.write_text(codex_models_cache_text(("gpt-6-sol",),fetched_at=stamp),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["resolvedModel"]=="gpt-6-sol"
    assert q["codexModelsFetchedAt"]==stamp,(q["codexModelsFetchedAt"],stamp)


@pytest.mark.parametrize("stamp_shape", ["\t{d}T{t}.707255900Z", '{d}"{t}.707255900Z', "{d}\\{t}.707255900Z",
                                         "{d}é{t}.707255900Z", "{d}T{t}.7072559001Z", "{d}T{t}Z\n", "{d}T{t}+0000"])
def test_codex_lane_refuses_a_catalogue_stamp_that_is_not_rfc3339(fixture_tree, stamp_shape):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A3): Python's fromisoformat takes any one character
    # between date and time, so the resolver used to answer ok for stamps no consumer could check. The
    # resolver now accepts only the RFC 3339 shape both consumers re-check; anything else is refused.
    stamp=stamp_shape.format(d=time.strftime("%Y-%m-%d",time.gmtime()),t=time.strftime("%H:%M:%S",time.gmtime()))
    cache=fixture_tree["root"]/"models_cache.json"
    cache.write_text(codex_models_cache_text(("gpt-6-sol",),fetched_at=stamp),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed" and "codex-tier-resolution-failed" in (q["failure"] or ""), q.get("failure")
    assert "cache-malformed:no-parseable-fetched_at" in q["failure"], q["failure"]
    assert q["resolvedModel"]=="unknown"


# An independent statement of the stamp grammar the resolver and both consumers share (RFC 3339, the
# shape the Codex CLI writes): written here, not imported, so the property test checks the resolver
# against the contract rather than against itself. r5 (r4 pass A4): every field is bounded (the stamps the
# property test below generates are real instants, so this regex is exact over its domain; the calendar
# itself is checked by the arithmetic oracle of the differential test after it).
_RFC3339_ORACLE = re.compile(r"\d{4}-(?:0[1-9]|1[0-2])-(?:0[1-9]|[12]\d|3[01])[Tt ](?:[01]\d|2[0-3]):[0-5]\d:[0-5]\d"
                             r"(?:\.\d{1,9})?(?:[Zz]|[+-](?:[01]\d|2[0-3]):[0-5]\d)", re.ASCII)


def test_codex_resolver_stamp_is_exact_unicode_text_or_refused_over_generated_stamps(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r2b (r2 pass A6), property test: over generated catalogue stamps the
    # multi-tier resolver either refuses with a typed cache-* error, or returns every tier from the one
    # catalogue with fetchedAt equal to the input text exactly (oracle: Python string equality) and
    # encodable as strict UTF-8 (what System.Text.Json's GetString needs). A stamp holding a lone
    # surrogate (oracle: a code point in U+D800..U+DFFF) is always refused as cache-malformed.
    # r3 (r2b pass 3 A3): the resolver accepts a stamp EXACTLY when the independent RFC 3339 oracle above
    # matches it whole (every generated stamp is fresh), and refuses every other one as cache-malformed.
    import datetime as dt, random
    spec = importlib.util.spec_from_file_location("resolve_codex_tier_r2b", ROOT / "tools" / "coordination" / "resolve-codex-tier.py")
    mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(mod)
    rng = random.Random(20261204)
    now = dt.datetime.now(dt.timezone.utc)
    separators = ["T", "T", "T", "t", " ", "\t", "x", "é", " ", '"', "\\", "\ud800", "\udfff"]
    accepted = refused_surrogate = refused_shape = 0
    for i in range(600):
        at = now - dt.timedelta(seconds=rng.randint(0, 6 * 86400))
        fraction = "" if rng.random() < 0.2 else "." + "".join(rng.choice("0123456789") for _ in range(rng.randint(1, 12)))
        stamp = (rng.choice(["", "", "", "", "\t", " "]) + at.strftime("%Y-%m-%d") + rng.choice(separators) + at.strftime("%H:%M:%S")
                 + fraction + rng.choice(["Z", "z", "+00:00", "", "Z\n"]))
        cache = tmp_path / ("c%d.json" % i)
        write_codex_models_cache(cache, ("gpt-6-sol", "gpt-6.1-sol", "gpt-6-luna"), fetched_at=stamp)
        meta, tier, error = mod.resolve_tiers(["sol", "luna"], str(cache), now=now)
        has_surrogate = any(0xD800 <= ord(c) <= 0xDFFF for c in stamp)
        in_grammar = _RFC3339_ORACLE.fullmatch(stamp) is not None
        assert (meta is not None) == in_grammar, (stamp, error)
        if meta is None:
            assert error.startswith("cache-malformed:no-parseable-fetched_at"), (stamp, tier, error)
            if has_surrogate:
                refused_surrogate += 1
            else:
                refused_shape += 1
            continue
        assert not has_surrogate, stamp
        assert meta["fetchedAt"] == stamp, (meta["fetchedAt"], stamp)
        stamp.encode("utf-8")
        assert meta["models"] == {"sol": "gpt-6.1-sol", "luna": "gpt-6-luna"}, meta
        accepted += 1
    assert accepted > 50 and refused_surrogate > 5 and refused_shape > 50, (accepted, refused_surrogate, refused_shape)


def _rfc3339_stamp_oracle(stamp):
    # Exact arithmetic statement of the catalogue-stamp grammar, no regex and no datetime: YYYY-MM-DD, one of
    # T/t/space, hh:mm:ss, an optional 1-9 digit fraction, then Z/z or +hh:mm/-hh:mm. Year >= 1, the day exists
    # in its month (Gregorian leap rule), hour <= 23, minute and second <= 59, offset hour <= 23, minute <= 59.
    digits = set("0123456789")
    def num(text):
        return int(text) if text and all(c in digits for c in text) else None
    if len(stamp) < 20 or stamp[4] != "-" or stamp[7] != "-" or stamp[10] not in "Tt " or stamp[13] != ":" or stamp[16] != ":":
        return False
    year, month, day = num(stamp[0:4]), num(stamp[5:7]), num(stamp[8:10])
    hour, minute, second = num(stamp[11:13]), num(stamp[14:16]), num(stamp[17:19])
    if None in (year, month, day, hour, minute, second):
        return False
    rest = stamp[19:]
    if rest.startswith("."):
        end = 1
        while end < len(rest) and rest[end] in digits:
            end += 1
        if not 1 <= end - 1 <= 9:
            return False
        rest = rest[end:]
    if rest in ("Z", "z"):
        pass
    elif len(rest) == 6 and rest[0] in "+-" and rest[3] == ":":
        oh, om = num(rest[1:3]), num(rest[4:6])
        if oh is None or om is None or oh > 23 or om > 59:
            return False
    else:
        return False
    leap = year % 4 == 0 and (year % 100 != 0 or year % 400 == 0)
    days = [31, 29 if leap else 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31]
    return year >= 1 and 1 <= month <= 12 and 1 <= day <= days[month - 1] and hour <= 23 and minute <= 59 and second <= 59


_STAMP_CHECK_HARNESS = r'''param([string]$Launcher, [string]$Promoter, [string]$In, [string]$Out)
$ErrorActionPreference = 'Stop'
$doc = [System.Text.Json.JsonDocument]::Parse([System.IO.File]::ReadAllText($In))
$stamps = @(foreach ($el in $doc.RootElement.EnumerateArray()) { $el.GetString() })
$result = [ordered]@{}
foreach ($pair in @(@('launcher', $Launcher), @('promoter', $Promoter))) {
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($pair[1], [ref]$null, [ref]$null)
    $assign = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -ceq '$CODEX_FETCHED_AT_PATTERN' }, $true)
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Test-CodexFetchedAtStamp' }, $true)
    if ($null -eq $assign -or $null -eq $fn) { throw "$($pair[0]) has no `$CODEX_FETCHED_AT_PATTERN or no Test-CodexFetchedAtStamp" }
    . ([scriptblock]::Create($assign.Extent.Text))
    . ([scriptblock]::Create($fn.Extent.Text))
    $result[$pair[0]] = @(foreach ($s in $stamps) { [bool](Test-CodexFetchedAtStamp $s) })
}
[System.IO.File]::WriteAllText($Out, ($result | ConvertTo-Json -Compress -Depth 3))
'''


def test_codex_fetched_at_grammar_matches_an_exact_calendar_oracle_in_the_resolver_and_both_consumers(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r5 (r4 pass A4, FIX-ROUND-CLASS-SWEEP-1 item 4): the shared stamp pattern took
    # any two digits per field, so the resolver answered ok for offset +00:60 (Python normalized it to +01:00) and
    # both consumers accepted 2026-02-30, which the resolver itself refuses. Differential test over generated
    # field values (in and out of range, leap and non-leap Februaries, year 0000): the resolver's own stamp parser
    # and both consumers' Test-CodexFetchedAtStamp accept a stamp EXACTLY when the arithmetic oracle above does.
    import random
    spec = importlib.util.spec_from_file_location("resolve_codex_tier_r5", ROOT / "tools" / "coordination" / "resolve-codex-tier.py")
    mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(mod)
    rng = random.Random(20261205)
    def two(top):
        return "%02d" % rng.randint(0, top)
    stamps = ["2026-12-04T12:00:00+00:60", "2026-02-30T12:00:00Z", "2024-02-29T00:00:00Z", "2100-02-29T00:00:00Z",
              "2000-02-29T00:00:00Z", "0000-01-01T00:00:00Z", "0001-01-01T00:00:00Z", "2026-12-04T24:00:00Z",
              "2026-12-04T23:59:60Z", "2026-04-31T00:00:00Z", "2026-12-04T00:00:00-23:59", "2026-12-04T00:00:00+24:00"]
    for _ in range(1500):
        year = rng.choice(["0000", "0001", "1900", "2000", "2024", "2025", "2026", "2100", "2400", "9999", "%04d" % rng.randint(0, 9999)])
        month = rng.choice([two(13), "%02d" % rng.randint(1, 12)])
        day = rng.choice([two(32), "%02d" % rng.randint(28, 31), "%02d" % rng.randint(1, 28)])
        clock = rng.choice([two(25), "%02d" % rng.randint(0, 23)]) + ":" + rng.choice([two(61), two(59)]) + ":" + rng.choice([two(61), two(59)])
        fraction = rng.choice(["", "", "." + "".join(rng.choice("0123456789") for _ in range(rng.randint(1, 10)))])
        zone = rng.choice(["Z", "z", rng.choice("+-") + rng.choice([two(25), two(23)]) + ":" + rng.choice([two(61), two(59)])])
        stamps.append(year + "-" + month + "-" + day + rng.choice(["T", "t", " "]) + clock + fraction + zone)
    expected = [_rfc3339_stamp_oracle(s) for s in stamps]
    assert sum(expected) > 300 and len(expected) - sum(expected) > 300, sum(expected)
    resolver = [mod._parse_fetched_at(s) is not None for s in stamps]
    assert [s for s, e, g in zip(stamps, expected, resolver) if e != g] == []
    stamp_file = tmp_path / "stamps.json"; stamp_file.write_text(json.dumps(stamps), encoding="utf-8")
    harness = tmp_path / "stamp-check.ps1"; harness.write_text(_STAMP_CHECK_HARNESS, encoding="utf-8")
    out = tmp_path / "stamp-check.json"
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Launcher", str(CANDIDATE),
                        "-Promoter", str(ROOT / "tools" / "coordination" / "Promote-CodexPin.ps1"),
                        "-In", str(stamp_file), "-Out", str(out)], capture_output=True, text=True, timeout=300)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads(out.read_text(encoding="utf-8"))
    for consumer in ("launcher", "promoter"):
        assert len(got[consumer]) == len(stamps), consumer
        assert [s for s, e, g in zip(stamps, expected, got[consumer]) if e != g] == [], consumer


_FRESH_BOUNDARY_HARNESS = r'''param([string]$Launcher, [string]$Promoter, [string]$Out)
$ErrorActionPreference = 'Stop'
$result = [ordered]@{}
foreach ($pair in @(@('launcher', $Launcher), @('promoter', $Promoter))) {
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($pair[1], [ref]$null, [ref]$null)
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Test-CodexFetchedAtFresh' }, $true)
    . ([scriptblock]::Create($fn.Extent.Text))
    # Stamps built from THIS process's clock just before the check: whole seconds plus a .999999 fraction.
    # r9 (r8 pass A9): built at the START of a UTC second (fraction under 0.2 s), so a check up to 0.5 s later
    # still sits on the same side of both boundaries; a stamp built at .9999989 could cross one before the check.
    # r9 (r9 pass A6): a pause between building the stamps and the check (a descheduled process) can still move
    # the clock across a boundary, so a measurement is kept only when no more than 0.5 s passed between the clock
    # read and the end of both checks; otherwise it is taken again (at most 20 times, then the harness fails loudly).
    $kept = $null
    for ($attempt = 0; $attempt -lt 20 -and $null -eq $kept; $attempt++) {
        # r9 re-pass A17: the elapsed time is also read from a monotonic Stopwatch, so a wall clock that is stepped
        # between the read and the check cannot make a bad measurement look quick.
        $monotonic = [System.Diagnostics.Stopwatch]::new()
        do { $now = [DateTime]::UtcNow } while (($now.Ticks % 10000000) -gt 2000000)
        $monotonic.Restart()
        $ahead = [DateTime]::new($now.AddDays(1).Ticks - ($now.Ticks % 10000000), [DateTimeKind]::Utc).ToString('yyyy-MM-ddTHH:mm:ss') + '.999999Z'
        $old = [DateTime]::new($now.AddDays(-7).Ticks - ($now.Ticks % 10000000), [DateTimeKind]::Utc).ToString('yyyy-MM-ddTHH:mm:ss') + '.999999Z'
        $measured = @([bool](Test-CodexFetchedAtFresh $ahead), [bool](Test-CodexFetchedAtFresh $old))
        $wallMs = ([DateTime]::UtcNow - $now).TotalMilliseconds
        if ($monotonic.ElapsedMilliseconds -le 500 -and $wallMs -ge 0 -and $wallMs -le 500) { $kept = $measured }
    }
    if ($null -eq $kept) { throw 'no uninterrupted measurement in 20 attempts' }
    $result[$pair[0]] = $kept
}
[System.IO.File]::WriteAllText($Out, ($result | ConvertTo-Json -Compress))
'''


def test_codex_fetched_at_freshness_counts_the_fraction_like_the_resolver(tmp_path):
    # r5 pass 2 A1: the consumers' freshness check dropped the fraction, so a stamp 1 day + 0.99 s ahead passed
    # (the resolver refuses it) and one 6 days 23:59:59.0 old was refused (the resolver accepts it). The check
    # now keeps microseconds, as the resolver's fromisoformat does: [refused ahead, accepted old] in both scripts.
    harness = tmp_path / "fresh-boundary.ps1"; harness.write_text(_FRESH_BOUNDARY_HARNESS, encoding="utf-8")
    out = tmp_path / "fresh-boundary.json"
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Launcher", str(CANDIDATE),
                        "-Promoter", str(ROOT / "tools" / "coordination" / "Promote-CodexPin.ps1"), "-Out", str(out)],
                       capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads(out.read_text(encoding="utf-8"))
    assert got == {"launcher": [False, True], "promoter": [False, True]}, got


def _semver_pin_oracle(text):
    # Exact, regex-free: <digits>.<digits>.<digits> then optionally '-' and one or more ASCII letters, digits or dots.
    ascii_digits = set("0123456789")
    ascii_alnum_dot = ascii_digits | set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.")
    core, sep, pre = text.partition("-")
    parts = core.split(".")
    if len(parts) != 3 or not all(p and all(c in ascii_digits for c in p) for p in parts):
        return False
    return not sep or (bool(pre) and all(c in ascii_alnum_dot for c in pre))


def _mcp_name_oracle(text):
    allowed = set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
    return bool(text) and all(c in allowed for c in text)


_ASCII_CHECK_HARNESS = r'''param([string]$Launcher, [string]$Promoter, [string]$In, [string]$Out)
$ErrorActionPreference = 'Stop'
$doc = [System.Text.Json.JsonDocument]::Parse([System.IO.File]::ReadAllText($In))
$texts = @(foreach ($el in $doc.RootElement.EnumerateArray()) { $el.GetString() })
$result = [ordered]@{}
foreach ($pair in @(@('launcher', $Launcher), @('promoter', $Promoter))) {
    $source = [System.IO.File]::ReadAllText($pair[1])
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($pair[1], [ref]$null, [ref]$null)
    $assign = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -ceq '$CODEX_PIN_VERSION_PATTERN' }, $true)
    . ([scriptblock]::Create($assign.Extent.Text))
    # The MCP server-name check is an inline literal at its one call site; take it from the source.
    $m = [regex]::Match($source, '\$name -cnotmatch (''[^'']+'')')
    if (-not $m.Success) { throw "$($pair[0]) has no `$name -cnotmatch '<pattern>' MCP name check" }
    $namePattern = $m.Groups[1].Value.Trim("'")
    $result[$pair[0] + '-version'] = @(foreach ($t in $texts) { [bool]($t -cmatch $CODEX_PIN_VERSION_PATTERN) })
    $result[$pair[0] + '-name'] = @(foreach ($t in $texts) { [bool]($t -cmatch $namePattern) })
}
[System.IO.File]::WriteAllText($Out, ($result | ConvertTo-Json -Compress -Depth 3))
'''


def test_codex_pin_version_and_mcp_name_checks_match_an_exact_ascii_oracle(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r5 (FIX-ROUND-CLASS-SWEEP-1 item 4 for r4 pass A6, fixed in 5f3a2d68 by rows
    # only): over generated strings mixing ASCII with the characters a case-insensitive or Unicode-aware match
    # lets through (U+212A KELVIN SIGN, U+0130, U+017F long s, fullwidth digits, a trailing LF), the pin
    # version check and the MCP server-name check in BOTH scripts accept a string exactly when the regex-free
    # ASCII oracles above do.
    import random
    rng = random.Random(20261205)
    alphabet = list("0123456789") * 3 + list("abkKsSzZ") + [".", ".", "-", "-", "_", " ", "\n", "K", "İ", "ſ", "１", "é"]
    texts = ["0.168.0", "0.168.0-alpha.1", "0.168.0\n", "0.168.0-K", "node_repl", "node_repl\n", "Kelvin", "a-b_C9", ""]
    for _ in range(1200):
        if rng.random() < 0.5:
            parts = ["".join(rng.choice("0123456789１") for _ in range(rng.randint(0, 3))) for _ in range(rng.choice([2, 3, 3, 3, 4]))]
            text = ".".join(parts)
            if rng.random() < 0.5:
                text += "-" + "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 5)))
        else:
            text = "".join(rng.choice(alphabet) for _ in range(rng.randint(1, 10)))
        texts.append(text)
    want_version = [_semver_pin_oracle(t) for t in texts]
    want_name = [_mcp_name_oracle(t) for t in texts]
    assert sum(want_version) > 40 and sum(want_name) > 100, (sum(want_version), sum(want_name))
    text_file = tmp_path / "texts.json"; text_file.write_text(json.dumps(texts), encoding="utf-8")
    harness = tmp_path / "ascii-check.ps1"; harness.write_text(_ASCII_CHECK_HARNESS, encoding="utf-8")
    out = tmp_path / "ascii-check.json"
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Launcher", str(CANDIDATE),
                        "-Promoter", str(ROOT / "tools" / "coordination" / "Promote-CodexPin.ps1"),
                        "-In", str(text_file), "-Out", str(out)], capture_output=True, text=True, timeout=300)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads(out.read_text(encoding="utf-8"))
    for script in ("launcher", "promoter"):
        assert [t for t, e, g in zip(texts, want_version, got[script + "-version"]) if e != g] == [], script
        assert [t for t, e, g in zip(texts, want_name, got[script + "-name"]) if e != g] == [], script


def _write_png(path, payload):
    # Not a decodable picture: the fixture shim never opens it. Distinct payloads give distinct sha256 values.
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + payload)
    return hashlib.sha256(path.read_bytes()).hexdigest()


def test_terra_lane_resolves_its_tier_and_attaches_each_image_with_i_before_the_model_flag(fixture_tree):
    # VISUAL-JUDGE-TERRA-LANE-1: terra is a codex-engine tier row. The tier resolves to the highest listed
    # gpt-<ver>-terra slug (a sol slug with a higher version must not win), every -ImagePaths entry reaches
    # `codex exec` as its own `-i <path>` pair BEFORE `-m` (the flag is variadic: a flag token ends the list),
    # the prompt still arrives on stdin ('-' last), and the receipt hashes the exact bytes handed over.
    root=fixture_tree["root"]
    cache=root/"models_cache.json"
    cache.write_text(codex_models_cache_text(("gpt-5.6-terra","gpt-6.1-terra","gpt-6-terra","gpt-7-sol")),encoding="utf-8")
    first=root/"strip one.png"; second=root/"strip-two.jpg"
    sha_first=_write_png(first,b"one"); second.write_bytes(b"\xff\xd8\xff-two"); sha_second=hashlib.sha256(second.read_bytes()).hexdigest()
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    # `pwsh -File` hands -ImagePaths ONE string; '|' (illegal in a Windows file name) separates the paths.
    r=run_lane(cmd+["-ImagePaths",str(first)+"|"+str(second)],env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((root/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[argv.index("-m")+1]=="gpt-6.1-terra"
    image_flags=[i for i,a in enumerate(argv) if a=="-i"]
    # The lane is handed a SNAPSHOT of each image in the run dir (adversary A2), never the caller's file.
    snap_first=receipt.parent/"terra-001.image-01.png"; snap_second=receipt.parent/"terra-001.image-02.jpg"
    assert [argv[i+1] for i in image_flags]==[str(snap_first),str(snap_second)]
    assert snap_first.read_bytes()==first.read_bytes() and snap_second.read_bytes()==second.read_bytes()
    assert max(image_flags)+1<argv.index("-m"), argv
    assert argv[-1]=="-" and argv[0]=="exec", argv
    assert argv[argv.index("-s")+1]=="read-only", argv
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert (q["lane"],q["engine"],q["role"],q["requestedModel"],q["effort"])==("terra","codex","visual-judge","terra","low")
    assert q["resolvedModel"]=="gpt-6.1-terra"
    assert [(e["source"],e["path"],e["sha256"],e["bytes"]) for e in q["imagePaths"]]==[
        (str(first),str(snap_first),sha_first,first.stat().st_size),(str(second),str(snap_second),sha_second,second.stat().st_size)]


def test_the_receipt_hash_describes_the_snapshot_even_if_the_source_changes_afterwards(fixture_tree):
    # adversary A2: hashing the SOURCE at validation and attaching it later lets a replaced file be judged under the old hash.
    root=fixture_tree["root"]; png=root/"strip.png"; sha=_write_png(png,b"original")
    cache=root/"models_cache.json"; cache.write_text(codex_models_cache_text(("gpt-6.1-terra",)),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    assert r.returncode==0,(r.stdout,r.stderr)
    png.write_bytes(b"replaced after the run")
    q=json.loads(receipt.read_text(encoding="utf-8"))
    entry=q["imagePaths"][0]
    assert entry["sha256"]==sha and hashlib.sha256(Path(entry["path"]).read_bytes()).hexdigest()==sha
    assert entry["path"]!=str(png) and entry["source"]==str(png)


def test_a_provider_qualified_image_path_resolves_to_the_native_path(fixture_tree):
    # adversary A3: Test-Path accepts `Microsoft.PowerShell.Core\FileSystem::C:\x.png`, native File.Exists does not.
    root=fixture_tree["root"]; png=root/"strip.png"; sha=_write_png(png,b"native")
    cache=root/"models_cache.json"; cache.write_text(codex_models_cache_text(("gpt-6.1-terra",)),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths","Microsoft.PowerShell.Core\\FileSystem::"+str(png)],env)
    assert r.returncode==0,(r.stdout,r.stderr)
    entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
    assert entry["source"]==str(png) and "::" not in entry["source"] and entry["sha256"]==sha


def test_an_image_path_with_a_comma_is_refused_because_codex_splits_i_values_on_commas(fixture_tree):
    # adversary A1: codex 0.160.1 declares a comma value delimiter for -i, so `strip,one.png` would attach two other files.
    root=fixture_tree["root"]; png=root/"strip,one.png"; _write_png(png,b"comma")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    assert r.returncode!=0 and "image-path-bad-character" in r.stderr,(r.stdout,r.stderr)
    assert not receipt.exists() and not (root/"args.json").exists()


@pytest.mark.parametrize("lane,value,token",[
    ("terra"," ","image-path-empty"), ("terra","||","image-path-empty"), ("terra","|a.png","image-path-empty"),
    ("sonnet"," ","image-paths-codex-only"), ("sonnet","||","image-paths-codex-only")])
def test_a_blank_image_path_entry_is_refused_not_dropped(fixture_tree,lane,value,token):
    # r2 adversary A1: blank elements used to vanish before validation, so a claude lane given `-ImagePaths '||'` silently
    # judged nothing and a codex lane ran with no image flag. A supplied value is validated as supplied.
    root=fixture_tree["root"]
    cmd,env,receipt=prepare(fixture_tree,"normal",lane=lane)
    r=run_lane(cmd+["-ImagePaths",value],env)
    assert r.returncode!=0 and token in r.stderr,(r.stdout,r.stderr)
    assert not receipt.exists() and not (root/"args.json").exists()


def test_a_hidden_image_is_snapshotted_hashed_and_attached(fixture_tree):
    # r2 adversary A2: Get-Item without -Force throws on a Hidden snapshot, so a Hidden source failed after the run dir existed.
    root=fixture_tree["root"]; png=root/"hidden strip.png"; sha=_write_png(png,b"hidden")
    assert subprocess.run(["attrib","+h",str(png)],capture_output=True).returncode==0
    cache=root/"models_cache.json"; cache.write_text(codex_models_cache_text(("gpt-6.1-terra",)),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    assert r.returncode==0,(r.stdout,r.stderr)
    entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
    assert entry["sha256"]==sha and entry["bytes"]==png.stat().st_size
    assert hashlib.sha256(Path(entry["path"]).read_bytes()).hexdigest()==sha


def test_a_slow_image_copy_spends_the_lane_timeout_budget_and_leaves_no_partial_snapshot(fixture_tree):
    # r2 adversary A3: the snapshot copy ran outside -TimeoutSec, so a slow share could hold the lane for any length of time.
    # The fixture stalls every 256 KiB chunk by 1.5 s (a 1 MiB image = 4 chunks = 6 s) under a 4 s budget.
    root=fixture_tree["root"]; png=root/"slow strip.png"
    png.write_bytes(b"\x89PNG\r\n\x1a\n"+os.urandom(1024*1024))
    cache=root/"models_cache.json"; cache.write_text(codex_models_cache_text(("gpt-6.1-terra",)),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",
        mutation=lambda text: text.replace("# copy-loop-tick","Start-Sleep -Milliseconds 1500"))
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    cmd[cmd.index("-TimeoutSec")+1]="4"
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    # pass-2b A3: an exhausted budget is a TIMEOUT (timedOut=true, exit 124), the same booking launch-budget-exhausted gets,
    # not a generic launch failure (exit 127).
    assert r.returncode==124,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["timedOut"] is True,(r.stdout,r.stderr)
    assert not (root/"args.json").exists()
    assert not list(receipt.parent.glob("terra-001.image-*")), list(receipt.parent.iterdir())


def test_an_image_that_is_already_the_snapshot_path_is_never_deleted_by_the_failed_copy_cleanup(fixture_tree):
    # pass-2b A1: a caller file named like the generated snapshot (terra-001.image-01.png inside the run dir) used to be
    # opened as the source, collide on CreateNew, and then be deleted by the cleanup of the "partial" destination.
    root=fixture_tree["root"]
    cache=root/"models_cache.json"; cache.write_text(codex_models_cache_text(("gpt-6.1-terra",)),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    receipt.parent.mkdir(parents=True,exist_ok=True)
    victim=receipt.parent/"terra-001.image-01.png"; sha=_write_png(victim,b"callers own file")
    r=run_lane(cmd+["-ImagePaths",str(victim)],env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert victim.exists() and hashlib.sha256(victim.read_bytes()).hexdigest()==sha, "the caller's image was deleted"
    # r4 hardening (sol/opus/Grok G4): the collision refusal carries the same `image-path-` prefix as every other image refusal.
    assert "image-path-snapshot-collision" in _failure_text(r,receipt), _failure_text(r,receipt)


def test_a_source_read_that_never_returns_is_cut_at_the_deadline(tmp_path):
    # pass-2b A2: Copy-ImageSnapshot is exercised alone against a named pipe that accepts the reader and never writes a byte,
    # the stand-in for a share whose read stalls. A synchronous Read would hang here; the cancellable read ends at the budget.
    text=CANDIDATE.read_text(encoding="utf-8")
    a=text.index("# BEGIN Copy-ImageSnapshot"); b=text.index("# END Copy-ImageSnapshot")
    harness=tmp_path/"stall.ps1"; dest=tmp_path/"snap.png"
    harness.write_text(text[a:b]+f'''
$ErrorActionPreference = 'Stop'
$name = 'mlv-stall-' + $PID
$srv = [System.IO.Pipes.NamedPipeServerStream]::new($name, [System.IO.Pipes.PipeDirection]::Out, 1, [System.IO.Pipes.PipeTransmissionMode]::Byte, [System.IO.Pipes.PipeOptions]::Asynchronous)
$null = $srv.WaitForConnectionAsync()
$clock = [System.Diagnostics.Stopwatch]::StartNew()
try {{ $null = Copy-ImageSnapshot -Source "\\\\.\\pipe\\$name" -Dest '{dest}' -Clock $clock -LimitMs 1500; 'NO-ERROR' }}
catch {{ 'CAUGHT ' + $_.Exception.GetType().Name + ' ' + $_.Exception.Message }}
'ELAPSED ' + [int]$clock.ElapsedMilliseconds
'DEST ' + [System.IO.File]::Exists('{dest}')
$srv.Dispose()
''',encoding="utf-8")
    r=subprocess.run(["pwsh","-NoLogo","-NoProfile","-NonInteractive","-File",str(harness)],capture_output=True,text=True,timeout=60)
    out=r.stdout
    assert "CAUGHT TimeoutException image-copy-timeout" in out,(out,r.stderr)
    elapsed=int(re.search(r"ELAPSED (\d+)",out).group(1))
    assert 1400<=elapsed<8000,(elapsed,out)
    assert "DEST False" in out,out


_AFTER_SNAPSHOT_ANCHOR = "    $imageArgs = @()\n"
_BEFORE_COPY_ANCHOR = "        $snapshotInfo = Copy-ImageSnapshot "


def _terra_env(fixture_tree):
    cache=fixture_tree["root"]/"models_cache.json"; cache.write_text(codex_models_cache_text(("gpt-6.1-terra",)),encoding="utf-8")
    return cache


def _failure_text(r, receipt):
    # The typed error is booked into the receipt's `failure`; the process stderr may carry it too. Either is greppable.
    text=(r.stdout or "")+(r.stderr or "")
    if receipt.exists(): text+=receipt.read_text(encoding="utf-8")
    return text


def test_a_source_deleted_between_validation_and_launch_fails_with_a_typed_image_path_missing(fixture_tree):
    # Grok G2: the validation (Test-Path/Resolve-Path) passes, then the source vanishes before the snapshot opens it. The failure used to be
    # a raw .NET FileNotFoundException; it must carry the same `image-path-` prefix as the other refusals.
    root=fixture_tree["root"]; png=root/"vanishing strip.png"; _write_png(png,b"soon gone")
    cache=_terra_env(fixture_tree)
    def mutation(text):
        assert _BEFORE_COPY_ANCHOR in text, "snapshot call site moved; update this fixture mutation"
        return text.replace(_BEFORE_COPY_ANCHOR,"        Remove-Item -LiteralPath $attachment.source -Force\n"+_BEFORE_COPY_ANCHOR,1)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert "image-path-missing: source vanished before snapshot" in text and png.name in text, text
    assert not (root/"args.json").exists(), "a vanished image must never reach the codex launch"
    assert not list(receipt.parent.glob("terra-001.image-*")), "no partial snapshot may remain"


def test_a_source_locked_between_validation_and_launch_fails_with_a_typed_image_path_unreadable(fixture_tree):
    # Grok G2: a source held open exclusively (sharing violation) is an IOException, not a missing file.
    root=fixture_tree["root"]; png=root/"locked strip.png"; _write_png(png,b"locked")
    cache=_terra_env(fixture_tree)
    def mutation(text):
        assert _BEFORE_COPY_ANCHOR in text, "snapshot call site moved; update this fixture mutation"
        lock="        $script:fixtureLock = [System.IO.File]::Open($attachment.source, [System.IO.FileMode]::Open, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)\n"
        return text.replace(_BEFORE_COPY_ANCHOR,lock+_BEFORE_COPY_ANCHOR,1)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert "image-path-unreadable:" in text and png.name in text, text
    assert not (root/"args.json").exists()
    assert not list(receipt.parent.glob("terra-001.image-*")), "no partial snapshot may remain"


def test_a_preexisting_snapshot_destination_is_refused_and_left_byte_identical(fixture_tree):
    # Grok G3 + Dot eb383f73: the snapshot target already exists (a file this call did not create) and the source is a DIFFERENT file.
    # CreateNew fails; the cleanup must not delete what it never created, and the refusal is typed `image-path-`.
    root=fixture_tree["root"]; png=root/"strip.png"; _write_png(png,b"the source")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    receipt.parent.mkdir(parents=True,exist_ok=True)
    victim=receipt.parent/"terra-001.image-01.png"; victim.write_bytes(b"someone elses bytes, not made by this call")
    before=victim.read_bytes()
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert "image-path-snapshot-exists" in text, text
    assert victim.exists() and victim.read_bytes()==before, "the pre-existing destination was deleted or rewritten"
    assert not (root/"args.json").exists()


def test_pre_consumption_mutation_of_the_source_never_reaches_codex(fixture_tree):
    # Dot e64efdb1: the source is rewritten AFTER the snapshot is taken and BEFORE codex consumes it. What the launched process reads
    # (hashed by the fixture shim at launch) must be the snapshot bytes the receipt describes, never the mutated source.
    root=fixture_tree["root"]; png=root/"strip.png"; sha=_write_png(png,b"original bytes")
    cache=_terra_env(fixture_tree)
    def mutation(text):
        assert _AFTER_SNAPSHOT_ANCHOR in text, "post-snapshot call site moved; update this fixture mutation"
        hit="    [System.IO.File]::WriteAllBytes($ImageAttachments[0].source, [byte[]](1..64))\n"
        return text.replace(_AFTER_SNAPSHOT_ANCHOR,hit+_AFTER_SNAPSHOT_ANCHOR,1)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json")
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    assert r.returncode==0,(r.stdout,r.stderr)
    assert hashlib.sha256(png.read_bytes()).hexdigest()!=sha, "the mutation hook did not run"
    seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
    entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
    assert len(seen)==1 and seen[0]["path"]==entry["path"]!=str(png)
    assert (seen[0]["sha256"],seen[0]["bytes"])==(sha,len(b"\x89PNG\r\n\x1a\n"+b"original bytes")), seen
    assert (entry["sha256"],entry["bytes"])==(seen[0]["sha256"],seen[0]["bytes"])


def _copy_harness(tmp_path, body, mutation=None):
    """Runs Copy-ImageSnapshot (the text between its BEGIN/END markers) alone in a fresh pwsh; `body` is the PowerShell that drives it."""
    text=CANDIDATE.read_text(encoding="utf-8")
    a=text.index("# BEGIN Copy-ImageSnapshot"); b=text.index("# END Copy-ImageSnapshot")
    block=text[a:b]
    if mutation is not None: block=mutation(block)
    harness=tmp_path/"copy-harness.ps1"
    harness.write_text(block+"\n$ErrorActionPreference = 'Stop'\n"+body,encoding="utf-8")
    return subprocess.run(["pwsh","-NoLogo","-NoProfile","-NonInteractive","-File",str(harness)],capture_output=True,text=True,timeout=90)


_AFTER_INPUT_RELEASE = "        if ($null -ne $in) { try { $in.Dispose() } catch { } }\n"


def test_a_failed_copy_never_deletes_a_replacement_moved_into_the_snapshot_name_after_its_handle_is_released(tmp_path):
    # r4 B1 (sol): the cleanup used to delete BY PATH after the destination handle was gone, so a file moved into the snapshot
    # name in that window was deleted instead of the partial. The replacement is injected right after the handles are released
    # (the old code's window); the failed copy (LimitMs 0 -> TimeoutException after CreateNew) must leave it untouched.
    src=tmp_path/"src.png"; src.write_bytes(b"\x89PNG\r\n\x1a\nsource"); victim=tmp_path/"victim.png"; victim.write_bytes(b"victim bytes")
    dest=tmp_path/"snap.png"
    def mutation(block):
        assert _AFTER_INPUT_RELEASE in block, "handle-release site moved; update this fixture mutation"
        hit=("        if ([System.IO.File]::Exists($Dest)) { [System.IO.File]::Move($Dest, $Dest + '.aside') }\n"
             "        [System.IO.File]::Move($script:victimPath, $Dest)\n")
        return block.replace(_AFTER_INPUT_RELEASE,_AFTER_INPUT_RELEASE+hit,1)
    r=_copy_harness(tmp_path,f"""
$script:victimPath = '{victim}'
$clock = [System.Diagnostics.Stopwatch]::StartNew()
try {{ $null = Copy-ImageSnapshot -Source '{src}' -Dest '{dest}' -Clock $clock -LimitMs 0; 'NO-ERROR' }}
catch {{ 'CAUGHT ' + $_.Exception.GetType().Name }}
'DEST-EXISTS ' + [System.IO.File]::Exists('{dest}')
if ([System.IO.File]::Exists('{dest}')) {{ 'DEST-BYTES ' + [System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes('{dest}')) }}
""",mutation)
    assert "CAUGHT TimeoutException" in r.stdout,(r.stdout,r.stderr)
    assert "DEST-EXISTS True" in r.stdout and "DEST-BYTES victim bytes" in r.stdout, ("the replacement was deleted by the failed-copy cleanup",r.stdout,r.stderr)


def test_the_held_snapshot_refuses_a_write_through_a_hard_link_and_a_delete(tmp_path):
    # r4 B2 (sol): after the copy the snapshot was writable, so a hard link to it could change the bytes between the hash and codex's read.
    # The copy now returns a HELD read handle (FileShare.Read: no writer, no delete) that stays open until the child exits.
    src=tmp_path/"src.png"; src.write_bytes(b"\x89PNG\r\n\x1a\nsource"); dest=tmp_path/"snap.png"; link=tmp_path/"snap-link.png"
    r=_copy_harness(tmp_path,f"""
$clock = [System.Diagnostics.Stopwatch]::StartNew()
$info = Copy-ImageSnapshot -Source '{src}' -Dest '{dest}' -Clock $clock -LimitMs 60000
$null = New-Item -ItemType HardLink -Path '{link}' -Target '{dest}'
try {{ $w = [System.IO.File]::Open('{link}', 'Open', 'Write', 'ReadWrite'); $w.Write([byte[]](1..64), 0, 64); $w.Dispose(); 'LINK-WRITE accepted' }} catch {{ 'LINK-WRITE refused' }}
try {{ [System.IO.File]::Delete('{dest}'); 'DELETE accepted' }} catch {{ 'DELETE refused' }}
try {{ $rd = [System.IO.File]::ReadAllBytes('{dest}'); 'READ ok ' + $rd.Length }} catch {{ 'READ refused' }}
'HOLD ' + ($null -ne $info.Hold)
if ($null -ne $info.Hold) {{ $info.Hold.Dispose() }}
""")
    assert "HOLD True" in r.stdout,(r.stdout,r.stderr)
    assert "LINK-WRITE refused" in r.stdout and "DELETE refused" in r.stdout and "READ ok" in r.stdout,(r.stdout,r.stderr)
    assert dest.read_bytes()==src.read_bytes(),"the snapshot bytes changed while held"


_AFTER_CHILD_EXIT_ANCHOR = "$exitCode = if ($timedOut) { -1 } else { $proc.ExitCode }\n"


def test_a_post_copy_write_through_a_hard_link_is_refused_and_the_receipt_describes_the_consumed_bytes(fixture_tree):
    # r4 B2 end to end: between the snapshot and the launch a hostile writer hard-links the snapshot and tries to overwrite it. The held
    # handle refuses, so what the fixture's codex hashes at launch equals the receipt's sha256/bytes, and the post-exit re-hash passes.
    root=fixture_tree["root"]; png=root/"strip.png"; sha=_write_png(png,b"original bytes")
    cache=_terra_env(fixture_tree)
    def mutation(text):
        assert _AFTER_SNAPSHOT_ANCHOR in text, "post-snapshot call site moved; update this fixture mutation"
        hit=("    $lnk = $ImageAttachments[0].path + '.lnk'\n"
             "    $null = New-Item -ItemType HardLink -Path $lnk -Target $ImageAttachments[0].path\n"
             "    try { $w = [System.IO.File]::Open($lnk, 'Open', 'Write', 'ReadWrite'); $w.Write([byte[]](1..64), 0, 64); $w.Dispose(); $hookResult = 'accepted' } catch { $hookResult = 'refused' }\n"
             "    Set-Content -LiteralPath (Join-Path (Split-Path $ImageAttachments[0].path) 'hook-result.txt') -Value $hookResult\n")
        return text.replace(_AFTER_SNAPSHOT_ANCHOR,hit+_AFTER_SNAPSHOT_ANCHOR,1)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json")
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    assert (receipt.parent/"hook-result.txt").read_text(encoding="utf-8").strip()=="refused","the write through the hard link was accepted"
    assert r.returncode==0,(r.stdout,r.stderr)
    seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
    entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
    assert (seen[0]["sha256"],seen[0]["bytes"])==(entry["sha256"],entry["bytes"])==(sha,len(b"\x89PNG\r\n\x1a\n"+b"original bytes"))
    assert entry["consumedVerified"] is True, entry


def test_a_snapshot_whose_bytes_differ_after_the_child_exits_is_a_typed_failure_never_a_silent_pass(fixture_tree):
    # r4 B2: the held handle is re-read after the child exits and compared with the hash the receipt carries. A mismatch (here simulated
    # by corrupting the recorded digest right after the exit, since a real writer is refused) must be `image-snapshot-mutated`.
    root=fixture_tree["root"]; png=root/"strip.png"; _write_png(png,b"original bytes")
    cache=_terra_env(fixture_tree)
    def mutation(text):
        assert _AFTER_CHILD_EXIT_ANCHOR in text, "child-exit site moved; update this fixture mutation"
        return text.replace(_AFTER_CHILD_EXIT_ANCHOR,_AFTER_CHILD_EXIT_ANCHOR+"if ($ImageAttachments.Count -gt 0) { $ImageAttachments[0].sha256 = ('0' * 64) }\n",1)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert q["state"]=="failed" and "image-snapshot-mutated" in (q["failure"] or ""),q
    assert q["imagePaths"][0]["consumedVerified"] is False,q["imagePaths"]


def _mk_junction(link, target):
    r=subprocess.run(["cmd","/c","mklink","/J",str(link),str(target)],capture_output=True,text=True)
    assert r.returncode==0,(r.stdout,r.stderr)


_DIGEST_TICK = "# hold-digest-read-tick"


def _digest_counter():
    # Counts digest chunk reads across the whole lane process (strict mode: the variable must be created before it is read).
    return "$global:hdc = 1 + $(if (Test-Path variable:global:hdc) { $global:hdc } else { 0 });"


def test_a_run_dir_junction_retargeted_during_the_child_read_never_certifies_a_file_the_child_did_not_read(fixture_tree):
    # r5 B1 (sol A1 / ADV-A1): -RunDir is a junction to `good`. After the hold is registered the junction is retargeted to `bad`, which holds
    # DIFFERENT bytes under the same snapshot name, and restored once the child has exited. The old lane handed codex the junction PATHNAME
    # (so codex read bad's bytes) while hashing the HELD OBJECT (good's bytes) and reported consumedVerified=true. Invariant: consumedVerified
    # may be true only when the bytes the child read are the bytes the receipt hashes.
    root=fixture_tree["root"]; png=root/"strip.png"; sha=_write_png(png,b"original bytes P")
    good=root/"good"; bad=root/"bad"; good.mkdir(); bad.mkdir(); link=root/"run-link"
    _mk_junction(link,good)
    (bad/"terra-001.image-01.png").write_bytes(b"\x89PNG\r\n\x1a\n"+b"DIFFERENT bytes Q, same snapshot name")
    cache=_terra_env(fixture_tree)
    def mutation(text):
        assert _AFTER_SNAPSHOT_ANCHOR in text and _AFTER_CHILD_EXIT_ANCHOR in text, "fixture anchors moved"
        def swap(target):
            return (f"    $rl = $RunDir; [System.IO.Directory]::Delete($rl); $null = New-Item -ItemType Junction -Path $rl -Target '{target}'\n")
        text=text.replace(_AFTER_SNAPSHOT_ANCHOR,swap(bad)+_AFTER_SNAPSHOT_ANCHOR,1)
        return text.replace(_AFTER_CHILD_EXIT_ANCHOR,_AFTER_CHILD_EXIT_ANCHOR+swap(good),1)
    cmd,env,_=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    cmd[cmd.index("-RunDir")+1]=str(link)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json")
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    receipt=good/"terra-001.receipt.json"
    assert receipt.exists(),(r.stdout,r.stderr,list(good.iterdir()))
    q=json.loads(receipt.read_text(encoding="utf-8"))
    entry=q["imagePaths"][0]
    seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
    assert not (entry.get("consumedVerified") is True and seen[0]["sha256"]!=entry["sha256"]), ("consumedVerified certified bytes the child did not read",entry,seen)
    # The mechanism: codex is handed the RESOLVED path of the held object, so the retarget cannot redirect its open.
    assert Path(seen[0]["path"]).parent.resolve()==good.resolve() and seen[0]["sha256"]==sha, seen
    assert "run-link" not in entry["path"], entry


def test_get_image_reparse_ancestor_names_a_junction_in_the_path_and_is_null_for_a_plain_path(tmp_path):
    real=tmp_path/"real"; real.mkdir(); (real/"x.png").write_bytes(b"x"); link=tmp_path/"jn"; _mk_junction(link,real)
    r=_copy_harness(tmp_path,f"""
'VIA-JUNCTION ' + (Get-ImageReparseAncestor -Path '{link}\\x.png')
'PLAIN [' + (Get-ImageReparseAncestor -Path '{real}\\x.png') + ']'
""")
    assert f"VIA-JUNCTION {link}" in r.stdout and "PLAIN []" in r.stdout,(r.stdout,r.stderr)


def _digest_fault_run(fixture_tree, on_call, fault="throw [System.IO.IOException]::new('ERROR_NETNAME_DELETED')"):
    root=fixture_tree["root"]; png=root/"strip.png"; _write_png(png,b"original bytes")
    cache=_terra_env(fixture_tree)
    def mutation(text):
        assert _DIGEST_TICK in text, "digest seam moved; update this fixture mutation"
        return text.replace(_DIGEST_TICK,_digest_counter()+f" if ($global:hdc -eq {on_call}) {{ {fault} }}",1)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    return r,receipt,root


def test_a_digest_io_error_before_launch_is_a_typed_unreadable_image_path_error_with_no_child(fixture_tree):
    # r5 B2 (sol / ADV-A3): the digest taken when the hold is acquired used to let a raw IOException escape (untyped, no image-path- prefix).
    r,receipt,root=_digest_fault_run(fixture_tree,1)
    text=_failure_text(r,receipt)
    assert r.returncode==127,(r.returncode,text)
    assert "image-path-snapshot-unreadable" in text and "ERROR_NETNAME_DELETED" in text,text
    assert "image-snapshot-mutated" not in text,text
    assert not (root/"args.json").exists(), "a child was launched"


def test_a_digest_io_error_after_the_child_exits_is_unverifiable_never_a_false_mutation_claim(fixture_tree):
    # r5 B2: the same IOException on the post-exit re-read of an UNCHANGED snapshot used to be booked as `image-snapshot-mutated`.
    r,receipt,root=_digest_fault_run(fixture_tree,2)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and q["state"]=="failed",(r.returncode,text)
    assert "image-snapshot-unverifiable" in (q["failure"] or ""),q["failure"]
    assert "image-snapshot-mutated" not in (q["failure"] or ""),q["failure"]
    entry=q["imagePaths"][0]
    assert entry["consumedVerified"] is False and "ERROR_NETNAME_DELETED" in entry["consumedVerifyReason"],entry


def test_a_stalled_digest_read_before_launch_ends_as_a_timeout_inside_the_deadline(tmp_path):
    # r5 H1 (ADV-A2): the digest taken at hold time spends the lane budget. The seam sleeps past a 3 s limit after the first chunk is read.
    src=tmp_path/"src.png"; src.write_bytes(b"\x89PNG\r\n\x1a\nsource"); dest=tmp_path/"snap.png"
    r=_copy_harness(tmp_path,f"""
$clock = [System.Diagnostics.Stopwatch]::StartNew()
try {{ $null = Copy-ImageSnapshot -Source '{src}' -Dest '{dest}' -Clock $clock -LimitMs 3000; 'NO-ERROR' }}
catch {{ 'CAUGHT ' + $_.Exception.GetType().Name + ' ' + $_.Exception.Message }}
""",lambda block: block.replace(_DIGEST_TICK,"Start-Sleep -Milliseconds 3500",1))
    assert "CAUGHT TimeoutException image-digest-timeout" in r.stdout,(r.stdout,r.stderr)


def test_a_stalled_digest_read_after_the_child_exits_is_unverifiable_with_a_timeout_reason(fixture_tree):
    root=fixture_tree["root"]; png=root/"strip.png"; _write_png(png,b"original bytes")
    cache=_terra_env(fixture_tree)
    limit_anchor="    $verifyClock = [System.Diagnostics.Stopwatch]::StartNew()\n"
    def mutation(text):
        assert _DIGEST_TICK in text and limit_anchor in text, "fixture anchors moved"
        text=text.replace(limit_anchor,limit_anchor+"    $verifyLimitMs = 500\n",1)
        return text.replace(_DIGEST_TICK,_digest_counter()+" if ($global:hdc -eq 2) { Start-Sleep -Milliseconds 1500 }",1)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode!=0 and "image-snapshot-unverifiable" in (q["failure"] or ""),(r.returncode,q["failure"])
    entry=q["imagePaths"][0]
    assert entry["consumedVerified"] is False and entry["consumedVerifyReason"].startswith("timeout:"),entry


def test_a_held_snapshot_that_moved_from_the_path_codex_was_given_is_a_typed_failure(fixture_tree):
    root=fixture_tree["root"]; png=root/"strip.png"; _write_png(png,b"original bytes")
    cache=_terra_env(fixture_tree)
    def mutation(text):
        assert _AFTER_CHILD_EXIT_ANCHOR in text, "child-exit site moved"
        return text.replace(_AFTER_CHILD_EXIT_ANCHOR,_AFTER_CHILD_EXIT_ANCHOR+"if ($ImageAttachments.Count -gt 0) { $ImageAttachments[0].path = $ImageAttachments[0].path + '.elsewhere' }\n",1)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode!=0 and "image-snapshot-path-changed" in (q["failure"] or ""),(r.returncode,q["failure"])
    assert q["imagePaths"][0]["consumedVerified"] is False,q["imagePaths"]


_GAP_TICK = "# writer-closed-pre-hold-tick"
_COMPARE_LINE = "        if ($held.sha256 -ne $copySha -or $held.bytes -ne $total) {\n"


def _gap_run(tmp_path, neutralize_compare):
    # r5 H2 (Grok G5): a writer changes Dest AFTER the copy's writer handle is disposed and BEFORE the hold is acquired.
    src=tmp_path/"src.png"; src.write_bytes(b"\x89PNG\r\n\x1a\nsource"); dest=tmp_path/"snap.png"
    def mutation(block):
        assert _GAP_TICK in block and _COMPARE_LINE in block, "gap seam or comparison moved; update this fixture mutation"
        block=block.replace(_GAP_TICK,"[System.IO.File]::WriteAllBytes($Dest, [byte[]](1..40))",1)
        if neutralize_compare: block=block.replace(_COMPARE_LINE,"        if ($false) {\n",1)
        return block
    r=_copy_harness(tmp_path,f"""
$clock = [System.Diagnostics.Stopwatch]::StartNew()
$info = $null
try {{ $info = Copy-ImageSnapshot -Source '{src}' -Dest '{dest}' -Clock $clock -LimitMs 60000; 'NO-ERROR' }}
catch {{ 'CAUGHT ' + $_.Exception.GetType().Name + ' ' + $_.Exception.Message }}
'HOLD-RETURNED ' + ($null -ne $info -and $null -ne $info.Hold)
'DEST-EXISTS ' + [System.IO.File]::Exists('{dest}')
if ($null -ne $info -and $null -ne $info.Hold) {{ $info.Hold.Dispose() }}
""",mutation)
    return r


def test_a_write_between_the_writer_close_and_the_hold_open_is_image_snapshot_mutated_with_no_hold(tmp_path):
    r=_gap_run(tmp_path,False)
    assert "CAUGHT IOException image-snapshot-mutated" in r.stdout,(r.stdout,r.stderr)
    assert "HOLD-RETURNED False" in r.stdout and "DEST-EXISTS True" in r.stdout,(r.stdout,r.stderr)


def test_the_writer_close_gap_test_is_red_when_the_hold_comparison_is_deleted(tmp_path):
    # Proof that the test above bites: with the comparison neutralised the changed snapshot is returned as good.
    r=_gap_run(tmp_path,True)
    assert "NO-ERROR" in r.stdout and "HOLD-RETURNED True" in r.stdout,(r.stdout,r.stderr)


def test_the_largest_accepted_timeout_sec_does_not_overflow_the_child_wait(fixture_tree):
    # r5 A4: WaitForExit([int]$remainingMs) overflowed Int32 for -TimeoutSec above 2147483. r7: 2147483 is now the largest accepted
    # budget, and its full millisecond value fits one Int32 wait, so no native wait is ever clamped below the real deadline.
    assert 2147483*1000<=2**31-1<2147484*1000
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    cmd[cmd.index("-TimeoutSec")+1]="2147483"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)


@pytest.mark.parametrize("lane",["terra","sonnet"])
@pytest.mark.parametrize("value",["2147484","3000000"])
def test_a_timeout_sec_above_the_int32_millisecond_budget_is_refused_typed_before_any_receipt(fixture_tree,lane,value):
    # r7 (sol B3 / ADV-A3): -TimeoutSec 3000000 used to be accepted, then every native wait (WaitForExit and both image-read CancelAfter
    # sites) was clamped to Int32.MaxValue ms and the lane was booked timedOut/124 with ~852515 s of its budget unspent. The cap refuses it.
    root=fixture_tree["root"]
    cmd,env,receipt=prepare(fixture_tree,"normal",lane=lane)
    cmd[cmd.index("-TimeoutSec")+1]=value
    r=run_lane(cmd,env)
    assert r.returncode!=0 and "timeout-sec-too-large" in r.stderr,(r.returncode,r.stdout,r.stderr)
    assert not receipt.exists() and not (root/"child.json").exists() and not (root/"args.json").exists()


_RAW_JUNCTION_PS = r'''
param([string]$Link, [string]$NtTarget)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @"
using System; using System.Text; using System.Runtime.InteropServices; using Microsoft.Win32.SafeHandles;
public static class RawJunction {
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern SafeFileHandle CreateFileW(string n, uint access, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool DeviceIoControl(SafeFileHandle h, uint code, byte[] inBuf, int inSize, IntPtr outBuf, int outSize, out int ret, IntPtr ov);
  public static void Make(string link, string ntTarget) {
    System.IO.Directory.CreateDirectory(link);
    byte[] sub = Encoding.Unicode.GetBytes(ntTarget);
    int dataLen = 8 + sub.Length + 2 + 2;
    byte[] buf = new byte[8 + dataLen];
    BitConverter.GetBytes(0xA0000003u).CopyTo(buf, 0);
    BitConverter.GetBytes((ushort)dataLen).CopyTo(buf, 4);
    BitConverter.GetBytes((ushort)0).CopyTo(buf, 8);
    BitConverter.GetBytes((ushort)sub.Length).CopyTo(buf, 10);
    BitConverter.GetBytes((ushort)(sub.Length + 2)).CopyTo(buf, 12);
    BitConverter.GetBytes((ushort)0).CopyTo(buf, 14);
    sub.CopyTo(buf, 16);
    using (var h = CreateFileW(link, 0x40000000, 0, IntPtr.Zero, 3, 0x02000000 | 0x00200000, IntPtr.Zero)) {
      if (h.IsInvalid) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
      int ret;
      if (!DeviceIoControl(h, 0x000900A4, buf, buf.Length, IntPtr.Zero, 0, out ret, IntPtr.Zero)) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
    }
  }
}
"@
[RawJunction]::Make($Link, $NtTarget)
'''


def _mk_raw_junction(tmp_path, link, nt_target):
    # mklink /J and New-Item -ItemType Junction both normalize the target (a trailing '.' is dropped), so the keys' repro shape -- a junction
    # whose stored target is the NATIVE directory `judge.` -- is written directly with FSCTL_SET_REPARSE_POINT (no elevation needed).
    script=tmp_path/"raw-junction.ps1"; script.write_text(_RAW_JUNCTION_PS,encoding="ascii")
    r=subprocess.run([PWSH,"-NoLogo","-NoProfile","-NonInteractive","-File",str(script),"-Link",str(link),"-NtTarget",nt_target],capture_output=True,text=True,timeout=90)
    assert r.returncode==0,(r.stdout,r.stderr)


def test_a_run_dir_junction_to_a_native_trailing_dot_directory_never_certifies_the_ordinary_sibling_codex_reads(fixture_tree):
    # r7 (opus B1 = sol B2, r6 ADV-A1): -RunDir is a junction whose stored target is \??\<root>\judge. (a real directory named `judge.`),
    # and the ordinary sibling <root>\judge holds DIFFERENT bytes Q under the snapshot name. The snapshot P is written into `judge.`;
    # FinalPath stripped \\?\ and handed codex <root>\judge.\terra-001.image-01.png, which Win32 normalizes to <root>\judge\..., so codex
    # read Q while the held-digest compare certified P (consumedVerified=true). The stripped path must be canonical or the run is refused.
    root=fixture_tree["root"]; png=root/"strip.png"; _write_png(png,b"original bytes P")
    judge_dot="\\\\?\\"+str(root/"judge")+"."; os.mkdir(judge_dot)
    plain=root/"judge"; plain.mkdir()
    (plain/"terra-001.image-01.png").write_bytes(b"\x89PNG\r\n\x1a\n"+b"DIFFERENT bytes Q in the ordinary sibling")
    link=root/"judge-link"
    try:
        _mk_raw_junction(root,link,"\\??\\"+str(root/"judge")+".")
        cache=_terra_env(fixture_tree)
        cmd,env,_=prepare(fixture_tree,"normal",lane="terra")
        cmd[cmd.index("-RunDir")+1]=str(link)
        env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json")
        r=run_lane(cmd+["-ImagePaths",str(png)],env)
        receipt=link/"terra-001.receipt.json"
        text=_failure_text(r,receipt)
        if (root/"image-bytes.json").exists():
            seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
            entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
            assert not (entry.get("consumedVerified") is True and seen[0]["sha256"]!=entry["sha256"]), ("consumedVerified certified bytes the child did not read",entry,seen)
        assert r.returncode!=0 and "image-path-noncanonical" in text,(r.returncode,text)
        assert not (root/"args.json").exists(), "a non-canonical snapshot path must never reach the codex launch"
    finally:
        if link.exists(): os.rmdir(link)
        shutil.rmtree(judge_dot,ignore_errors=True)


@pytest.mark.parametrize("raw,expected",[
    ("\\\\?\\C:\\x\\judge\\terra-001.image-01.png","C:\\x\\judge\\terra-001.image-01.png"),
    ("\\\\?\\UNC\\srv\\share\\run\\terra-001.image-01.png","\\\\srv\\share\\run\\terra-001.image-01.png"),
    ("C:\\x\\run dir\\terra-001.image-01.png","C:\\x\\run dir\\terra-001.image-01.png"),
    ("\\\\?\\C:\\x\\judge.\\terra-001.image-01.png",None),
    ("\\\\?\\UNC\\srv\\share\\judge.\\terra-001.image-01.png",None),
    ("\\\\?\\C:\\x\\judge\\terra-001.image-01.png.",None),
])
def test_strip_verbatim_returns_only_a_path_win32_will_not_renormalize(tmp_path,raw,expected):
    # r7: the extracted check, DOS and UNC prefix-removal branches, with the keys' exact trailing-dot strings (no filesystem access).
    r=_copy_harness(tmp_path,f"""
try {{ 'OUT [' + [MlvImageSnap]::StripVerbatim('{raw}') + ']' }} catch {{ 'CAUGHT ' + $_.Exception.GetBaseException().GetType().Name + ' ' + $_.Exception.GetBaseException().Message }}
""")
    if expected is None:
        assert "CAUGHT IOException image-path-noncanonical" in r.stdout,(r.stdout,r.stderr)
    else:
        assert f"OUT [{expected}]" in r.stdout,(r.stdout,r.stderr)


@pytest.mark.parametrize("dirname,expanded,delayed",[
    ("%OS%","Windows_NT",False),("a^b","ab",False),("a&b",None,False),
    # r8 (ADV-A1): '!' is expanded by delayed expansion, which HKCU/HKLM Command Processor\DelayedExpansion=1 turns on for every batch file.
    # The fixture shim enables it itself (setlocal enabledelayedexpansion) so the registry is never touched; '(' / ')' are refused as a class.
    ("!OS!","Windows_NT",True),("a!b",None,True),("a(b",None,False),("a)b",None,False),
    # r9 (sol r8 B2): the shim enables it with an escaped spelling cmd.exe still obeys; r8 read it as off and certified bytes Q never read.
    ("!OS!","Windows_NT","setlocal enable^delayedexpansion"),
    # r10 (sol r9 B1, fable r9 B1): the shim forwards through '2>nul <extensionless inner>' and inner.cmd enables it before forwarding %*.
    ("!OS!","Windows_NT","2>nul-inner"),
])
def test_a_run_dir_cmd_would_rewrite_never_certifies_a_file_codex_did_not_read(fixture_tree,dirname,expanded,delayed):
    # r7 (sol B1): codex is launched through a .cmd shim that forwards %*, and ProcessStartInfo quotes an argument only when it has a space,
    # so cmd.exe expanded %OS% and dropped '^' in the -i path: codex read the sibling's bytes Q while the held snapshot P verified.
    # r12 (Dot improvement on c4f381a7, item 4): since r11 the codex child is a direct CreateProcess, never cmd.exe, so a path cmd.exe would
    # have rewritten reaches codex unchanged. The invariant is unchanged (never certify Q); what follows from it is now transport-exact:
    # with the plain shim the launch proceeds and the child reads P at the literal path; a shim that enables delayed expansion (or forwards
    # through a redirection) is not a launchable shape and is refused, typed, before launch. The %OS% row is the item-4 RED on c4f381a7.
    if delayed=="2>nul-inner":
        inner=fixture_tree["root"]/"inner"
        if " " in str(inner): pytest.skip("the unquoted extensionless target needs a space-free fixture path")
        (fixture_tree["root"]/"inner.cmd").write_text(f'@echo off\r\nsetlocal enabledelayedexpansion\r\n"{PWSH}" -NoProfile -NonInteractive -File "{fixture_tree["child"]}" %*\r\n',encoding="ascii")
        fixture_tree["shim"].write_text(f'@echo off\r\n2>nul {inner} %*\r\n',encoding="ascii")
    elif delayed:
        enable=delayed if isinstance(delayed,str) else "setlocal enabledelayedexpansion"
        fixture_tree["shim"].write_text(f'@echo off\r\n{enable}\r\n"{PWSH}" -NoProfile -NonInteractive -File "{fixture_tree["child"]}" %*\r\n',encoding="ascii")
    root=fixture_tree["root"]; png=root/"strip.png"; sha=_write_png(png,b"original bytes P")
    run_dir=root/dirname; run_dir.mkdir()
    if expanded:
        (root/expanded).mkdir(); (root/expanded/"terra-001.image-01.png").write_bytes(b"\x89PNG\r\n\x1a\n"+b"DIFFERENT bytes Q")
    cache=_terra_env(fixture_tree)
    cmd,env,_=prepare(fixture_tree,"normal",lane="terra")
    cmd[cmd.index("-RunDir")+1]=str(run_dir)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json"); env["OS"]="Windows_NT"
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    receipt=run_dir/"terra-001.receipt.json"
    text=_failure_text(r,receipt)
    if (root/"image-bytes.json").exists() and receipt.exists():
        seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
        entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
        assert not (entry.get("consumedVerified") is True and seen and seen[0]["sha256"]!=entry["sha256"]), ("consumedVerified certified bytes the child did not read",entry,seen)
    if delayed:
        assert r.returncode!=0 and "codex-shim-unsupported" in text,(r.returncode,text[-4000:])
        assert not (root/"args.json").exists(), "a shim cmd.exe would have to run must never reach the codex launch"
        return
    assert r.returncode==0,(r.returncode,text[-4000:])
    seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
    entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
    assert dirname in seen[0]["path"] and seen[0]["path"]==entry["path"],(entry,seen)
    assert entry["consumedVerified"] is True and seen[0]["sha256"]==entry["sha256"]==sha,(entry,seen)


# r8 (ADV-A1): the refused set is the class cmd.exe can rewrite in a %*-forwarded argument. '|', '<', '>' and '"' cannot be in a Windows file
# name, so they are proved on the extracted pattern; every file-name-legal character measured to survive the shim must still be accepted.
# '!' is in neither list: it is refused only when delayed expansion can be on (-RefuseBang / Test-CmdDelayedExpansion; tests below).
_CMD_REFUSED = ['%','^','&','|','<','>','(',')','"']
_CMD_SURVIVES = [' ','#','$',"'",'+','-','.',';','=','@','[',']','_','`','{','}','~','!']


@pytest.mark.parametrize("ch",_CMD_REFUSED+_CMD_SURVIVES)
def test_the_cmd_metacharacter_pattern_refuses_exactly_the_class_cmd_rewrites(tmp_path,ch):
    r=_copy_harness(tmp_path,f"""
$p = 'C:\\x\\a' + [string][char]{ord(ch)} + 'b\\terra-001.image-01.png'
'MATCH ' + ($p -match $IMAGE_CMD_META_PATTERN)
""")
    assert ("MATCH True" if ch in _CMD_REFUSED else "MATCH False") in r.stdout,(ch,r.stdout,r.stderr)


def _registry_delayed_expansion_on():
    # read-only. r9 (adversary A3 on 0da1f4ef): the EFFECTIVE setting, HKCU over HKLM, as cmd.exe /? states; the first hive holding the
    # value decides, so HKCU=0/HKLM=1 is off and the default-run-dir regression below runs instead of skipping.
    import winreg
    for hive in (winreg.HKEY_CURRENT_USER, winreg.HKEY_LOCAL_MACHINE):
        try:
            with winreg.OpenKey(hive, r"Software\Microsoft\Command Processor") as k:
                v=winreg.QueryValueEx(k, "DelayedExpansion")[0]
        except OSError: continue
        try: return int(v)!=0
        except (TypeError,ValueError): return True
    return False


def test_a_default_style_run_dir_with_a_bang_attaches_and_verifies_when_delayed_expansion_is_off(fixture_tree):
    # r8 iteration-2 adversary A1 (0f0450d7): the default -RunDir is under C:\!Layi Wkspc\MLV-App, and the unconditional '!' refusal made
    # every default image launch refuse its own snapshot. With delayed expansion off, cmd.exe passes '!' unchanged (probe-cmd-meta.txt), so
    # the launch must proceed and the child must read exactly the bytes the receipt certifies.
    if _registry_delayed_expansion_on(): pytest.skip("this host turns cmd.exe delayed expansion on; the refusal case is covered by the delayed-shim tests")
    root=fixture_tree["root"]; png=root/"strip.png"; sha=_write_png(png,b"original bytes P")
    run_dir=root/"!Layi Wkspc"/"run"; run_dir.mkdir(parents=True)
    cache=_terra_env(fixture_tree)
    cmd,env,_=prepare(fixture_tree,"normal",lane="terra")
    cmd[cmd.index("-RunDir")+1]=str(run_dir)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json")
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    assert r.returncode==0,(r.stdout,r.stderr)
    seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
    entry=json.loads((run_dir/"terra-001.receipt.json").read_text(encoding="utf-8"))["imagePaths"][0]
    assert "!" in entry["path"] and seen[0]["path"]==entry["path"],(entry,seen)
    assert entry["consumedVerified"] is True and seen[0]["sha256"]==entry["sha256"]==sha,(entry,seen)


def test_copy_image_snapshot_refuses_a_bang_only_when_told_to(tmp_path):
    src=tmp_path/"src.png"; src.write_bytes(b"\x89PNG\r\n\x1a\nsource"); d=tmp_path/"a!b"; d.mkdir()
    r=_copy_harness(tmp_path,f"""
$clock = [System.Diagnostics.Stopwatch]::StartNew()
foreach ($refuse in $true, $false) {{
  try {{ $s = Copy-ImageSnapshot -Source '{src}' -Dest ('{d}\\snap-' + $refuse + '.png') -Clock $clock -LimitMs 60000 -RefuseBang $refuse; 'OK ' + $refuse; $s.Hold.Dispose() }}
  catch {{ 'CAUGHT ' + $refuse + ' ' + $_.Exception.GetBaseException().Message }}
}}
""")
    assert "CAUGHT True image-path-bad-character:" in r.stdout and "OK False" in r.stdout,(r.stdout,r.stderr)


def _cmdline_harness(tmp_path, body):
    """Runs the Assert-CodexCommandLineFits block (between its BEGIN/END markers) alone in a fresh pwsh."""
    text=CANDIDATE.read_text(encoding="utf-8")
    a=text.index("# BEGIN Assert-CodexCommandLineFits"); b=text.index("# END Assert-CodexCommandLineFits")
    harness=tmp_path/"cmdline-harness.ps1"
    harness.write_text(text[a:b]+"\n$ErrorActionPreference = 'Stop'\n"+body,encoding="utf-8")
    return subprocess.run([PWSH,"-NoLogo","-NoProfile","-NonInteractive","-File",str(harness)],capture_output=True,text=True,timeout=90)


def test_the_command_line_length_is_exactly_what_dotnet_hands_createprocess(tmp_path):
    # r8 (ADV-A2): the bound is only sound if the computed length equals the real one. A child started through ProcessStartInfo.ArgumentList
    # reports its own GetCommandLineW() length; arguments cover empty, spaces, embedded quotes, trailing and quote-adjacent backslashes.
    probe=tmp_path/"cmdlen.py"
    probe.write_text("import ctypes\nf=ctypes.windll.kernel32.GetCommandLineW\nf.restype=ctypes.c_wchar_p\nprint('LEN',len(f()))\n",encoding="ascii")
    r=_cmdline_harness(tmp_path,f"""
$exe = '{sys.executable}'
$argv = @('-I', '{probe}', 'exec', '', 'a b', 'q"uote', 'C:\\dir with space\\', 'C:\\x\\\\"y', 'tail\\\\', 'plain\\path', ([string][char]0x3000 + 'ideographic'))
$psi = [Diagnostics.ProcessStartInfo]::new($exe); foreach ($a in $argv) {{ [void]$psi.ArgumentList.Add($a) }}
$psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true
$p = [Diagnostics.Process]::Start($psi); $o = $p.StandardOutput.ReadToEnd(); $p.WaitForExit()
$o.Trim()
'CALC ' + (Get-NativeCommandLineLength -Exe $exe -Argv $argv)
""")
    real=re.search(r"LEN (\d+)",r.stdout); calc=re.search(r"CALC (\d+)",r.stdout)
    assert real and calc,(r.stdout,r.stderr)
    assert int(real.group(1))==int(calc.group(1)),(r.stdout,r.stderr)


def test_the_codex_command_line_bound_refuses_one_character_past_the_shim_limit(tmp_path):
    # r8 (ADV-A2) boundary: through 'C:\\x\\codex.cmd' (14 chars) the limit is 8191-(14+512)=7665. "<exe>" + ' exec' + ' ' + k x's = 22+k.
    r=_cmdline_harness(tmp_path,"""
$exe = 'C:\\x\\codex.cmd'
foreach ($k in 7643, 7644) {
  try { 'FITS ' + $k + ' ' + (Assert-CodexCommandLineFits -Exe $exe -Argv @('exec', ('x' * $k)) -ImageCount 3) }
  catch { 'REFUSED ' + $k + ' ' + $_.Exception.Message }
}
try { 'FITS-NOIMG ' + (Assert-CodexCommandLineFits -Exe $exe -Argv @('exec', ('x' * 7644))) } catch { 'REFUSED-NOIMG ' + $_.Exception.Message }
try { 'FITS-NATIVE ' + (Assert-CodexCommandLineFits -Exe 'C:\\x\\codex.exe' -Argv @('exec', ('x' * 7644)) -ImageCount 3) } catch { 'REFUSED-NATIVE ' + $_.Exception.Message }
""")
    out=r.stdout
    assert "FITS 7643 7665" in out,(out,r.stderr)
    assert "REFUSED 7644 image-args-too-long: the codex command line would be 7666 characters with 3 image(s)" in out,(out,r.stderr)
    assert "REFUSED-NOIMG codex-args-too-long:" in out,(out,r.stderr)
    assert "FITS-NATIVE 7666" in out,(out,r.stderr)


def test_the_shim_reserve_covers_the_shims_own_literal_text(tmp_path):
    # r10 fix iteration 1 (adversary A2 on b04222df): a shim with 1001 literal spaces before %* forwards a line ~1000 characters longer than
    # the fixed 512 reserve allowed for, so cmd.exe refused after launch. The reserve is now at least the shim's own text.
    shim=tmp_path/"codex.cmd"; shim.write_bytes(('@echo off\r\nC:\\pins\\codex.exe'+' '*1001+'%*\r\n').encode("ascii"))
    r=_cmdline_harness(tmp_path,f"""
$exe = '{shim}'
$text = [IO.File]::ReadAllText($exe)
$l1 = Get-NativeCommandLineLength -Exe $exe -Argv @('exec', 'x')
function Try-K($label, $k) {{
  try {{ $label + ' FITS ' + (Assert-CodexCommandLineFits -Exe $exe -Argv @('exec', ('x' * $k)) -DelayedExpansion $false) }} catch {{ $label + ' REFUSED ' + $_.Exception.Message }}
}}
Try-K 'old-edge' (8191 - ($exe.Length + 512) - $l1 + 1)
Try-K 'new-edge' (8191 - ($exe.Length + $text.Length) - $l1 + 1)
Try-K 'new-past' (8191 - ($exe.Length + $text.Length) - $l1 + 2)
""")
    out=r.stdout
    assert "old-edge REFUSED codex-args-too-long:" in out,(out,r.stderr)
    assert "new-edge FITS " in out,(out,r.stderr)
    assert "new-past REFUSED codex-args-too-long:" in out,(out,r.stderr)


def test_the_shim_bound_charges_every_forwarding_of_the_arguments(tmp_path):
    # r10 fix iteration 2 (adversary A2 on b0a71c84): 'codex.exe %* %*' puts the arguments on its line twice, so a line counted at 4939 became
    # 9851 after launch. The counted length is charged once per %* / %1-%9 reference in the shim text.
    shim=tmp_path/"codex.cmd"; shim.write_bytes(b'@echo off\r\nC:\\pins\\codex.exe %* %*\r\n')
    r=_cmdline_harness(tmp_path,f"""
$exe = '{shim}'
$limit = 8191 - ($exe.Length + 512)
$l1 = Get-NativeCommandLineLength -Exe $exe -Argv @('exec', 'x')
function Try-K($label, $k) {{
  try {{ $label + ' FITS ' + (Assert-CodexCommandLineFits -Exe $exe -Argv @('exec', ('x' * $k)) -ImageCount 1 -DelayedExpansion $false) }} catch {{ $label + ' REFUSED ' + $_.Exception.Message }}
}}
$kHalf = [int][Math]::Floor($limit / 2) - $l1 + 1
Try-K 'half' $kHalf
Try-K 'past-half' ($kHalf + 1)
Try-K 'once-edge' ($limit - $l1 + 1)
""")
    out=r.stdout
    assert "half FITS " in out,(out,r.stderr)
    assert "past-half REFUSED image-args-too-long:" in out,(out,r.stderr)
    assert "once-edge REFUSED image-args-too-long:" in out,(out,r.stderr)


def test_the_codex_command_line_bound_refuses_an_argument_cmd_would_expand(tmp_path):
    # r8 iteration 2 (adversary A1 on 7ba1883b): the length was counted BEFORE cmd.exe expanded %NAME% (and, with delayed expansion, !NAME!),
    # so `-ModelOverride '%PAD%'` measured 332 characters and became 8419. Through a shim such an argument is refused; a native exe is not.
    r=_cmdline_harness(tmp_path,"""
$shim = 'C:\\x\\codex.cmd'
function Try-Fits($label, $exe, $argv, $delayed) {
  try { $label + ' FITS ' + (Assert-CodexCommandLineFits -Exe $exe -Argv $argv -ImageCount 1 -DelayedExpansion $delayed) } catch { $label + ' REFUSED ' + $_.Exception.Message }
}
Try-Fits 'pct' $shim @('exec', '-m', '%MLV_ADV_PAD%') $false
Try-Fits 'pct-delayed' $shim @('exec', '-o', 'C:\\run\\a%b\\terra-001.last.txt') $true
Try-Fits 'bang-delayed' $shim @('exec', '-o', 'C:\\!Layi Wkspc\\run\\terra-001.last.txt') $true
Try-Fits 'bang-plain' $shim @('exec', '-o', 'C:\\!Layi Wkspc\\run\\terra-001.last.txt') $false
Try-Fits 'native' 'C:\\x\\codex.exe' @('exec', '-m', '%MLV_ADV_PAD%') $true
""")
    out=r.stdout
    assert "pct REFUSED codex-arg-cmd-expansion: the codex argument '%MLV_ADV_PAD%'" in out,(out,r.stderr)
    assert "pct-delayed REFUSED codex-arg-cmd-expansion:" in out,(out,r.stderr)
    assert "bang-delayed REFUSED codex-arg-cmd-expansion:" in out,(out,r.stderr)
    assert "bang-plain FITS " in out,(out,r.stderr)
    assert "native FITS " in out,(out,r.stderr)


def test_delayed_expansion_is_detected_from_the_shim_itself(tmp_path):
    on=tmp_path/"on.cmd"; on.write_text('@echo off\r\nsetlocal EnableDelayedExpansion\r\n"x.exe" %*\r\n',encoding="ascii")
    plain=tmp_path/"plain.cmd"; plain.write_text('@echo off\r\n"x.exe" %*\r\n',encoding="ascii")
    r=_cmdline_harness(tmp_path,f"""
'ON ' + (Test-CmdDelayedExpansion -Shim '{on}')
'PLAIN ' + (Test-CmdDelayedExpansion -Shim '{plain}')
'MISSING ' + (Test-CmdDelayedExpansion -Shim '{tmp_path / "absent.cmd"}')
""")
    assert "ON True" in r.stdout and "MISSING True" in r.stdout,(r.stdout,r.stderr)
    assert re.search(r"PLAIN (True|False)",r.stdout),(r.stdout,r.stderr)


# r9: the registry is never read or written by these tests. Get-ItemProperty is shadowed by a script function (a PowerShell function wins over
# the cmdlet of the same name) that answers from $MockReg; 'absent' means the key exists without a DelayedExpansion value. The mock answers
# both the r8 call shape (-Name DelayedExpansion, throws when absent) and the r9 one (whole key, value missing), so the RED is behavioural.
_REG_MOCK = """
$MockReg = @{{ 'HKCU:' = {hkcu}; 'HKLM:' = {hklm} }}
function Get-ItemProperty {{
  [CmdletBinding()] param([string]$LiteralPath, [string[]]$Name)
  $v = $MockReg[$LiteralPath.Substring(0, 5)]
  if ($Name) {{
    if ($null -eq $v) {{ throw [System.Management.Automation.PSArgumentException]::new('Property DelayedExpansion does not exist') }}
    return [pscustomobject]@{{ DelayedExpansion = $v }}
  }}
  if ($null -eq $v) {{ return [pscustomobject]@{{ EnableExtensions = 1 }} }}
  return [pscustomobject]@{{ EnableExtensions = 1; DelayedExpansion = $v }}
}}
"""
_PLAIN_SHIM = '@echo off\r\n"x.exe" %*\r\n'


def _detect(tmp_path, shim_text, hkcu="$null", hklm="$null", pre="", wd=""):
    shim=tmp_path/"shim.cmd"; shim.write_bytes(shim_text.encode("ascii"))
    call=f"Test-CmdDelayedExpansion -Shim '{shim}'"+(f" -WorkingDirectory '{wd}'" if wd else "")
    r=_cmdline_harness(tmp_path,_REG_MOCK.format(hkcu=hkcu,hklm=hklm)+pre+f"\n'DETECTED ' + ({call})\n")
    m=re.search(r"DETECTED (True|False)",r.stdout)
    assert m,(r.stdout,r.stderr)
    return m.group(1)=="True"


@pytest.mark.parametrize("hkcu,hklm,expected",[
    # sol r8 B1 / fable r8 hardening 2: cmd.exe /? "The user specific setting takes precedence over the machine setting."
    ("[int]0","[int]1",False),("[int]1","[int]0",True),("[int]0","[int]0",False),
    ("$null","[int]1",True),("[int]1","$null",True),("$null","$null",False),
    # a value cmd.exe would not read as a DWORD is unknowable: fail closed.
    ("'0'","[int]0",True),
])
def test_registry_delayed_expansion_is_the_effective_setting_hkcu_over_hklm(tmp_path,hkcu,hklm,expected):
    assert _detect(tmp_path,_PLAIN_SHIM,hkcu,hklm) is expected


@pytest.mark.parametrize("shim_text",[
    '@echo off\r\nrem EnableDelayedExpansion is disabled\r\n"x.exe" %*\r\n',
    '@echo off\r\n@REM setlocal EnableDelayedExpansion\r\n"x.exe" %*\r\n',
    '@echo off\r\n:: cmd /v:on was removed\r\n"x.exe" %*\r\n',
    # measured on this host: rem and :: swallow a '&' on their own line, so this never runs.
    '@echo off\r\nrem x & setlocal enabledelayedexpansion\r\n"x.exe" %*\r\n',
    '@echo off\r\nsetlocal DisableDelayedExpansion\r\ncmd.exe /v:off /c "x.exe" %*\r\n',
    # measured: '/v:offx' and '/V:OFF' leave it off (cmd.exe reads the '/v:off' prefix)
    '@echo off\r\ncmd.exe /V:OFF /c "x.exe" %*\r\n',
    '@echo off\r\ncmd.exe /v:offx /c "x.exe" %*\r\n',
    # forwarded positional references are static: %*, %1, %~dp0
    '@echo off\r\n"%~dp0x.exe" %1 %*\r\n',
    # r10: a redirection before or after a native target is still off (the target is what runs); '2>&1' is not a command separator
    '@echo off\r\n2>nul "x.exe" %*\r\n',
    '@echo off\r\n>nul 2>&1 C:\\x.exe %*\r\n',
    '@echo off\r\n"x.exe" %* 2>&1\r\n',
    # r10 fix iteration 1: a nested cmd.exe whose /c command line is a native target is still off
    '@echo off\r\nC:\\Windows\\System32\\cmd.exe /d /c C:\\x.exe %*\r\n',
    '@echo off\r\ncmd.exe /d /s /c "x.exe" %*\r\n',
])
def test_comment_lines_and_disabling_spellings_do_not_turn_delayed_expansion_on(tmp_path,shim_text):
    # sol r8 B1: both hives 0 plus a harmless comment refused every default C:\!Layi Wkspc run dir.
    assert _detect(tmp_path,shim_text,"[int]0","[int]0") is False


_NPM_SHIM=('@ECHO off\r\nGOTO start\r\n:find_dp0\r\nSET dp0=%~dp0\r\nEXIT /b\r\n:start\r\nSETLOCAL\r\nCALL :find_dp0\r\n\r\n'
           'IF EXIST "%dp0%\\node.exe" (\r\n  SET "_prog=%dp0%\\node.exe"\r\n) ELSE (\r\n  SET "_prog=node"\r\n  SET PATHEXT=%PATHEXT:;.JS;=;%\r\n)\r\n\r\n'
           'endLocal & goto #_undefined_# 2>NUL || title %COMSPEC% & "%_prog%"  "%dp0%\\node_modules\\@openai\\codex\\bin\\codex.js" %*\r\n')


def test_the_real_npm_codex_shim_shape_reads_as_delayed_expansion_off(tmp_path):
    # the template is recognised by its exact text; node.exe beside the shim is what it runs.
    (tmp_path/"node.exe").write_bytes(b"MZ")
    assert _detect(tmp_path,_NPM_SHIM,"[int]0","[int]0") is False


@pytest.mark.parametrize("first,expected",[("node.exe",False),("node.com",False),("node.cmd",True),("node.bat",True),(None,True)])
def test_the_npm_shim_is_off_only_when_the_node_it_runs_is_native(tmp_path,first,expected):
    # r9 fix iteration 1: without node.exe beside the shim the template runs the first 'node' cmd.exe finds (working directory, then PATH).
    # A node.cmd/.bat would re-parse the forwarded arguments under its own settings; no node at all is unknowable. Both fail closed.
    wd=tmp_path/"wd"; wd.mkdir(); p1=tmp_path/"p1"; p1.mkdir(); p2=tmp_path/"p2"; p2.mkdir()
    if first: (p1/first).write_bytes(b"x")
    (p2/"node.exe").write_bytes(b"MZ") if first else None
    pre=f"\n$env:PATH = '{p1};{p2}'; $env:PATHEXT = '.COM;.EXE;.BAT;.CMD;.JS'\n"
    if first is None: pre=f"\n$env:PATH = '{p1}'; $env:PATHEXT = '.COM;.EXE;.BAT;.CMD;.JS'\n"
    assert _detect(tmp_path,_NPM_SHIM,"[int]0","[int]0",pre=pre,wd=str(wd)) is expected


def test_the_npm_shim_searches_the_working_directory_first(tmp_path):
    wd=tmp_path/"wd"; wd.mkdir(); (wd/"node.cmd").write_bytes(b"x"); p1=tmp_path/"p1"; p1.mkdir(); (p1/"node.exe").write_bytes(b"MZ")
    pre=f"\n$env:PATH = '{p1}'; $env:PATHEXT = '.COM;.EXE;.BAT;.CMD'\n"
    assert _detect(tmp_path,_NPM_SHIM,"[int]0","[int]0",pre=pre,wd=str(wd)) is True
    assert _detect(tmp_path,_NPM_SHIM,"[int]0","[int]0",pre=pre) is False


def test_the_npm_shim_is_on_when_only_the_working_directory_holds_a_native_node(tmp_path):
    # r9 adversary A2 on 353df92c: with NoDefaultCurrentDirectoryInExePath set, cmd.exe skips the working directory and runs PATH's
    # node.cmd. Both searches (with and without the working directory) must find a native node.
    wd=tmp_path/"wd"; wd.mkdir(); (wd/"node.exe").write_bytes(b"MZ"); adv=tmp_path/"adv"; adv.mkdir(); (adv/"node.cmd").write_bytes(b"x")
    pre=f"\n$env:PATH = '{adv}'; $env:PATHEXT = '.COM;.EXE;.BAT;.CMD'; $env:NoDefaultCurrentDirectoryInExePath = '1'\n"
    assert _detect(tmp_path,_NPM_SHIM,"[int]0","[int]0",pre=pre,wd=str(wd)) is True


@pytest.mark.parametrize("entry,parent_rel,child_rel",[
    # sol r9 B2: the launcher process (parent) sits in 'producer' and holds node.exe at the entry; the codex child runs in WorkDir 'child'
    # and holds node.cmd there. r9 resolved the relative entry with File.Exists, i.e. against the PARENT's directory, and read OFF.
    ("rel","rel","rel"),
    (".\\bin","bin","bin"),
    ("..\\bin","..\\bin","..\\bin"),
    # '.' is the child's working directory, which the with-working-directory search already reaches first; kept as a class row
    (".","",""),
    # an empty entry is unknowable too: refused, not dropped
    ("","",None),
])
def test_the_npm_shim_native_node_exemption_refuses_a_relative_path_entry(tmp_path,entry,parent_rel,child_rel):
    # r10 (sol r9 B2): only ABSOLUTE PATH entries may grant the exemption; a relative or empty entry reached before the hit makes it
    # unavailable (ON) with a typed warning, resolved against neither directory. The filesystem boundary is the process directory:
    # [IO.Directory]::SetCurrentDirectory moves the parent to 'producer' while -WorkingDirectory names the child's 'child'.
    producer=tmp_path/"p"/"producer"; child=tmp_path/"child"; ok=tmp_path/"ok"
    for d in (producer,child,ok): d.mkdir(parents=True)
    (producer/parent_rel).mkdir(parents=True,exist_ok=True); (producer/parent_rel/"node.exe").write_bytes(b"MZ")
    if child_rel is not None:
        (child/child_rel).mkdir(parents=True,exist_ok=True); (child/child_rel/"node.cmd").write_bytes(b"@setlocal enabledelayedexpansion\r\n")
    (ok/"node.exe").write_bytes(b"MZ")
    path=f"{entry};{ok}"
    pre=(f"\n[System.IO.Directory]::SetCurrentDirectory('{producer}'); $env:PATH = '{path}'; $env:PATHEXT = '.EXE;.CMD'\n"
         "Remove-Item Env:NoDefaultCurrentDirectoryInExePath -ErrorAction SilentlyContinue\n")
    assert not (tmp_path/"node.exe").exists()
    assert _detect(tmp_path,_NPM_SHIM,"[int]0","[int]0",pre=pre,wd=str(child)) is True
    # the same layout with only absolute entries is still off (the real shims on this host have only absolute PATH entries); for '.' the
    # child's node.cmd sits in the working directory itself, which the with-working-directory search reaches first, so it stays on
    if child_rel!="": assert _detect(tmp_path,_NPM_SHIM,"[int]0","[int]0",pre=pre.replace(f"'{path}'",f"'{ok}'"),wd=str(child)) is False


def test_the_npm_shim_relative_path_refusal_is_typed(tmp_path):
    ok=tmp_path/"ok"; ok.mkdir(); (ok/"node.exe").write_bytes(b"MZ")
    shim=tmp_path/"shim.cmd"; shim.write_bytes(_NPM_SHIM.encode("ascii"))
    r=_cmdline_harness(tmp_path,_REG_MOCK.format(hkcu="[int]0",hklm="[int]0")+
        f"\n$env:PATH = 'rel;{ok}'; $env:PATHEXT = '.EXE;.CMD'\n'DETECTED ' + (Test-CmdDelayedExpansion -Shim '{shim}' -WorkingDirectory '{tmp_path}' 3>&1 | Out-String)\n")
    assert "npm-shim-node-path-relative:" in r.stdout and "'rel'" in r.stdout and "True" in r.stdout,(r.stdout,r.stderr)


@pytest.mark.parametrize("shim_text",[
    # sol r8 B2 (measured: cmd.exe removed the caret and expanded !OS! to Windows_NT)
    '@echo off\r\nsetlocal enable^delayedexpansion\r\n"x.exe" %*\r\n',
    '@echo off\r\ncmd /v:o^n /c "x.exe" %*\r\n',
    # fable r8 hardening 2: a bare /V, and the other spellings of the switch
    '@echo off\r\ncmd /V /c "x.exe" %*\r\n',
    '@echo off\r\n%COMSPEC% /V:ON /c "x.exe" %*\r\n',
    '@echo off\r\ncmd/v /c "x.exe" %*\r\n',
    '@echo off\r\nsetlocal ^^^\r\nenabledelayedexpansion\r\n"x.exe" %*\r\n',
    # a comment line continued onto a live line is not a comment (measured: 'rem x ^' did not swallow the setlocal)
    '@echo off\r\nrem x ^\r\nsetlocal enabledelayedexpansion\r\n"x.exe" %*\r\n',
    # arguments built at run time cannot be read statically (measured: 'setlocal %E%' turned it on)
    '@echo off\r\nset E=enabledelayed\r\nsetlocal %E%expansion\r\n"x.exe" %*\r\n',
    # r9 adversary A1 on 0da1f4ef: every /v switch but '/v:off...' turns it on (measured /von /v1 /voff /v:of on)
    '@echo off\r\ncmd /von /c node C:\\pins\\codex.js %*\r\n',
    '@echo off\r\ncmd /v1 /c "x.exe" %*\r\n',
    '@echo off\r\ncmd /vfoo /c "x.exe" %*\r\n',
    '@echo off\r\ncmd /voff /c "x.exe" %*\r\n',
    '@echo off\r\ncmd /v:of /c "x.exe" %*\r\n',
    # r9 adversary A2 on 0da1f4ef: a command built at run time, and its siblings (for variables, call, start, a nested batch file)
    '@echo off\r\nset E=enabledelayed\r\nset L=set\r\n%L%local %E%expansion\r\nnode C:\\pins\\codex.js %*\r\n',
    '@echo off\r\nfor %%s in (setlocal) do %%s enabledelayed%%xpansion\r\n"x.exe" %*\r\n',
    '@echo off\r\ncall :go %*\r\nexit /b\r\n:go\r\n"x.exe" %*\r\n',
    '@echo off\r\nstart /b /wait "" "x.exe" %*\r\n',
    '@echo off\r\n"C:\\tools\\inner.bat" %*\r\n',
    '@echo off\r\n%COMSPEC% /c "x.exe" %*\r\n',
    # the npm template is OFF only by its exact text: one changed character makes it an ordinary shim, read with the dynamic rule
    _NPM_SHIM.replace('title %COMSPEC%','title %X%'),
    # r9 adversary A1 on 353df92c: an extensionless target resolves to inner.cmd, which enables it before forwarding; and its siblings
    # (a bare program name, an if/else whose inner command is not at the segment start)
    '@echo off\r\nC:\\pins\\inner %*\r\n',
    '@echo off\r\nnode C:\\pins\\codex.js %*\r\n',
    '@echo off\r\nif exist "C:\\x.exe" C:\\pins\\inner %*\r\n',
    # r10 (sol r9 B1, fable r9 B1): cmd.exe runs the command after a leading redirection, so the r9 skip of a redirection-led segment read
    # these as off. Each is red on 7a695393. The class: every redirection spelling and '@' before an extensionless, bare or batch target.
    '@echo off\r\n>nul C:\\pins\\inner %*\r\n',
    '@echo off\r\n2>nul C:\\pins\\inner %*\r\n',
    '@echo off\r\n>>nul C:\\pins\\inner %*\r\n',
    '@echo off\r\n1>nul C:\\pins\\inner %*\r\n',
    '@echo off\r\n>nul 2>&1 C:\\pins\\inner %*\r\n',
    '@echo off\r\n@2>nul node %*\r\n',
    '@echo off\r\n> nul C:\\pins\\inner %*\r\n',
    '@echo off\r\n2>"C:\\log dir\\x.txt" C:\\pins\\inner %*\r\n',
    '@echo off\r\n<nul C:\\pins\\inner %*\r\n',
    # r10 fail-closed default: a redirection target or command token this reading cannot parse is ON, not skipped
    '@echo off\r\n>nul,C:\\pins\\inner C:\\a.exe %*\r\n',
    '@echo off\r\nC:\\pins\\inner,C:\\a.exe %*\r\n',
    '@echo off\r\n"C:\\a.exe"C:\\pins\\inner %*\r\n',
    '@echo off\r\n>\r\nC:\\a.exe %*\r\n',
    # r10: a shim that runs no native program is not positively recognised (fable r9 note: a 0-byte shim read as off)
    '',
    '@echo off\r\n',
    # r10 fix iteration 1 (adversary A1 on b04222df): a native cmd.exe runs ANOTHER command line; its /c or /k text is classified too
    '@echo off\r\nC:\\Windows\\System32\\cmd.exe /d /c C:\\pins\\inner %*\r\n',
    '@echo off\r\ncmd.exe /k C:\\pins\\inner %*\r\n',
    '@echo off\r\ncmd.exe /c "C:\\pins\\inner" %*\r\n',
    '@echo off\r\ncmd.exe /c 2>nul C:\\pins\\inner %*\r\n',
    '@echo off\r\ncmd.exe /c "x.exe & C:\\pins\\inner" %*\r\n',
    '@echo off\r\ncmd.exe /c ""C:\\a b\\x.exe" %*"\r\n',
    '@echo off\r\ncmd.exe /d %*\r\n',
    '@echo off\r\ncmd.exe /c cmd.exe /c cmd.exe /c x.exe %*\r\n',
    # r10 fix iteration 2 (adversary A1 on b0a71c84): a quoted internal name is looked up on PATH ('"setlocal" %*' runs setlocal.cmd)
    '@echo off\r\n"setlocal" %*\r\nC:\\pins\\codex.exe %*\r\n',
    '@echo off\r\n"echo" x\r\nC:\\pins\\codex.exe %*\r\n',
    '@echo off\r\n2>nul "cd" x\r\nC:\\pins\\codex.exe %*\r\n',
])
def test_every_spelling_cmd_parses_as_enabling_delayed_expansion_is_detected(tmp_path,shim_text):
    assert _detect(tmp_path,shim_text,"[int]0","[int]0") is True


def test_a_model_override_cmd_would_expand_past_the_limit_is_refused_before_the_codex_child_starts(fixture_tree):
    # r8 iteration 2 (adversary A1 on 7ba1883b), the adversary's own input: an 8100-character variable named in -ModelOverride.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_ADV_PAD"]="x"*8100
    r=run_lane(cmd+["-ModelOverride","%MLV_ADV_PAD%","-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    # r12 (Dot improvement on c4f381a7, item 4): the codex child is a direct CreateProcess, so nothing expands '%MLV_ADV_PAD%': codex receives
    # the literal 13 characters that were counted, never the 8100-character value. Refusing it (codex-arg-cmd-expansion) was a cmd.exe rule.
    assert (root/"args.json").exists(),(r.returncode,text[-4000:])
    argv=json.loads((root/"args.json").read_text(encoding="utf-8-sig"))
    assert "%MLV_ADV_PAD%" in argv and not any("x"*100 in a for a in argv),argv


def test_a_run_dir_with_a_bang_is_refused_for_every_codex_argument_when_the_shim_runs_delayed_expansion(fixture_tree):
    # r8 iteration 2, sibling class (-o <RunDir>\...last.txt): no image at all, a RunDir 'run!x' and a shim with delayed expansion on.
    fixture_tree["shim"].write_text(f'@echo off\r\nsetlocal enabledelayedexpansion\r\n"{PWSH}" -NoProfile -NonInteractive -File "{fixture_tree["child"]}" %*\r\n',encoding="ascii")
    root=fixture_tree["root"]; run_dir=root/"run!x"; run_dir.mkdir()
    cache=_terra_env(fixture_tree)
    cmd,env,_=prepare(fixture_tree,"normal",lane="terra")
    cmd[cmd.index("-RunDir")+1]=str(run_dir)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd,env)
    text=_failure_text(r,run_dir/"terra-001.receipt.json")
    # r12: the delayed-expansion shim is not a launchable shape (it needs cmd.exe), so it is refused, typed, at resolution, which now runs
    # before every probe and every argument bound.
    assert r.returncode!=0 and "codex-shim-unsupported" in text,(r.returncode,text[-4000:])
    assert not (root/"args.json").exists()


# r11 (sol r10 B1, sol r10 B2, fable r10 B1; hub step E): the codex child is never a cmd.exe running the shim. The npm template launches
# its native node + script, a strict one-line shim launches the program it names, and every other shim is refused, typed, before launch.
def _bang_run_dir_case(fixture_tree):
    root=fixture_tree["root"]; png=root/"strip.png"; sha=_write_png(png,b"original bytes P")
    run_dir=root/"!OS!"; run_dir.mkdir()
    (root/"Windows_NT").mkdir(); (root/"Windows_NT"/"terra-001.image-01.png").write_bytes(b"\x89PNG\r\n\x1a\n"+b"DIFFERENT bytes Q")
    return root,png,sha,run_dir


def _assert_never_q_read_p_certified(root, run_dir):
    receipt=run_dir/"terra-001.receipt.json"
    if (root/"image-bytes.json").exists() and receipt.exists():
        seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
        entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
        assert not (entry.get("consumedVerified") is True and seen and seen[0]["sha256"]!=entry["sha256"]), ("consumedVerified certified bytes the child did not read",entry,seen)


def test_r11_sol_b1_a_shim_side_expansion_is_refused_typed_before_launch(fixture_tree):
    # sol r10 B1: 'C:\pins\codex.exe %PAD% %*' with PAD = 7800 spaces measured 1,109 characters before launch and 8,903 after cmd.exe expanded
    # the shim line, so cmd.exe refused AFTER launch. Here the fixture shim carries the same %PAD% reference in front of %*.
    fixture_tree["shim"].write_text(f'@echo off\r\n"{PWSH}" -NoProfile -NonInteractive -File "{fixture_tree["child"]}" %PAD% %*\r\n',encoding="ascii")
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["PAD"]=" "*7800
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and "codex-shim-unsupported" in text and "%PAD%" in text,(r.returncode,text[-4000:])
    assert not (root/"args.json").exists(), "a shim whose own text expands must be refused before the codex child starts"


def test_r11_fable_b1_a_redirection_glued_to_the_command_token_never_certifies_a_file_codex_did_not_read(fixture_tree):
    # fable r10 B1: 'C:\pins\inner>nul.exe %*' read as the native 'inner>nul.exe'; cmd.exe runs inner.cmd, which enables delayed expansion, and
    # codex opened the Windows_NT sibling Q while held P certified. The shim must be refused, typed, before launch. End to end this uses
    # fable's '<nul.exe' sibling: '>nul.exe' also swallows the pre-launch 'codex mcp list' answer, which refuses the lane earlier for
    # another reason; the literal '>nul.exe' row is in test_r11_every_shim_outside_the_two_launchable_shapes_is_refused_typed.
    if _registry_delayed_expansion_on(): pytest.skip("this host turns cmd.exe delayed expansion on, so every '!' path is refused before this shape matters")
    inner=fixture_tree["root"]/"inner"
    if " " in str(inner): pytest.skip("the unquoted glued target needs a space-free fixture path")
    (fixture_tree["root"]/"inner.cmd").write_text(f'@echo off\r\nsetlocal enabledelayedexpansion\r\n"{PWSH}" -NoProfile -NonInteractive -File "{fixture_tree["child"]}" %*\r\n',encoding="ascii")
    fixture_tree["shim"].write_text(f'@echo off\r\n{inner}<nul.exe %*\r\n',encoding="ascii")
    root,png,sha,run_dir=_bang_run_dir_case(fixture_tree)
    cache=_terra_env(fixture_tree)
    cmd,env,_=prepare(fixture_tree,"normal",lane="terra")
    cmd[cmd.index("-RunDir")+1]=str(run_dir)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json"); env["OS"]="Windows_NT"
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    _assert_never_q_read_p_certified(root,run_dir)
    text=_failure_text(r,run_dir/"terra-001.receipt.json")
    assert r.returncode!=0 and "codex-shim-unsupported" in text,(r.returncode,text[-4000:])
    assert not (root/"args.json").exists()


_PROC_START_CODEX = "    $proc = [Diagnostics.Process]::Start($psi)\n}\n"


def _swap_shim_mutation(fixture_tree, anchor, before):
    swapped=f'@echo off\r\nsetlocal enabledelayedexpansion\r\n"{PWSH}" -NoProfile -NonInteractive -File "{fixture_tree["child"]}" %*\r\n'
    swap=(f"[System.IO.File]::WriteAllText('{str(fixture_tree['shim']).replace(chr(39),chr(39)*2)}', "
          f"'{swapped.replace(chr(39),chr(39)*2)}'.Replace('\\r\\n', [string][char]13 + [char]10))\n")
    def mutation(text):
        assert text.count(anchor)==1, "launch anchor moved; update this fixture mutation"
        return text.replace(anchor, (swap+anchor) if before else (anchor+swap))
    return mutation


def test_r11_sol_b2_a_shim_replaced_after_inspection_never_certifies_a_file_codex_did_not_read(fixture_tree):
    # sol r10 B2: a safe shim is inspected (delayed expansion off, so '!' is permitted in the snapshot path), then replaced by one that enables
    # delayed expansion just before Process.Start. cmd.exe expanded !OS! and codex opened Q while held P certified. The child must read P.
    if _registry_delayed_expansion_on(): pytest.skip("this host turns cmd.exe delayed expansion on, so every '!' path is refused before this shape matters")
    root,png,sha,run_dir=_bang_run_dir_case(fixture_tree)
    cache=_terra_env(fixture_tree)
    cmd,env,_=prepare(fixture_tree,"normal",lane="terra",mutation=_swap_shim_mutation(fixture_tree,_PROC_START_CODEX,before=True))
    cmd[cmd.index("-RunDir")+1]=str(run_dir)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json"); env["OS"]="Windows_NT"
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    _assert_never_q_read_p_certified(root,run_dir)
    assert r.returncode==0,(r.stdout,r.stderr)
    seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
    entry=json.loads((run_dir/"terra-001.receipt.json").read_text(encoding="utf-8"))["imagePaths"][0]
    assert seen[0]["path"]==entry["path"] and "!OS!" in seen[0]["path"],(entry,seen)
    assert entry["consumedVerified"] is True and seen[0]["sha256"]==entry["sha256"]==sha,(entry,seen)


def test_r11_a_shim_changed_between_inspection_and_launch_is_refused_typed(fixture_tree):
    # hub step E (2): the shim is bound by its content hash where it is inspected and re-hashed immediately before launch.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=_swap_shim_mutation(fixture_tree,"    # post-shim-resolution-tick\n",before=False))
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and "codex-shim-changed" in text,(r.returncode,text[-4000:])
    assert not (root/"args.json").exists()


def _resolve(tmp_path, shim_text, pre=""):
    shim=tmp_path/"codex.cmd"; shim.write_bytes(shim_text.encode("ascii"))
    r=_cmdline_harness(tmp_path,pre+f"""
try {{ $x = Resolve-CodexShimLaunch -Exe '{shim}'; 'KIND ' + $x.Kind; 'FILE ' + $x.FileName; 'ARGS [' + ($x.PrefixArgs -join '|') + ']' }}
catch {{ 'CAUGHT ' + $_.Exception.Message }}
""")
    assert ("KIND " in r.stdout) or ("CAUGHT " in r.stdout),(r.stdout,r.stderr)
    return r.stdout


# One row per refusal class of hub step E (1), with the three literal reviewer inputs first.
@pytest.mark.parametrize("shim_text,why",[
    ("@echo off\r\nC:\\pins\\codex.exe %PAD% %*\r\n","'%' expansion"),                    # sol r10 B1, literal
    ("@echo off\r\nC:\\pins\\codex.exe %PAD:~0,7800% %*\r\n","'%' expansion"),
    ("@echo off\r\nC:\\pins\\codex.exe %PAD% %PAD% %*\r\n","'%' expansion"),
    ("@echo off\r\nC:\\pins\\inner>nul.exe %*\r\n","cmd.exe operator"),                     # fable r10 B1, literal
    ("@echo off\r\nC:\\pins\\inner<nul.exe %*\r\n","cmd.exe operator"),
    ("@echo off\r\ncmd>nul.exe /c C:\\pins\\inner %*\r\n","cmd.exe operator"),
    ("@echo off\r\nC:\\pins\\codex.exe %* | more\r\n","cmd.exe operator"),
    ("@echo off\r\nC:\\pins\\codex.exe %* & C:\\pins\\inner\r\n","cmd.exe operator"),
    ("@echo off\r\nC:\\pins\\co^dex.exe %*\r\n","cmd.exe operator"),
    ("@echo off\r\n(C:\\pins\\codex.exe %*)\r\n","cmd.exe operator"),
    ("@echo off\r\nC:\\pins\\codex.exe !X! %*\r\n","'!'"),
    ("@echo off\r\nsetlocal enabledelayedexpansion\r\nC:\\pins\\codex.exe %*\r\n","command lines"),  # sol r10 B2's replacement shim
    ("@echo off\r\nC:\\pins\\codex.exe %*\r\nC:\\pins\\codex.exe %*\r\n","command lines"),
    ("","command lines"),
    ("@echo off\r\nC:\\pins\\codex.exe %* %*\r\n","'%' expansion"),
    ("@echo off\r\nC:\\pins\\codex.exe %1\r\n","exactly one unquoted '%*'"),
    ("@echo off\r\nC:\\pins\\codex.exe \"%*\"\r\n","exactly one unquoted '%*'"),
    ("@echo off\r\nC:\\pins\\inner %*\r\n","not named as a native"),
    ("@echo off\r\nC:\\pins\\node.cmd C:\\pins\\codex.js %*\r\n","not named as a native"),
    ("@echo off\r\nbin\\codex.exe %*\r\n","relative path"),
    ("@echo off\r\nC:\\pins\\codex.exe a,b %*\r\n","separator"),
    ("@echo off\r\n\"C:\\pins\\codex.exe\"x %*\r\n","not a plain or fully quoted word"),
    ("@echo off\r\nC:\\pins\\definitely-absent-r11\\codex.exe %*\r\n","does not exist"),
    # r11 fix iteration 1 (adversary A1 on 9de900bd): a program that parses its own command line again (cmd.exe /c, a PowerShell -Command,
    # forfiles /c, node -e) would re-read the forwarded arguments; only codex.exe, node.exe <script> and a PowerShell host running -File are
    # launched (an allowlist, so an interpreter nobody listed is refused too).
    ("@echo off\r\nC:\\Windows\\System32\\cmd.exe /d /c C:\\pin\\codex.exe %*\r\n","launchable program"),
    ("@echo off\r\ncmd.exe /c C:\\pin\\codex.exe %*\r\n","launchable program"),
    ("@echo off\r\nC:\\Windows\\System32\\forfiles.exe /c C:\\pin\\codex.exe %*\r\n","launchable program"),
    ("@echo off\r\nC:\\Windows\\System32\\wscript.exe C:\\pin\\codex.js %*\r\n","launchable program"),
    ("@echo off\r\npowershell.exe -NoProfile -Command C:\\pin\\codex.ps1 %*\r\n","launchable program"),
    ("@echo off\r\npwsh.exe -c C:\\pin\\codex.ps1 %*\r\n","launchable program"),
    ("@echo off\r\npwsh.exe -File C:\\pin\\codex.ps1 -Extra %*\r\n","launchable program"),
    ("@echo off\r\npwsh.exe %*\r\n","launchable program"),
    ("@echo off\r\nnode.exe -e x %*\r\n","launchable program"),
    ("@echo off\r\nnode.exe %*\r\n","launchable program"),
    ("@echo off\r\nC:\\pin\\tool.exe %*\r\n","launchable program"),
])
def test_r11_every_shim_outside_the_two_launchable_shapes_is_refused_typed(tmp_path,shim_text,why):
    out=_resolve(tmp_path,shim_text)
    assert "CAUGHT codex-shim-unsupported:" in out and why in out,(shim_text,out)


def test_r11_a_strict_one_line_shim_launches_the_program_it_names_with_its_literal_args(tmp_path):
    exe=tmp_path/"codex.exe"; exe.write_bytes(b"MZ")
    out=_resolve(tmp_path,f'@echo off\r\n"{exe}" -x "a b" %*\r\n')
    assert "KIND single-exe" in out and f"FILE {exe}" in out and "ARGS [-x|a b]" in out,out
    out=_resolve(tmp_path,'@ECHO OFF\r\n\r\n%~dp0codex.exe %*\r\n')
    assert "KIND single-exe" in out and f"FILE {exe}" in out and "ARGS []" in out,out
    js=tmp_path/"codex.js"; js.write_text("//",encoding="ascii"); node=tmp_path/"node.exe"; node.write_bytes(b"MZ")
    out=_resolve(tmp_path,f'@echo off\r\n"{node}" "{js}" %*\r\n')
    assert "KIND single-exe" in out and f"FILE {node}" in out and f"ARGS [{js}]" in out,out
    out=_resolve(tmp_path,f'@echo off\r\npwsh.exe -NoProfile -NonInteractive -File "{js}" %*\r\n')
    assert "KIND single-exe" in out and f"ARGS [-NoProfile|-NonInteractive|-File|{js}]" in out,out


def test_r11_a_bare_program_name_is_resolved_on_absolute_path_entries_only(tmp_path):
    rel=tmp_path/"rel"; rel.mkdir(); (rel/"codex.exe").write_bytes(b"MZ")
    good=tmp_path/"good"; good.mkdir(); (good/"codex.exe").write_bytes(b"MZ")
    pre=f"Set-Location -LiteralPath '{tmp_path}'\n$env:PATH = 'rel;' + '{good}'\n"
    out=_resolve(tmp_path,"@echo off\r\ncodex.exe %*\r\n",pre=pre)
    assert "KIND single-exe" in out and f"FILE {good / 'codex.exe'}" in out,out


@pytest.mark.parametrize("raw",[
    "@echo off\r\nC:\\pin\\codex.exe -p café %*\r\n".encode("utf-8"),        # adversary A2 on 9de900bd, literal: UTF-8 'caf\xc3\xa9'
    b"\xef\xbb\xbf@echo off\r\nC:\\pin\\codex.exe %*\r\n",                          # a UTF-8 BOM
    "@echo off\r\nC:\\pin\\codex.exe -p café %*\r\n".encode("cp1252"),       # a single high byte
    b"@echo off\r\nC:\\pin\\codex.exe -p a\x00b %*\r\n",                            # a NUL
    b"@echo off\r\nC:\\pin\\codex.exe -p a\x1ab %*\r\n",                            # a control character (Ctrl-Z ends a cmd.exe read)
])
def test_r11_a_shim_byte_outside_printable_ascii_is_refused_typed(tmp_path,raw):
    # r11 fix iteration 1 (adversary A2 on 9de900bd): the shim bytes were decoded as ASCII, so 'caf\xc3\xa9' became 'caf??' and was launched
    # as a different literal argument. What a byte means to cmd.exe depends on the code page, so any byte outside printable ASCII
    # (plus TAB, CR, LF) is refused, typed, instead of decoded.
    shim=tmp_path/"codex.cmd"; shim.write_bytes(raw)
    r=_cmdline_harness(tmp_path,f"""
try {{ $x = Resolve-CodexShimLaunch -Exe '{shim}'; 'KIND ' + $x.Kind + ' ARGS [' + ($x.PrefixArgs -join '|') + ']' }}
catch {{ 'CAUGHT ' + $_.Exception.Message }}
""")
    assert "CAUGHT codex-shim-unsupported:" in r.stdout and "printable ASCII" in r.stdout,(raw,r.stdout,r.stderr)


def test_r11_the_npm_template_launches_its_native_node_and_script_directly(tmp_path):
    script=tmp_path/"node_modules"/"@openai"/"codex"/"bin"/"codex.js"; script.parent.mkdir(parents=True); script.write_text("//",encoding="ascii")
    (tmp_path/"node.exe").write_bytes(b"MZ")
    text=_NPM_SHIM
    assert "GOTO start" in text, "the real npm template fixture text is required"
    out=_resolve(tmp_path,text)
    assert "KIND npm-node" in out and f"FILE {tmp_path / 'node.exe'}" in out and f"ARGS [{script}]" in out,out


@pytest.mark.parametrize("pathext",[".EXE;\\..\\cmd.exe", "\\..\\cmd.exe", ".EXE;/../cmd.exe", ".EXE;:x"])
def test_r11_a_pathext_entry_can_never_turn_the_node_search_into_another_program(tmp_path,pathext):
    # r11 fix iteration 2 (adversary A1 on 06b68082, literal first row): with no node.exe beside the shim, 'node' + '\..\cmd.exe' resolved
    # to <PATH entry>\cmd.exe and the npm template was launched as cmd.exe. A candidate must be the plain leaf <entry>\node<ext>.
    script=tmp_path/"node_modules"/"@openai"/"codex"/"bin"/"codex.js"; script.parent.mkdir(parents=True); script.write_text("//",encoding="ascii")
    p1=tmp_path/"p1"; p1.mkdir(); (p1/"cmd.exe").write_bytes(b"MZ")
    out=_resolve(tmp_path,_NPM_SHIM,pre=f"$env:PATH = '{p1}'\n$env:PATHEXT = '{pathext}'\n")
    assert "CAUGHT codex-shim-unsupported:" in out and "npm template" in out,(pathext,out)
    assert "KIND npm-node" not in out,(pathext,out)


def test_r11_the_npm_template_script_is_joined_to_the_shim_directory_as_cmd_builds_it(tmp_path):
    # r11 fix iteration 2 (adversary A2 on 06b68082, literal): '"%dp0%\\codex.js"' names <shim dir>\codex.js, but Path.Combine(dir, '\codex.js')
    # dropped the directory and selected <drive>:\codex.js. The script is the template text joined exactly as cmd.exe expands %dp0%.
    (tmp_path/"codex.js").write_text("// A",encoding="ascii"); (tmp_path/"node.exe").write_bytes(b"MZ")
    text=_NPM_SHIM.replace('"%dp0%\\node_modules\\@openai\\codex\\bin\\codex.js"','"%dp0%\\\\codex.js"')
    assert '"%dp0%\\\\codex.js" %*' in text
    out=_resolve(tmp_path,text)
    assert "KIND npm-node" in out and f"ARGS [{tmp_path / 'codex.js'}]" in out,out
    bin_dir=tmp_path/"a"/".bin"; bin_dir.mkdir(parents=True); (bin_dir/"node.exe").write_bytes(b"MZ")
    (tmp_path/"a"/"pkg").mkdir(); (tmp_path/"a"/"pkg"/"codex.js").write_text("// B",encoding="ascii")
    shim=bin_dir/"codex.cmd"; shim.write_bytes(_NPM_SHIM.replace('"%dp0%\\node_modules\\@openai\\codex\\bin\\codex.js"','"%dp0%\\..\\pkg\\codex.js"').encode("ascii"))
    r=_cmdline_harness(tmp_path,f"$x = Resolve-CodexShimLaunch -Exe '{shim}'; 'ARGS [' + ($x.PrefixArgs -join '|') + ']'\n")
    assert f"ARGS [{tmp_path / 'a' / 'pkg' / 'codex.js'}]" in r.stdout,(r.stdout,r.stderr)


@pytest.mark.parametrize("first,ok",[("node.exe",True),("node.cmd",False),(None,False)])
def test_r11_the_npm_template_needs_a_native_node_on_an_absolute_path_entry(tmp_path,first,ok):
    script=tmp_path/"node_modules"/"@openai"/"codex"/"bin"/"codex.js"; script.parent.mkdir(parents=True); script.write_text("//",encoding="ascii")
    p1=tmp_path/"p1"; p1.mkdir(); p2=tmp_path/"p2"; p2.mkdir(); (p2/"node.exe").write_bytes(b"MZ")
    if first: (p1/first).write_bytes(b"MZ")
    path=f"{p1};{p2}" if first else f"{p1}"
    out=_resolve(tmp_path,_NPM_SHIM,pre=f"$env:PATH = '{path}'\n$env:PATHEXT = '.COM;.EXE;.BAT;.CMD'\n")
    if ok: assert "KIND npm-node" in out and f"FILE {p1 / 'node.exe'}".lower() in out.lower(),out  # the PATHEXT spelling ('.EXE') is kept
    else: assert "CAUGHT codex-shim-unsupported:" in out and "npm template" in out,out


# r12 (adversary A1/A2, Dot B1, Dot item 4, CI run 41644166247 on c4f381a7; hub step E): read once, resolve, bound the resolved command for
# its real transport, re-hash, launch. Each test below is RED on c4f381a7 (evidence under the r12 run dir) and GREEN on r12.
def _free_drive_letter():
    for letter in "QRSTUVWXYZPONMLK":
        if not os.path.exists(f"{letter}:\\"): return letter
    pytest.skip("no free drive letter for a subst root")


def test_r12_a1_a_drive_root_path_entry_is_searched(tmp_path):
    # adversary A1 on c4f381a7, literal shape: PATH=<root>:\;<later dir>, a node.exe in both, the npm template with no node.exe beside it.
    # GetDirectoryName('Q:\node.exe')='Q:\' was compared with GetFullPath('Q:\').TrimEnd('\')='Q:', so the root entry was skipped and the
    # later node selected; siblings: a bare program name in a one-line shim (refused 'does not exist' when the root is the only entry).
    script=tmp_path/"node_modules"/"@openai"/"codex"/"bin"/"codex.js"; script.parent.mkdir(parents=True); script.write_text("//",encoding="ascii")
    rootdir=tmp_path/"r"; rootdir.mkdir(); (rootdir/"node.exe").write_bytes(b"MZ"); (rootdir/"codex.exe").write_bytes(b"MZ")
    later=tmp_path/"p2"; later.mkdir(); (later/"node.exe").write_bytes(b"MZ")
    letter=_free_drive_letter()
    made=subprocess.run(["subst",f"{letter}:",str(rootdir)],capture_output=True,text=True)
    if made.returncode!=0: pytest.skip(f"subst unavailable: {made.stdout}{made.stderr}")
    try:
        out=_resolve(tmp_path,_NPM_SHIM,pre=f"$env:PATH = '{letter}:\\;{later}'\n$env:PATHEXT = '.EXE'\n")
        assert "KIND npm-node" in out and f"FILE {letter}:\\node.exe".lower() in out.lower(),out
        out=_resolve(tmp_path,"@echo off\r\ncodex.exe %*\r\n",pre=f"$env:PATH = '{letter}:\\'\n")
        assert "KIND single-exe" in out and f"FILE {letter}:\\codex.exe".lower() in out.lower(),out
    finally:
        subprocess.run(["subst",f"{letter}:","/d"],capture_output=True,text=True)


def test_r12_the_resolved_native_launch_is_bounded_by_createprocess_not_by_cmd(tmp_path):
    # Dot B1 on c4f381a7 (unit): the npm template resolves to <node.exe> <script>; THAT command line is held to CreateProcess's 32767 characters
    # (32766 plus the terminator). (a) 10,000 characters, above the old cmd.exe allowance of about 7.6k, fits; (b) exactly 32766 fits and 32767
    # is refused, typed, with the image kind when images are attached.
    script=tmp_path/"node_modules"/"@openai"/"codex"/"bin"/"codex.js"; script.parent.mkdir(parents=True); script.write_text("//",encoding="ascii")
    (tmp_path/"node.exe").write_bytes(b"MZ")
    shim=tmp_path/"codex.cmd"; shim.write_bytes(_NPM_SHIM.encode("ascii"))
    r=_cmdline_harness(tmp_path,f"""
$x = Resolve-CodexShimLaunch -Exe '{shim}'
'KIND ' + $x.Kind
$l1 = Get-NativeCommandLineLength -Exe $x.FileName -Argv (@($x.PrefixArgs) + @('exec', 'x'))
function Try-K($label, $k, $img) {{
  try {{ $label + ' FITS ' + (Assert-CodexLaunchFits -Launch $x -Argv @('exec', ('x' * $k)) -ImageCount $img) }} catch {{ $label + ' REFUSED ' + $_.Exception.Message }}
}}
Try-K 'above-cmd' 10000 3
Try-K 'edge' (32766 - $l1 + 1) 3
Try-K 'past' (32766 - $l1 + 2) 3
Try-K 'past-noimg' (32766 - $l1 + 2) 0
""")
    out=r.stdout
    assert "KIND npm-node" in out,(out,r.stderr)
    assert "above-cmd FITS " in out,(out,r.stderr)
    assert "edge FITS 32766" in out,(out,r.stderr)
    assert "past REFUSED image-args-too-long: the codex command line would be 32767 characters" in out,(out,r.stderr)
    assert "past-noimg REFUSED codex-args-too-long:" in out,(out,r.stderr)


def test_r12_dot_b1_a_native_launch_above_the_old_cmd_bound_is_accepted(fixture_tree):
    # Dot B1 on c4f381a7 (end to end, native-valid-above-CMD-bound): 120 images put the codex command line well past the old cmd.exe allowance
    # (r11 refused it image-args-too-long against the ORIGINAL .cmd) and well under 32767. The direct launch must proceed and attach them all.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths","|".join([str(png)]*120)],env)
    text=_failure_text(r,receipt)
    assert r.returncode==0 and (root/"args.json").exists(),(r.returncode,text[-4000:])
    argv=json.loads((root/"args.json").read_text(encoding="utf-8-sig"))
    assert argv.count("-i")==120 and sum(len(a)+1 for a in argv)>8191,len(argv)


def test_r12_a2_a_shim_replaced_before_the_one_read_is_bounded_as_resolved(fixture_tree):
    # adversary A2 on c4f381a7: r11 bounded the short shim, then the resolver read a replacement (an allowlisted pwsh line with 5000 ' -NoLogo',
    # ~40k bytes, under the 64 KiB read cap) and nothing bounded the resolved 40k native command. Now the bound is derived from the one read
    # the launch comes from, so the replacement is refused, typed, before any process starts.
    long_line='@echo off\r\n"'+PWSH+'"'+" -NoLogo"*5000+f' -File "{fixture_tree["child"]}" %*\r\n'
    assert 40000<len(long_line)<65536
    anchor="    $codexLaunch = Resolve-CodexShimLaunch -Exe $exe\n"
    swap=(f"[System.IO.File]::WriteAllText('{str(fixture_tree['shim']).replace(chr(39),chr(39)*2)}', "
          f"'{long_line.replace(chr(39),chr(39)*2)}'.Replace('\\r\\n', [string][char]13 + [char]10))\n")
    def mutation(text):
        assert text.count(anchor)==1, "resolution anchor moved; update this fixture mutation"
        return text.replace(anchor, swap+anchor)
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and "args-too-long: the codex command line would be" in text,(r.returncode,text[-4000:])
    assert not (root/"args.json").exists()


def test_r12_ci_41644166247_a_shim_the_raw_probe_cannot_run_is_refused_typed_by_resolution(fixture_tree):
    # CI run 41644166247 (hosted job 125944985709, Windows Server 2025): the r11 fable B1 fixture shim '<inner><nul.exe %*' was run RAW by the
    # --version and 'mcp list' probes through cmd.exe before the resolver. On Server 2025 'nul.exe' is not the NUL device, so cmd.exe failed
    # the redirection, the probe refused the lane codex-mcp-list-unreadable (exit 127) and the typed codex-shim-unsupported never ran. This is
    # the same shape with an input file that is absent on every host, so it is RED here too. Resolution now runs before any probe.
    fixture_tree["shim"].write_text(f'@echo off\r\n"{PWSH}" -NoProfile -NonInteractive -File "{fixture_tree["child"]}" %* <r12-absent-input.exe\r\n',encoding="ascii")
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and "codex-shim-unsupported" in text and "codex-mcp-list-unreadable" not in text,(r.returncode,text[-4000:])
    assert not (root/"args.json").exists()


def test_r12_a3_an_unsupported_shim_is_never_run_by_any_probe(fixture_tree):
    # ADVISORY A3 on c4f381a7, literal shape: a shim whose first command line writes a marker. r11's --version and 'mcp list' probes ran it
    # through cmd.exe before the resolver refused it, so the marker appeared. Every probe now runs the resolved launch: no process starts.
    marker=fixture_tree["root"]/"probe-ran.txt"
    fixture_tree["shim"].write_text(f'@echo off\r\necho probe-ran>"{marker}"\r\n"{PWSH}" -NoProfile -NonInteractive -File "{fixture_tree["child"]}" %*\r\n',encoding="ascii")
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and "codex-shim-unsupported" in text,(r.returncode,text[-4000:])
    assert not marker.exists(), "an unsupported shim was run by a probe before it was refused"
    assert not (root/"args.json").exists()


_AFTER_STDIN_ANCHOR = "$timedOut = $false\n$remainingMs = "
_HOLD_STATE_ANCHOR = "exit $propagated"


def _throw_while_alive(wait_for):
    # adversary A1 on 2d55c467 / Dot B2: a later launch-path operation throws. Injected after stdin is closed, once the named state file exists.
    wait=(f"$waitChild=[Diagnostics.Stopwatch]::StartNew(); while(-not (Test-Path -LiteralPath {wait_for}) -and $waitChild.ElapsedMilliseconds -lt 40000)"
          "{Start-Sleep -Milliseconds 50}\nthrow [System.IO.IOException]::new('fixture-late-stream-failure')\n")
    def mutation(text):
        assert text.count(_AFTER_STDIN_ANCHOR)==1, "the post-stdin anchor moved; update this fixture mutation"
        return text.replace(_AFTER_STDIN_ANCHOR,wait+_AFTER_STDIN_ANCHOR)
    return mutation


def _throw_after_the_child_exits(text):
    # Dot B2 (a): the direct process has already exited when the later stream operation throws.
    assert text.count(_AFTER_STDIN_ANCHOR)==1, "the post-stdin anchor moved; update this fixture mutation"
    return text.replace(_AFTER_STDIN_ANCHOR,"[void]$proc.WaitForExit(40000)\nthrow [System.IO.IOException]::new('fixture-late-stream-failure')\n"+_AFTER_STDIN_ANCHOR)


def _record_hold_state(out):
    # At the very end of the lane process: can the snapshot be opened exclusively? A kept hold refuses that; a released one does not (the snapshot is read-only, so a write open would fail either way).
    probe=(f"try {{ $h=[System.IO.File]::Open([string]$ImageAttachments[0].path,'Open','Read','None'); $h.Dispose(); $hs='released' }} catch {{ $hs=if($_.Exception.GetBaseException().HResult -eq -2147024864){{'held'}}else{{'probe-error: '+$_.Exception.GetBaseException().Message}} }}\n"
           f"[System.IO.File]::WriteAllText('{str(out).replace(chr(39),chr(39)*2)}',$hs)\n")
    def mutation(text):
        assert text.count(_HOLD_STATE_ANCHOR)>=1, "the final exit moved; update this fixture mutation"
        return (probe+_HOLD_STATE_ANCHOR).join(text.rsplit(_HOLD_STATE_ANCHOR,1))
    return mutation


def _chain(*mutations):
    def mutation(text):
        for m in mutations: text=m(text)
        return text
    return mutation


def _reader_env(fixture_tree, env):
    # A descendant handed the snapshot path: it tries to open the snapshot exclusively, standing for any change to it, until it can; only an open hold prevents that.
    root=fixture_tree["root"]; script=root/"reader.ps1"
    script.write_text("param($Snap)\n$t=$env:MLV_FIXTURE_READER_PID+'.tmp'; @{pid=$PID;createdUtc=(Get-Process -Id $PID).StartTime.ToUniversalTime().ToString('o')}|ConvertTo-Json|Set-Content -LiteralPath $t; Move-Item -LiteralPath $t -Destination $env:MLV_FIXTURE_READER_PID\n"
                      "$end=(Get-Date).AddSeconds(90); while((Get-Date) -lt $end){ try { $h=[IO.File]::Open($Snap,'Open','Read','None'); $h.Dispose(); Set-Content -LiteralPath $env:MLV_FIXTURE_READER_WROTE -Value 'wrote'; break } catch { Start-Sleep -Milliseconds 100 } }\nStart-Sleep -Seconds 90\n",encoding="ascii")
    env=dict(env); env["MLV_FIXTURE_READER_SCRIPT"]=str(script); env["MLV_FIXTURE_READER_PID"]=str(root/"reader.pid"); env["MLV_FIXTURE_READER_WROTE"]=str(root/"reader.wrote")
    return env


def _reader_pid(root):
    return json.loads((root/"reader.pid").read_text(encoding="utf-8-sig"))["pid"]


def _pid_alive(pid):
    r=subprocess.run([PWSH,"-NoProfile","-NonInteractive","-Command",f"if(Get-Process -Id {int(pid)} -ErrorAction SilentlyContinue){{exit 0}};exit 3"],capture_output=True,timeout=PWSH_PROBE_TIMEOUT_SEC)
    return r.returncode==0


def _assert_the_reader_was_gone_before_release(root, q):
    pid=_reader_pid(root)
    try:
        time.sleep(1.5)
        assert not (root/"reader.wrote").exists(), "the hold was released while a descendant holding the snapshot path was alive: it took the snapshot"
        assert not _pid_alive(pid), "a descendant holding the snapshot path outlived the lane"
        assert q.get("imageHoldRelease")=="released",q
    finally:
        _kill_fixture_pid(root/"reader.pid")


def test_r12_iter1_a1_a_codex_child_alive_when_the_launch_path_throws_is_killed_before_its_holds_are_released(fixture_tree):
    # adversary A1 on 2d55c467: the live-direct-child control of Dot B2. A child alive when a later launch-path operation throws is killed, tree and all, before the holds go.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"hold",lane="terra",mutation=_throw_while_alive("$env:MLV_FIXTURE_GRAND"))
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,90))
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and "fixture-late-stream-failure" in text,(r.returncode,text[-4000:])
    assert (root/"child.json").exists() and (root/"grand.json").exists(), "the injected failure must come after the codex child and its descendant started"
    wait_absent(json.loads((root/"child.json").read_text(encoding="utf-8-sig")),30)
    wait_absent(json.loads((root/"grand.json").read_text(encoding="utf-8-sig")),30)


def test_r13_b2_a_an_exited_parent_with_a_live_descendant_is_killed_before_release_on_the_completion_path(fixture_tree):
    # Dot B2 (a) on 01fa433d: the direct process exits 0 and leaves a descendant holding the snapshot path. The holds must not go until that descendant is gone.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=_reader_env(fixture_tree,env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,120))
    q=json.loads(receipt.read_text(encoding="utf-8"))
    _assert_the_reader_was_gone_before_release(root,q)
    assert r.returncode==0 and q["state"]=="complete",(r.returncode,q)
    assert q["imagePaths"][0]["consumedVerified"] is True,q["imagePaths"]


def test_r13_b2_a_an_exited_parent_with_a_live_descendant_is_killed_before_release_on_the_throwing_path(fixture_tree):
    # Dot B2 (a), its literal shape: the parent spawned the descendant and exited, and a later stream operation throws. The catch used to skip the tree kill because HasExited was true.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=_throw_after_the_child_exits)
    env=_reader_env(fixture_tree,env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,120))
    q=json.loads(receipt.read_text(encoding="utf-8"))
    _assert_the_reader_was_gone_before_release(root,q)
    assert r.returncode!=0 and "fixture-late-stream-failure" in (q["failure"] or ""),(r.returncode,q)


def test_r13_b2_a_a_lane_timeout_kills_the_whole_tree_before_release(fixture_tree):
    # The timeout sibling of Dot B2: a child and a descendant alive at the deadline.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"timeout",lane="terra",mutation=_record_hold_state(root/"hold-state.txt"))
    cmd[cmd.index("-TimeoutSec")+1]="12"
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,120))
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==124,(r.returncode,q)
    assert q.get("imageHoldRelease")=="released",q
    assert (root/"hold-state.txt").read_text()=="released"
    for name in ("child.json","grand.json"):
        if (root/name).exists(): wait_absent(json.loads((root/name).read_text(encoding="utf-8-sig")),30)


_KILL_NEW = "[MlvLaneJob]::TerminateOrThrow($Job)"
_WAIT_NEW = "[MlvLaneJob]::WaitJobEmpty($Job, $IMAGE_READER_KILL_WAIT_MS)"
_KILL_OLD_CATCH = "$proc.Kill($true); [void]$proc.WaitForExit(15000)"
_KILL_OLD_TIMEOUT = "try { $proc.Kill($true) } catch { }\n    try { [void]$proc.WaitForExit(15000) } catch { }\n}\n$sw.Stop()"


def _fault_kill(text):
    # (b): the kill throws. On the pre-r13 shapes the same fault is the swallowed Kill.
    text=text.replace(_KILL_NEW,"throw [ComponentModel.Win32Exception]::new(5, 'fixture-kill-failed')")
    text=text.replace(_KILL_OLD_CATCH,"throw [ComponentModel.Win32Exception]::new(5, 'fixture-kill-failed')")
    return text.replace(_KILL_OLD_TIMEOUT,"}\n$sw.Stop()")


def _fault_wait(text):
    # (c): the kill "worked" and the wait for the tree expires with a member still alive. The real kill is left out so that the member really is alive.
    text=text.replace(_KILL_NEW,"$null = $Job")
    text=text.replace(_WAIT_NEW,"$false")
    text=text.replace(_KILL_OLD_CATCH,"$null = $false")
    return text.replace(_KILL_OLD_TIMEOUT,"}\n$sw.Stop()")


def _fault_tree(text):
    # The job cannot be asked.
    text=text.replace(_KILL_NEW,"$null = $Job")
    text=text.replace(_WAIT_NEW,"$(throw [ComponentModel.Win32Exception]::new(6, 'fixture-query-failed'))")
    return text.replace(_KILL_OLD_CATCH,"throw [ComponentModel.Win32Exception]::new(6, 'fixture-query-failed')")


@pytest.mark.parametrize("path",["throwing","completion","timeout"])
@pytest.mark.parametrize("fault,token",[(_fault_kill,"kill-failed"),(_fault_wait,"wait-timeout"),(_fault_tree,"tree-unreadable")],ids=["b-kill-failed","c-wait-timeout","tree-unreadable"])
def test_r13_b2_an_uncertain_tree_keeps_the_holds_to_process_exit_and_never_claims_a_clean_release(fixture_tree,fault,token,path):
    # Dot B2 (b), (c), and the unreadable tree, on each path that releases holds. The holds are still open at the very end of the lane process, the receipt says why,
    # and nothing is reported as consumed-and-verified.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    mode={"throwing":"hold","completion":"normal","timeout":"timeout"}[path]
    muts=[fault,_record_hold_state(root/"hold-state.txt")]
    if path=="throwing": muts.append(_throw_while_alive("$env:MLV_FIXTURE_CHILD"))
    cmd,env,receipt=prepare(fixture_tree,mode,lane="terra",mutation=_chain(*muts))
    if path=="timeout": cmd[cmd.index("-TimeoutSec")+1]="12"
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,120))
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert (root/"hold-state.txt").read_text()=="held", "the holds were released before the readers were known gone"
    assert q.get("imageHoldRelease")==f"uncertain:{token}",q
    assert q["state"]=="failed" and f"image-hold-uncertain:{token}" in (q["failure"] or ""),q
    assert r.returncode!=0,(r.returncode,q)
    assert q["imagePaths"][0]["consumedVerified"] is False and token in q["imagePaths"][0]["consumedVerifyReason"],q["imagePaths"]


def test_r13_a_clean_codex_image_lane_releases_its_holds_and_passes_the_child_through_the_host_unchanged(fixture_tree):
    # The control for the host launch: exit code, stdout, stderr, the prompt on stdin (non-ASCII included) and a non-ASCII snapshot path reach and leave the child as on the direct path.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=root/"models_cache.json"; cache.write_text(codex_models_cache_text(("gpt-6.1-terra","gpt-6-sol")),encoding="utf-8")
    run_dir=root/"run dir caf\u00e9"
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=_record_hold_state(root/"hold-state.txt"))
    cmd[cmd.index("-RunDir")+1]=str(run_dir); receipt=run_dir/"terra-001.receipt.json"
    prompt="judge caf\u00e9 \u03b1 2026-11-04T10:00:00Z"
    cmd[cmd.index("-Prompt")+1]=prompt
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json")
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==0 and q["state"]=="complete",(r.returncode,q)
    assert q["imageHoldRelease"]=="released" and q["imagePaths"][0]["consumedVerified"] is True,q
    assert (root/"hold-state.txt").read_text()=="released", "the probe cannot tell a released hold from a kept one"
    seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
    assert seen[0]["path"]==q["imagePaths"][0]["path"] and seen[0]["sha256"]==q["imagePaths"][0]["sha256"],(seen,q["imagePaths"])
    assert "fixture-err" in (run_dir/"terra-001.err.txt").read_text(encoding="utf-8"),"the child's stderr must reach the lane"
    # The direct path, same prompt: the child reads the same text on either route.
    via_host=(root/"prompt.txt").read_bytes()
    (root/"prompt.txt").unlink(); (root/"child.json").unlink()
    direct=[*cmd[:cmd.index("-Lane")+1],"sol",*cmd[cmd.index("-Lane")+2:]]
    r2=run_lane(direct,env)
    assert r2.returncode==0,(r2.returncode,r2.stdout,r2.stderr)
    assert (root/"prompt.txt").read_bytes()==via_host, "the host changed the stdin bytes"


def test_r13_a_codex_image_host_that_cannot_start_the_child_is_a_typed_no_child_failure(fixture_tree):
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    missing=str(root/"no-such-codex.exe").replace("'","''")
    def mutation(text):
        old="(& $hostText $codexImageHost.Program)"
        assert text.count(old)==1, "the host frame moved; update this fixture mutation"
        return text.replace(old,f"(& $hostText '{missing}')")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==127 and q["state"]=="failed" and "codex-start-failed" in (q["failure"] or ""),(r.returncode,q)
    assert not (root/"child.json").exists()
    assert q["imageHoldRelease"]=="released",q


def test_r13_a_codex_image_host_outside_the_job_is_never_told_what_to_run(fixture_tree):
    # The order the job guarantee rests on: no assignment, no frame, so no reader can exist outside the job.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",assignment_failure=True)
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode!=0 and "fixture-assignment-failure" in (q["failure"] or ""),(r.returncode,q)
    time.sleep(2)
    assert not (root/"child.json").exists(), "the codex child ran although its host was never in the job"
    assert q["imageHoldRelease"]=="released",q


def test_r13_iter1_a1_a_stale_host_failure_file_never_fails_a_clean_child(fixture_tree):
    # adversary A1 on 993583ac, its input: the slot has no receipt, but its host-failure file exists from an earlier attempt, and the child exits 0.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    (root/"run"/"terra-001.codex-host-failure.txt").write_text("codex-start-failed: stale previous attempt",encoding="ascii")
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==0 and q["state"]=="complete" and q["failure"] is None,(r.returncode,q)


def test_r13_iter1_a1_sibling_a_stale_last_message_is_never_the_answer_of_this_run(fixture_tree):
    # adversary A1 sibling: codex writes -o only on a clean exit, so a file left in the slot read as this run's answer. The fixture child writes no -o file.
    root=fixture_tree["root"]
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    (root/"run"/"sol-001.last.txt").write_text("stale answer from an earlier attempt",encoding="ascii")
    r=run_lane(cmd,env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==0,(r.returncode,q)
    assert "stale answer" not in json.dumps(q)
    last=root/"run"/"sol-001.last.txt"
    assert not last.exists() or "stale answer" not in last.read_text(encoding="utf-8")


def test_r13_iter1_a1_sibling_a_stale_host_drain_marker_is_never_a_drain_timeout_of_this_run(fixture_tree):
    # adversary A1 sibling: the Claude path reads the same kind of file.
    root=fixture_tree["root"]
    cmd,env,receipt=prepare(fixture_tree,"normal")
    (root/"run"/"sonnet-001.host-drain.json").write_text('{"schema":"mlv-lane-drain/v1","stdoutOpen":true,"stderrOpen":true,"graceMs":1}',encoding="ascii")
    r=run_lane(cmd,env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==0,(r.returncode,q)
    assert q["outputDrain"]["hostReportedTimeout"] is False,q["outputDrain"]


def test_r13_iter2_a2_the_reader_tree_wait_is_charged_to_the_budget_verification_is_given(fixture_tree):
    # adversary A2 on afdc228b: the stopwatch stopped before the cleanup wait, so verification got the budget back that the wait had spent. A wait that spends the whole budget leaves the floor.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    out=root/"verify-limit.txt"
    verify_anchor="$verifyClock = [System.Diagnostics.Stopwatch]::StartNew()\n"
    def mutation(text):
        assert text.count(_WAIT_NEW)==1 and text.count(verify_anchor)==1, "the tree wait or the verify clock moved; update this fixture mutation"
        text=text.replace(_WAIT_NEW,"$(Start-Sleep -Seconds 12; $true)")
        return text.replace(verify_anchor,f"[System.IO.File]::WriteAllText('{str(out).replace(chr(39),chr(39)*2)}',[string]$verifyLimitMs)\n"+verify_anchor)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=mutation)
    cmd[cmd.index("-TimeoutSec")+1]="12"
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,120))
    assert float(out.read_text())==5000.0, (out.read_text(),r.returncode,r.stdout[-1500:])


def test_r13_iter2_a1_a_stalled_shim_read_spends_the_lane_budget_and_is_a_lane_timeout(fixture_tree):
    # adversary A1 on afdc228b: a read got a fresh 5000 ms past a shorter lane budget, and its expiry read as an unreadable shim (127). It is the lane's own timeout (124).
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    # r17 (sol r15 INV-1): the initial version probe now shares the lane's deadline, and it is the FIRST reader of the shim, so a stalled shim is
    # met there and spends the whole 3 s before the launch exists (test_r17_b1_a_stalled_initial_version_probe_spends_the_lane_budget below). This
    # test is about the LAUNCH's own read, so the initial global probe is skipped in the fixture's copy of the launcher.
    probe_old="if ($null -eq $pinnedExe) { $r.version = Get-CodexCliVersion -CodexExe $ConfiguredExe -TimeoutMs (Get-VersionProbeBudgetMs -CapMs $VersionTimeoutMs) }"
    def skip_initial_probe(text):
        assert text.count(probe_old)==1, "the initial global version probe moved; update this fixture mutation"
        return text.replace(probe_old,"if ($null -eq $pinnedExe) { $r.version = $null }")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra",mutation=skip_initial_probe)
    cmd[cmd.index("-TimeoutSec")+1]="3"
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    with _OplockedFile(fixture_tree["shim"]) as lock:
        r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,90))
        assert lock.broken(), "the launcher never asked for the shim's data, so this test exercised nothing"
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==124,(r.returncode,q)
    assert "codex-shim-unreadable" not in (q["failure"] or ""),q


def test_r17_b1_a_stalled_initial_version_probe_spends_the_lane_budget(fixture_tree):
    # Sol r15 INV-1, end to end: the shim is held so the initial version probe stalls. The probe, the tier resolution and the launch now share the
    # lane's 3 s: the lane ends typed within about that budget (the resolver reports that no lane budget is left to start it), and the receipt's
    # own start-to-end span covers the probe (the old receipt began after it and showed about half of the elapsed time).
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    cmd[cmd.index("-TimeoutSec")+1]="3"
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    started=time.monotonic()
    with _OplockedFile(fixture_tree["shim"]) as lock:
        r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,90))
        assert lock.broken(), "the launcher never asked for the shim's data, so this test exercised nothing"
    wall=time.monotonic()-started
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode in (124,127),(r.returncode,q)
    assert "no lane budget left" in (q["failure"] or "") or r.returncode==124,q
    span=(datetime.fromisoformat(q["endedUtc"])-datetime.fromisoformat(q["startedUtc"])).total_seconds()
    assert 2.5<=span<=wall,(span,wall,q)


def test_r13_iter2_a1_sibling_the_mcp_probe_starts_no_process_after_its_deadline_and_stays_a_timeout(fixture_tree):
    # adversary A1 sibling: a shim re-hash that used up the probe's budget still started the probe's process, and the expiry read as codex-mcp-list-unreadable.
    root=fixture_tree["root"]
    # CI-FLAKE-LANE-CONTAINMENT-MCP-PROBE-DEADLINE-127-1: a 1 ms budget alone is host-speed dependent. The pre-start check compares a whole-millisecond stopwatch
    # with it, so a host that finishes the shim re-hash in under 1 ms reads 0 ms, starts the probe, and the probe's own expiry is codex-mcp-list-unreadable (127,
    # pinned elsewhere as the contract for a probe that ran) -- seen on three hosted jobs. The delay below sits between the stopwatch start and that check, so the
    # budget is spent on any host and this test pins only the branch it names.
    # r10 (r9 pass 4 A1): the probe's deadline is an absolute point on the lane's clock; the mutation puts it 1 ms after entry.
    old="    # For the messages only: what was left of the deadline when the probe was asked for.\n"
    check="        if ($Clock.Elapsed.TotalMilliseconds -ge $DeadlineMs) { Stop-McpProbeExpired $null }\n"
    def mutation(text):
        assert text.count(old)==1, "the probe budget moved; update this fixture mutation"
        assert text.count(check)==1, "the probe's pre-start deadline check moved; update this fixture mutation"
        # r11: which budget ran out decides the typed answer, so the mutation spends the LANE's budget (its deadline is this same point).
        text=text.replace(old,"    $DeadlineMs = $Clock.Elapsed.TotalMilliseconds + 1\n    $LaneDeadlineMs = $DeadlineMs\n"+old)
        return text.replace(check,"        Start-Sleep -Milliseconds 50\n"+check)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol",mutation=mutation)
    r=run_lane(cmd,env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert not (root/"mcp-args.json").exists(), "the probe process started after its deadline"
    assert r.returncode==124 and "codex-mcp-list-unreadable" not in (q["failure"] or ""),(r.returncode,q)


# VISUAL-JUDGE-TERRA-LANE-1 r14 (Dot B3 on afdc228b): a codex lane with no image has no job. When a later launch-path operation throws, only the catch can stop its child.
# Injection seam: the fixture's stdin failure is a text mutation at the lane's real write line. The real pipe cannot be broken from a test, because the cmd.exe of the shim
# inherits the read end and stays alive, so a child closing its own copy does not fail the lane's write. Everything after the throw is the real catch.
_DIRECT_STDIN_WRITE = "    $proc.StandardInput.Write($stdinContent)\n"
_DIRECT_KILL = "$Proc.Kill($true)"
_DIRECT_WAIT = "$member.WaitForExit($leftMs)"
_DIRECT_SNAPSHOT = "[MlvLaneJob]::SnapshotDescendants($Proc)"


def _stdin_write_fails_while(wait_for):
    wait=(f"$waitChild=[Diagnostics.Stopwatch]::StartNew(); while(-not (Test-Path -LiteralPath {wait_for}) -and $waitChild.ElapsedMilliseconds -lt 40000)"
          "{Start-Sleep -Milliseconds 50}\nthrow [System.IO.IOException]::new('fixture-stdin-write-failed')\n")
    def mutation(text):
        assert text.count(_DIRECT_STDIN_WRITE)==1, "the direct path's stdin write moved; update this fixture mutation"
        return text.replace(_DIRECT_STDIN_WRITE,wait+_DIRECT_STDIN_WRITE)
    return mutation


def _replacing(old,new):
    def mutation(text):
        assert text.count(old)==1, f"{old!r} moved; update this fixture mutation"
        return text.replace(old,new)
    return mutation


def _run_lane_to_files(cmd,env,root):
    # The child inherits the lane's stdout, so capture_output would not return until the child and its descendant ended on their own, and both would then read as gone: an
    # unfixed lane passed that way (r14: both alive for 60 s, then "gone" at the moment run_lane returned). Files have no EOF to wait for, so this returns when the lane exits.
    with open(root/"lane.stdout.txt","wb") as o, open(root/"lane.stderr.txt","wb") as e:
        return subprocess.run(cmd,env=env,stdout=o,stderr=e,timeout=max(LANE_RUN_TIMEOUT_SEC,120))


def test_r14_b3_a_a_live_child_and_its_descendant_are_gone_when_the_stdin_write_fails(fixture_tree):
    # Case a. The receipt's word comes from the wait on each process seen before the kill.
    root=fixture_tree["root"]
    cmd,env,receipt=prepare(fixture_tree,"hold",lane="sol",mutation=_stdin_write_fails_while("$env:MLV_FIXTURE_GRAND"))
    r=_run_lane_to_files(cmd,env,root)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode!=0 and "fixture-stdin-write-failed" in (q["failure"] or ""),(r.returncode,q)
    assert (root/"child.json").exists() and (root/"grand.json").exists(), "the injected failure must come after the child and its descendant started"
    wait_absent(json.loads((root/"child.json").read_text(encoding="utf-8-sig")),5)
    wait_absent(json.loads((root/"grand.json").read_text(encoding="utf-8-sig")),5)
    assert q["codexDirectChildStop"]=="killed",q


def test_r14_b3_b_an_exited_child_with_a_live_descendant_is_explicit_uncertainty_never_a_clean_stop(fixture_tree):
    # Case b. Without a job the descendant cannot be enumerated once its parent is gone: the descendant really is alive, and the receipt must not read as if it were not.
    root=fixture_tree["root"]; hold=root/"hold.pid"
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol",mutation=_throw_after_the_child_exits)
    env=dict(env); env["MLV_FIXTURE_HOLD_PIPE_SECONDS"]="60"; env["MLV_FIXTURE_HOLD_PID"]=str(hold)
    r=_run_lane_to_files(cmd,env,root)
    pid=json.loads(hold.read_text(encoding="utf-8-sig"))["pid"]
    try:
        assert _pid_alive(pid), "this test needs a descendant alive after the lane ended"
        q=json.loads(receipt.read_text(encoding="utf-8"))
        assert r.returncode!=0 and "fixture-late-stream-failure" in (q["failure"] or ""),(r.returncode,q)
        assert q["codexDirectChildStop"]=="uncertain:already-exited",q
        assert "codex-direct-child-uncertain:already-exited" in q["failure"],q
    finally:
        _kill_fixture_pid(hold)


@pytest.mark.parametrize("token,mutations",[
    ("kill-failed",[(_DIRECT_KILL,"throw [ComponentModel.Win32Exception]::new(5, 'fixture-kill-failed')")]),
    ("wait-timeout",[(_DIRECT_KILL,"$null = $Proc"),(_DIRECT_WAIT,"$false")]),
    ("tree-unreadable",[(_DIRECT_SNAPSHOT,"$(throw [ComponentModel.Win32Exception]::new(5, 'fixture-snapshot-failed'))")]),
],ids=["c-kill-failed","c-wait-timeout","snapshot-failed"])
def test_r14_b3_c_a_stop_that_is_not_observed_is_typed_uncertainty_and_the_receipt_is_still_written(fixture_tree,token,mutations):
    # Case c, and the snapshot failing: each answer is the observed result, never the attempt. A failed kill and an expired wait leave the child alive, so nothing may claim otherwise.
    root=fixture_tree["root"]
    muts=[_replacing(o,n) for o,n in mutations]+[_stdin_write_fails_while("$env:MLV_FIXTURE_GRAND")]
    cmd,env,receipt=prepare(fixture_tree,"hold",lane="sol",mutation=_chain(*muts))
    r=_run_lane_to_files(cmd,env,root)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode!=0 and "fixture-stdin-write-failed" in (q["failure"] or ""),(r.returncode,q)
    assert q["codexDirectChildStop"]==f"uncertain:{token}",q
    assert f"codex-direct-child-uncertain:{token}" in q["failure"],q


def test_r14_b3_the_snapshot_failing_still_kills_the_child(fixture_tree):
    # A tree that cannot be read is no reason to leave the child running: the kill still happens, and only the word about the tree changes.
    root=fixture_tree["root"]
    muts=[_replacing(_DIRECT_SNAPSHOT,"$(throw [ComponentModel.Win32Exception]::new(5, 'fixture-snapshot-failed'))"),_stdin_write_fails_while("$env:MLV_FIXTURE_GRAND")]
    cmd,env,receipt=prepare(fixture_tree,"hold",lane="sol",mutation=_chain(*muts))
    r=_run_lane_to_files(cmd,env,root)
    assert r.returncode!=0,r.returncode
    wait_absent(json.loads((root/"child.json").read_text(encoding="utf-8-sig")),5)


def test_r14_iter1_a1_a_descendant_the_runtime_tree_kill_misses_is_killed_and_seen_gone(fixture_tree):
    # adversary A1 on 1d4adafb: Kill($true) compares local start times, so across the end of daylight time it drops a real descendant. Standing in for that miss, the kill reaches
    # only the root here. The descendant the snapshot saw must still be killed and seen to exit; 'killed' never rests on what the runtime's own walk found.
    root=fixture_tree["root"]
    muts=[_replacing(_DIRECT_KILL,"$Proc.Kill()"),_stdin_write_fails_while("$env:MLV_FIXTURE_GRAND")]
    cmd,env,receipt=prepare(fixture_tree,"hold",lane="sol",mutation=_chain(*muts))
    r=_run_lane_to_files(cmd,env,root)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    wait_absent(json.loads((root/"grand.json").read_text(encoding="utf-8-sig")),5)
    assert r.returncode!=0 and q["codexDirectChildStop"]=="killed",(r.returncode,q)


def test_r14_iter1_a1_the_parent_age_check_reads_utc_filetimes_never_local_start_times(tmp_path):
    # adversary A1 on 1d4adafb, its input: under Central time the parent started 2026-11-01T06:59:59Z and the child 07:00:01Z, which read locally as 01:59:59 and 01:00:01, so the child
    # looked older than its parent and was dropped. The check takes creation FILETIMEs; a child really older than the pid's current holder (a reused pid) is still refused.
    text=CANDIDATE.read_text(encoding="utf-8")
    block=re.search(r"(?s)if \(-not \('MlvLaneJob' -as \[type\]\)\) \{\s*Add-Type -TypeDefinition @'\r?\n(.*?)\r?\n'@",text).group(1)
    walk=block[block.index("public static DescendantWalk SnapshotDescendants"):]
    assert ".StartTime" not in walk, "the tree walk compares Process.StartTime, which is local time and runs backward when daylight time ends"
    import datetime as dt
    parent=int(dt.datetime(2026,11,1,6,59,59,tzinfo=dt.timezone.utc).timestamp()*10_000_000)+116444736000000000
    child=parent+2*10_000_000
    script=tmp_path/"age.ps1"
    script.write_text("param($P,$C)\nAdd-Type -TypeDefinition @'\n"+block+"\n'@\n'{0} {1}' -f [MlvLaneJob]::StartedBeforeParent([long]$C,[long]$P), [MlvLaneJob]::StartedBeforeParent([long]$P,[long]$C)\n",encoding="ascii")
    r=subprocess.run([PWSH,"-NoProfile","-NonInteractive","-File",str(script),str(parent),str(child)],capture_output=True,text=True,timeout=max(LANE_RUN_TIMEOUT_SEC,120))
    assert r.stdout.strip().splitlines()[-1:]==["False True"],(r.stdout,r.stderr)


# VISUAL-JUDGE-TERRA-LANE-1 r15 (Dot B5 = adversary A1 on 05e95288; adversary A2 = Dot B6). Everything below runs the real MlvLaneJob type and the real Stop-CodexDirectChildTree, in a lane.
# Injection seams, each a text mutation and none in the shipped script:
#   _stale_row: pid reuse cannot be forced, so the snapshot's table gains the row a stale enumeration would hold (R -> x) just after it closes, with x really held by another process.
#   _parent_reads_newer: a clock cannot be stepped on a shared host, so the parent's creation time is read one hour late, which leaves a real child reading older than its parent.
#   $Proc.Kill(): stands for the runtime's tree kill missing a process, which its IsParentOf does when a child reads older (runtime-il.txt, r15 run dir: pwsh 7.6.9, .NET 10.0.14).
# Mutations that must go red, each executed below by test_r15_mutation_*:
#   parent check removed; parent check on a separately opened handle (seen by a spy at the one NtQueryInformationProcess call, because two opens cannot be raced here);
#   mismatch treated as uncertain but still killed; older-than-parent treated as killed; older-than-parent accepted as a member.
_DIRECT_STDIN_THROW = "throw [System.IO.IOException]::new('fixture-stdin-write-failed')\n"
_SNAPSHOT_CLOSED = "} finally { CloseHandle(snap); }\n"
_PARENT_CREATED = "parentCreated=CreatedFileTime(parent)"
_PARENT_READ = "parentPid=ParentPidOf(read)"
_MISMATCH_BRANCH = 'if(parentPid!=parent.Id) { seen.NoteIfAnyBelow(kids,id); kid.Dispose(); continue; }'
_OLDER_BRANCH = 'if(StartedBeforeParent(created,parentCreated)) { seen.Note("older-than-parent"); kid.Dispose(); continue; }'
_ACCEPT = "seen.Members.Add(kid); walk.Enqueue(kid);"
_READ_CALL = "int status=NtQueryInformationProcess(process,0,"
# CONTAINMENT-KID-READ-ACCESS-DENIED-1: the parent read is on the walk's query-limited handle 'read', which holds the process while the handle the kill uses is opened.
# The spy records the handle the one parent read used; acceptance requires it to be 'read', and the kill's handle to be the same kernel object (CompareObjectHandles).
_SPY = _chain(_replacing(_READ_CALL,"fixtureRead=process;\n    "+_READ_CALL),
              _replacing("  static int ParentPidOf(IntPtr process) {\n","  static IntPtr fixtureRead;\n  [DllImport(\"kernelbase.dll\")] static extern bool CompareObjectHandles(IntPtr a, IntPtr b);\n  static int ParentPidOf(IntPtr process) {\n"),
              _replacing(_ACCEPT,'if(fixtureRead!=read || !CompareObjectHandles(read,kid.Handle)) throw new Win32Exception(5,"fixture-parent-read-on-another-handle");\n          '+_ACCEPT))


def _ps_path(path):
    return str(path).replace(chr(39),chr(39)*2)


def _stale_row(rows_below=False):
    # R -> x, as the snapshot would have recorded it before x changed hands. The replacement did not exist then, so its own children (ping.exe has a conhost) are taken back out of the table.
    # With rows_below, the snapshot also saw a descendant under x's old holder.
    below='kids[int.Parse(stale)]=new List<int>(new int[]{Process.GetCurrentProcess().Id});\n' if rows_below else ""
    return _replacing(_SNAPSHOT_CLOSED,_SNAPSHOT_CLOSED+'string stale=Environment.GetEnvironmentVariable("MLV_FIXTURE_STALE_KID");\nkids.Remove(int.Parse(stale));\nif(!kids.ContainsKey(root.Id)) kids[root.Id]=new List<int>();\nkids[root.Id].Add(int.Parse(stale));\n'+below)


def _parent_reads_newer():
    return _replacing(_PARENT_CREATED,_PARENT_CREATED+"+36000000000L")


def _start_replacement(out):
    # The replacement U: started after the root, so it is younger and passes the age check, with the lane as its parent Q, so it is no descendant of the root.
    return (f"$uPsi=[Diagnostics.ProcessStartInfo]::new('ping.exe','-n 150 127.0.0.1'); $uPsi.UseShellExecute=$false; $uPsi.CreateNoWindow=$true; $uProc=[Diagnostics.Process]::Start($uPsi)\n"
            f"[IO.File]::WriteAllText('{_ps_path(out)}',(@{{pid=$uProc.Id;createdUtc=$uProc.StartTime.ToUniversalTime().ToString('o')}}|ConvertTo-Json -Compress))\n"
            "$env:MLV_FIXTURE_STALE_KID=[string]$uProc.Id\n")


def _stopped_lane(tree,*extra,before_throw=""):
    muts=[_stdin_write_fails_while("$env:MLV_FIXTURE_GRAND")]
    if before_throw: muts.append(_replacing(_DIRECT_STDIN_THROW,before_throw+_DIRECT_STDIN_THROW))
    muts.extend(extra)
    cmd,env,receipt=prepare(tree,"hold",lane="sol",mutation=_chain(*muts))
    r=_run_lane_to_files(cmd,env,tree["root"])
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode!=0 and "fixture-stdin-write-failed" in (q["failure"] or ""),(r.returncode,q)
    return q


def _state(root,name):
    return json.loads((root/name).read_text(encoding="utf-8-sig"))


def _lives(item):
    return identity(item["pid"])==item["createdUtc"]


@pytest.fixture
def stale_tree(fixture_tree):
    yield fixture_tree
    p=fixture_tree["root"]/"replacement.json"
    if p.exists():
        try: stop_exact(json.loads(p.read_text(encoding="utf-8")))
        except Exception: pass


def _stale_lane(tree,*extra,rows_below=False):
    root=tree["root"]
    q=_stopped_lane(tree,_stale_row(rows_below),*extra,before_throw=_start_replacement(root/"replacement.json"))
    u=json.loads((root/"replacement.json").read_text(encoding="utf-8"))
    assert u["createdUtc"]>_state(root,"child.json")["createdUtc"], "the schedule needs the replacement younger than the root, or the age check alone would refuse it"
    return q,u


def test_r15_b5_a_snapshot_pid_now_held_by_a_younger_unrelated_process_is_never_killed(stale_tree):
    # Dot B5's schedule: the snapshot saw R -> x; x now belongs to U, younger than R, with another parent. The root tree kill succeeds and leaves U alone; the explicit loop must too.
    root=stale_tree["root"]
    q,u=_stale_lane(stale_tree)
    assert _lives(u), f"the lane killed a process that was never in the tree: {q.get('codexDirectChildStop')}"
    wait_absent(_state(root,"child.json"),5)
    wait_absent(_state(root,"grand.json"),5)
    assert q["codexDirectChildStop"]=="killed",q


def test_r15_b5_a_replaced_pid_with_a_descendant_row_below_it_is_uncertainty_and_the_replacement_lives(stale_tree):
    # The snapshot also saw a process under x. With x's old holder gone, nothing can show that process is gone, so 'killed' would claim more than was seen.
    q,u=_stale_lane(stale_tree,rows_below=True)
    assert _lives(u),q
    assert q["codexDirectChildStop"]=="uncertain:descendant-unreachable",q
    assert "codex-direct-child-uncertain:descendant-unreachable" in q["failure"],q


def test_r15_a2_a_real_child_reading_older_with_the_runtime_kill_missing_it_is_uncertain_and_not_killed_by_the_loop(fixture_tree):
    # A2 and Dot B6 together: the parent matches and the child reads older, so a clock step and a reused parent pid cannot be told apart. The runtime's tree kill misses it too.
    # The lane must not kill it on that evidence and must not say 'killed'.
    root=fixture_tree["root"]
    q=_stopped_lane(fixture_tree,_parent_reads_newer(),_replacing(_DIRECT_KILL,"$Proc.Kill()"))
    wait_absent(_state(root,"child.json"),5)
    assert _lives(_state(root,"grand.json")), "the explicit loop killed a process whose ancestry it could not establish"
    assert q["codexDirectChildStop"]=="uncertain:older-than-parent",f"the child is alive and the receipt says {q['codexDirectChildStop']}"
    assert "codex-direct-child-uncertain:older-than-parent" in q["failure"],q


def test_r15_a2_a_child_reading_older_is_uncertain_even_when_the_runtime_kill_took_it(fixture_tree):
    # The runtime read its own clock and took the child. The walk still refused it and never saw it exit, so the answer stays what was observed.
    q=_stopped_lane(fixture_tree,_parent_reads_newer())
    assert q["codexDirectChildStop"]=="uncertain:older-than-parent",q


def test_r15_control_a_snapshot_pid_held_by_an_older_unrelated_process_is_never_killed(fixture_tree):
    # The older-pid control. Green on 05e95288 through the age check, and after the fix through the parent check.
    root=fixture_tree["root"]
    older=subprocess.Popen(["ping.exe","-n","150","127.0.0.1"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,stdin=subprocess.DEVNULL,creationflags=subprocess.CREATE_NO_WINDOW)
    try:
        q=_stopped_lane(fixture_tree,_stale_row(),before_throw=f"$env:MLV_FIXTURE_STALE_KID='{older.pid}'\n")
        assert older.poll() is None, "the lane killed an older process that was never in the tree"
        wait_absent(_state(root,"grand.json"),5)
        assert q["codexDirectChildStop"]=="killed",q
    finally:
        older.kill(); older.wait(10)


def test_r15_control_a_candidate_that_cannot_be_read_is_uncertain_and_never_killed_by_the_loop(fixture_tree):
    # The unreadable control, green on 05e95288 too: every creation-time read except the root's is refused, as for a process this account may not open.
    root=fixture_tree["root"]
    refuse=_replacing("  static Int64 CreatedFileTime(IntPtr process) {\n",'  [DllImport("kernel32.dll")] static extern int GetProcessId(IntPtr process);\n  static Int64 CreatedFileTime(IntPtr process) {\n    if(GetProcessId(process).ToString()!=Environment.GetEnvironmentVariable("MLV_FIXTURE_READABLE")) throw new Win32Exception(5,"fixture-unreadable");\n')
    q=_stopped_lane(fixture_tree,refuse,_replacing(_DIRECT_KILL,"$Proc.Kill()"),before_throw="$env:MLV_FIXTURE_READABLE=[string]$proc.Id\n")
    assert q["codexDirectChildStop"].startswith("uncertain:"),q
    assert _lives(_state(root,"grand.json")),q


def test_r15_ancestry_that_cannot_be_read_is_typed_and_the_candidate_is_not_killed(fixture_tree):
    # The parent read itself is refused. The token names it, the candidate is left alone, and the root is still stopped.
    root=fixture_tree["root"]
    q=_stopped_lane(fixture_tree,_replacing(_PARENT_READ,_PARENT_READ+';\n          if(kid.Id!=0) throw new Win32Exception(5,"fixture-ancestry-refused")'),_replacing(_DIRECT_KILL,"$Proc.Kill()"))
    # The injected refusal is Win32Exception(5) on the candidate's own read, so the token names that site and code.
    assert q["codexDirectChildStop"]=="uncertain:ancestry-unreadable:kid-read:5",q
    assert "codex-direct-child-uncertain:ancestry-unreadable:kid-read:5" in q["failure"],q
    wait_absent(_state(root,"child.json"),5)
    assert _lives(_state(root,"grand.json")),q


def test_r15_a_valid_child_is_accepted_on_the_handle_the_kill_then_uses(fixture_tree):
    # A spy, not a race: two opens of one pid cannot be raced here. The one NtQueryInformationProcess call records its handle, and acceptance requires it to be the handle the lane keeps,
    # so a parent read through any other open fails here. The runtime kill misses the child, so its death also shows the walk accepted it on that read.
    root=fixture_tree["root"]
    q=_stopped_lane(fixture_tree,_SPY,_replacing(_DIRECT_KILL,"$Proc.Kill()"))
    wait_absent(_state(root,"grand.json"),5)
    assert q["codexDirectChildStop"]=="killed",q


def test_r15_mutation_parent_check_removed_kills_the_replacement(stale_tree):
    q,u=_stale_lane(stale_tree,_replacing("parentPid!=parent.Id","parentPid==int.MinValue"))
    assert not _lives(u),q


def test_r15_mutation_mismatch_marked_uncertain_but_still_killed_kills_the_replacement(stale_tree):
    q,u=_stale_lane(stale_tree,_replacing(_MISMATCH_BRANCH,'if(parentPid!=parent.Id) { seen.Note("ancestry-unreadable"); seen.Members.Add(kid); continue; }'))
    assert not _lives(u) and q["codexDirectChildStop"]=="uncertain:ancestry-unreadable",q


def test_r15_mutation_parent_read_on_a_separately_opened_handle_is_seen_by_the_spy(fixture_tree):
    q=_stopped_lane(fixture_tree,_SPY,_replacing(_PARENT_READ,"parentPid=ParentPidOf(Process.GetProcessById(kid.Id).Handle)"))
    assert q["codexDirectChildStop"]=="uncertain:tree-unreadable",q


def test_r15_mutation_older_than_parent_treated_as_killed_answers_killed_with_the_child_alive(fixture_tree):
    root=fixture_tree["root"]
    q=_stopped_lane(fixture_tree,_parent_reads_newer(),_replacing(_DIRECT_KILL,"$Proc.Kill()"),_replacing(_OLDER_BRANCH,"if(StartedBeforeParent(created,parentCreated)) { kid.Dispose(); continue; }"))
    assert q["codexDirectChildStop"]=="killed" and _lives(_state(root,"grand.json")),q


def test_r15_mutation_older_than_parent_accepted_as_a_member_kills_the_child(fixture_tree):
    root=fixture_tree["root"]
    q=_stopped_lane(fixture_tree,_parent_reads_newer(),_replacing(_DIRECT_KILL,"$Proc.Kill()"),_replacing(_OLDER_BRANCH,"if(StartedBeforeParent(created,parentCreated)) { }"))
    wait_absent(_state(root,"grand.json"),5)
    assert q["codexDirectChildStop"]=="killed",q


# CONTAINMENT-KID-READ-ACCESS-DENIED-1: hosted CI read 'uncertain:ancestry-unreadable:kid-read:5' three times (PR 420 job 128859524832 on :2660, PR 766 job 128492230194 and
# PR 775 job 128881183190 on :2678). Every Windows host keeps processes whose parent pid is free (csrss, wininit, winlogon: their smss instance has exited). When a lane's
# process is handed that recycled pid, the snapshot lists such an older process under it, ahead of the real children. The walk opened each candidate through Process.Handle,
# which asks for PROCESS_ALL_ACCESS; a protected process refuses that with 5 even to an elevated account, although the reads need only PROCESS_QUERY_LIMITED_INFORMATION.
# That is a possible mechanism for the hosted reads, not their proven cause: no receipt names the process (cause UNKNOWN). The older process is real. Two seams: the parent
# pid it reports stands for the recycled pid (that cannot be forced on a shared host), and _grants_only stands for what it grants, because on an elevated host a DACL does not
# bind a debug-privileged reader (r2, see _grants_only). Its real DACL still matches the seam, for hosts where it does bind.
def _set_process_dacl(handle,sddl):
    import ctypes, ctypes.wintypes as w
    adv=ctypes.WinDLL("advapi32",use_last_error=True)
    adv.ConvertStringSecurityDescriptorToSecurityDescriptorW.argtypes=[w.LPCWSTR,w.DWORD,ctypes.POINTER(ctypes.c_void_p),ctypes.c_void_p]
    adv.GetSecurityDescriptorDacl.argtypes=[ctypes.c_void_p,ctypes.POINTER(w.BOOL),ctypes.POINTER(ctypes.c_void_p),ctypes.POINTER(w.BOOL)]
    adv.SetSecurityInfo.argtypes=[w.HANDLE,ctypes.c_int,w.DWORD,ctypes.c_void_p,ctypes.c_void_p,ctypes.c_void_p,ctypes.c_void_p]
    k32=ctypes.WinDLL("kernel32",use_last_error=True)
    k32.LocalFree.argtypes=[ctypes.c_void_p]
    sd=ctypes.c_void_p()
    assert adv.ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl,1,ctypes.byref(sd),None), ctypes.get_last_error()
    try:   # r2 (adversary advisory A1 on 30679c0e): the descriptor is the caller's to LocalFree
        present=w.BOOL(); dacl=ctypes.c_void_p(); defaulted=w.BOOL()
        assert adv.GetSecurityDescriptorDacl(sd,ctypes.byref(present),ctypes.byref(dacl),ctypes.byref(defaulted)), ctypes.get_last_error()
        rc=adv.SetSecurityInfo(int(handle),6,4,None,None,dacl,None)   # SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION
        assert rc==0, rc
    finally:
        k32.LocalFree(sd)


def _older_process(sddl):
    # Started before the lane, so it is older than the lane's process by creation time and by the kernel's process count. Popen's own handle was opened before the DACL
    # changed, so it keeps the rights to stop it at the end.
    older=subprocess.Popen(["ping.exe","-n","150","127.0.0.1"],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,stdin=subprocess.DEVNULL,creationflags=subprocess.CREATE_NO_WINDOW)
    try:
        _set_process_dacl(older._handle,sddl)
    except BaseException:   # r2 (adversary advisory A1 on 3d170b25): no caller's finally covers it yet, so a failed setup stops it here
        older.kill(); older.wait(10)
        raise
    return older


_QUERY_LIMITED_ONLY = "D:(A;;0x1000;;;WD)"   # PROCESS_QUERY_LIMITED_INFORMATION, what a protected process grants an elevated account
_NOTHING = "D:"                               # no access to anyone: genuinely unreadable


def _listed_first_under_the_root():
    # The snapshot lists processes in creation order, so an older process under a recycled pid comes ahead of the real children: its note is the one that stands.
    return _replacing(_SNAPSHOT_CLOSED,_SNAPSHOT_CLOSED+'string stale=Environment.GetEnvironmentVariable("MLV_FIXTURE_STALE_KID");\nkids.Remove(int.Parse(stale));\nif(!kids.ContainsKey(root.Id)) kids[root.Id]=new List<int>();\nkids[root.Id].Insert(0,int.Parse(stale));\n')


def _reports_the_recycled_parent():
    # The older process's recorded parent pid is the pid the lane's process now holds, as for csrss after its smss instance exited.
    return _replacing(_MISMATCH_BRANCH,'if(id.ToString()==Environment.GetEnvironmentVariable("MLV_FIXTURE_STALE_KID")) parentPid=parent.Id;\n        '+_MISMATCH_BRANCH)


# r2 (hosted CI red on 04be52f7: run 42538300582, job 128907409388, the two tests that need a real DACL to refuse an open read 'killed'). The runner is an elevated
# administrator, and System.Diagnostics.ProcessManager's static constructor enables SeDebugPrivilege (LookupPrivilegeValue("SeDebugPrivilege"), AdjustTokenPrivileges;
# pwsh 7.6.9, .NET 10.0.14). That privilege passes every DACL check on a process that is not protected, so a DACL cannot make a fixture process refuse an elevated reader.
# What the older process refuses is therefore a seam at the walk's one candidate open: for the older process's pid, a request for any right outside 'grants' fails with 5,
# which is how a protected process answers any caller. Every open of that pid is logged, so a run in which the older process never reached the kid read fails on that
# premise, loudly, instead of reading 'killed'.
def _grants_only(grants,log):
    return _replacing('  [DllImport("kernel32.dll", SetLastError=true)]\n  static extern IntPtr OpenProcess(uint access, bool inheritHandle, int processId);\n',
        '  [DllImport("kernel32.dll", EntryPoint="OpenProcess", SetLastError=true)]\n  static extern IntPtr FixtureRealOpenProcess(uint access, bool inheritHandle, int processId);\n'
        '  static IntPtr OpenProcess(uint access, bool inheritHandle, int processId) {\n'
        '    if(processId.ToString()==Environment.GetEnvironmentVariable("MLV_FIXTURE_STALE_KID")) {\n'
        f'      bool refused=(access & ~0x{grants:X}U)!=0;\n'
        f'      System.IO.File.AppendAllText(@"{log}",access.ToString("X")+(refused ? " refused" : " opened")+"\\n");\n'
        '      if(refused) { Marshal.SetLastPInvokeError(5); return IntPtr.Zero; }\n'
        '    }\n'
        '    return FixtureRealOpenProcess(access,inheritHandle,processId);\n'
        '  }\n')


def _orphan_lane(tree,older,*extra,grants=0x1000):
    # Returns the receipt and the opens of the older process's pid the walk made, in order.
    log=tree["root"]/"older-opens.txt"
    q=_stopped_lane(tree,_listed_first_under_the_root(),_reports_the_recycled_parent(),_grants_only(grants,log),*extra,before_throw=f"$env:MLV_FIXTURE_STALE_KID='{older.pid}'\n")
    return q,(log.read_text(encoding="utf-8").splitlines() if log.exists() else [])


def test_kid_read_a_protected_older_process_under_a_recycled_pid_is_no_member_and_the_stop_is_killed(fixture_tree):
    # PR 775 / PR 766's shape (:2678 expected 'killed'). The older process is read on a query-limited handle, and the kernel's process count shows it existed before the
    # lane's process, so it was never that process's child: it is neither killed nor a reason for doubt.
    root=fixture_tree["root"]
    older=_older_process(_QUERY_LIMITED_ONLY)
    try:
        q,opens=_orphan_lane(fixture_tree,older)
        assert opens==["1000 opened"],(opens,q)   # the premise: the walk read the older process on a query-limited open
        assert older.poll() is None, "the lane killed an older process that was never in the tree"
        wait_absent(_state(root,"child.json"),5)
        wait_absent(_state(root,"grand.json"),5)
        assert q["codexDirectChildStop"]=="killed",q
    finally:
        older.kill(); older.wait(10)


def test_kid_read_a_protected_older_process_ahead_of_a_child_reading_older_leaves_the_childs_own_word(fixture_tree):
    # PR 420's shape (:2660 expected 'uncertain:older-than-parent'). The older process is listed first; it must not replace the word about the real child.
    root=fixture_tree["root"]
    older=_older_process(_QUERY_LIMITED_ONLY)
    try:
        q,opens=_orphan_lane(fixture_tree,older,_parent_reads_newer(),_replacing(_DIRECT_KILL,"$Proc.Kill()"))
        assert opens==["1000 opened"],(opens,q)
        assert older.poll() is None, "the lane killed an older process that was never in the tree"
        wait_absent(_state(root,"child.json"),5)
        assert _lives(_state(root,"grand.json")), "the explicit loop killed a process whose ancestry it could not establish"
        assert q["codexDirectChildStop"]=="uncertain:older-than-parent",q
    finally:
        older.kill(); older.wait(10)


def test_kid_read_control_an_older_process_that_cannot_be_read_at_all_stays_uncertain_and_lives(fixture_tree):
    # The unreadable control: nothing is granted, so nothing about it can be shown. It is never killed, and 'killed' is never claimed. The refusal is the seam's (grants=0):
    # the real no-grant DACL alone did not refuse the elevated, debug-privileged reader on the hosted runner (r2).
    root=fixture_tree["root"]
    older=_older_process(_NOTHING)
    try:
        q,opens=_orphan_lane(fixture_tree,older,grants=0)
        assert opens==["1000 refused"],(opens,q)   # the premise: the older process was a candidate, and its read was refused
        assert older.poll() is None, "the lane killed a process it could not read"
        wait_absent(_state(root,"child.json"),5)
        assert q["codexDirectChildStop"]=="uncertain:ancestry-unreadable:kid-read:5",q
        assert "codex-direct-child-uncertain:ancestry-unreadable:kid-read:5" in q["failure"],q
    finally:
        older.kill(); older.wait(10)


def test_kid_read_control_an_unread_process_count_proves_nothing_and_the_clock_word_stands(fixture_tree):
    # Fail-closed control for the count: when it cannot be read (0), the older process is judged by its clock alone, which a recycled pid and a clock step share. Uncertain, alive.
    older=_older_process(_QUERY_LIMITED_ONLY)
    try:
        q,opens=_orphan_lane(fixture_tree,older,_replacing("sequence=SequenceOf(read);","sequence=0;"))
        assert opens==["1000 opened"],(opens,q)
        assert older.poll() is None, "the lane killed a process it could not place in the tree"
        assert q["codexDirectChildStop"]=="uncertain:older-than-parent",q
    finally:
        older.kill(); older.wait(10)


def test_kid_read_mutation_reads_on_a_full_access_open_again_read_as_unreadable(fixture_tree):
    # The mask is what matters: the same read through a PROCESS_ALL_ACCESS open is refused with 5 by a process that grants query-limited only (the seam: a real DACL does
    # not refuse a debug-privileged reader, r2), and the token is the one hosted CI saw.
    older=_older_process(_QUERY_LIMITED_ONLY)
    try:
        q,opens=_orphan_lane(fixture_tree,older,_replacing("OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,false,id)","OpenProcess(0x1FFFFF,false,id)"))
        assert opens==["1FFFFF refused"],(opens,q)
        assert older.poll() is None,q
        assert q["codexDirectChildStop"]=="uncertain:ancestry-unreadable:kid-read:5",q
    finally:
        older.kill(); older.wait(10)


# VISUAL-JUDGE-TERRA-LANE-1 r15 fix iteration 1 (adversary A1 on 82faecd9): CreateProcess reads its command line up to the first NUL, so a NUL in one argument drops every argument after it,
# the explicit read-only sandbox and the MCP disables among them, while the receipt records the intended authority. `pwsh -File` cannot carry a NUL, so this is the finding's own route, the call operator.
def _lane_with_model_ending_in_nul(cmd,root):
    at=cmd.index("-File")
    parts=[]
    for token in cmd[at+2:]:
        parts.append(token if token.startswith("-") else "'"+token.replace("'","''")+"'")
    call=root/"call-lane.ps1"
    call.write_text("& '"+cmd[at+1].replace("'","''")+"' "+" ".join(parts)+" -ModelOverride ('gpt-6.1-terra'+[char]0)\nexit $LASTEXITCODE\n",encoding="utf-8")
    return cmd[:at+1]+[str(call)]


@pytest.mark.parametrize("lane,images",[("sol",False),("terra",True),("sonnet",False)],ids=["direct-codex","codex-image-host","claude-host"])
def test_r15_iter1_a1_a_nul_in_an_argument_is_refused_before_any_provider_runs(fixture_tree,lane,images):
    root=fixture_tree["root"]
    cmd,env,receipt=prepare(fixture_tree,"normal",lane=lane)
    if images:
        png=root/"strip.png"; _write_png(png,b"r15-nul")
        cmd=cmd+["-ImagePaths",str(png)]
    r=_run_lane_to_files(_lane_with_model_ending_in_nul(cmd,root),env,root)
    seen=json.loads((root/"args.json").read_text(encoding="utf-8-sig")) if (root/"args.json").exists() else None
    assert seen is None, f"a provider ran with a command line cut at the NUL: {seen}"
    assert r.returncode!=0, r.returncode
    assert "argv-nul-refused" in (root/"lane.stderr.txt").read_text(encoding="utf-8",errors="replace")+(receipt.read_text(encoding="utf-8") if receipt.exists() else "")


# VISUAL-JUDGE-TERRA-LANE-1 r16 (OPEN A1 on feeea1f9): the image host's frame encodes each field with Encoding.Unicode's replacement fallback, so a lone surrogate arrives as U+FFFD: a path to a DIFFERENT
# directory, whose file the child reads while the held snapshot verifies. Refused where the path enters, so no frame, sibling site or provider ever sees one. The run-dir rows are the adversary's own schedule.
# `pwsh -File` replaces a lone surrogate with U+FFFD before the script sees it (measured on this suite's first RED run: the receipt landed in the FFFD directory), so these go through the call operator, written as ASCII.
def _ps_text(s):
    units=[int.from_bytes(s.encode("utf-16-le","surrogatepass")[i:i+2],"little") for i in range(0,len(s.encode("utf-16-le","surrogatepass")),2)]
    return "("+"+".join("[string][char]"+hex(u) for u in units)+")"


def _through_the_call_operator(cmd,root,cwd=None):
    at=cmd.index("-File")
    params=[t if t.startswith("-") else _ps_text(t) for t in cmd[at+2:]]
    call=root/"call-lane.ps1"
    enter="Set-Location -LiteralPath "+_ps_text(str(cwd))+"\n" if cwd else ""
    call.write_text(enter+"& "+_ps_text(cmd[at+1])+" "+" ".join(params)+"\nexit $LASTEXITCODE\n",encoding="ascii")
    return cmd[:at+1]+[str(call)]


def _lane_with_lone_surrogate(fixture_tree,route,lone):
    root=fixture_tree["root"]
    png=root/"strip.png"; _write_png(png,b"original bytes P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache); env["MLV_FIXTURE_IMAGE_BYTES"]=str(root/"image-bytes.json")
    replaced="�"*len(lone)
    if route=="run-dir":
        run_dir=root/("judge"+lone); run_dir.mkdir()
        other=root/("judge"+replaced); other.mkdir(); (other/"terra-001.image-01.png").write_bytes(b"\x89PNG\r\n\x1a\n"+b"DIFFERENT bytes Q")
        cmd[cmd.index("-RunDir")+1]=str(run_dir); receipt=run_dir/"terra-001.receipt.json"
    elif route=="work-dir":
        work=root/("work"+lone); work.mkdir(); (root/("work"+replaced)).mkdir()
        cmd[cmd.index("-WorkDir")+1]=str(work)
    elif route=="relative-run-dir":
        (root/("cwd"+lone)).mkdir(); (root/("cwd"+replaced)/"judge").mkdir(parents=True)
        cmd[cmd.index("-RunDir")+1]="judge"; receipt=root/("cwd"+lone)/"judge"/"terra-001.receipt.json"
    elif route=="image-path":
        renamed=root/("strip"+lone+".png"); png.rename(renamed); png=renamed
    elif route=="argv":
        cmd=cmd+["-ModelOverride","gpt-6.1-terra"+lone]
    return cmd+["-ImagePaths",str(png)],env,receipt


@pytest.mark.parametrize("route,lone",[("run-dir","\ud800"),("run-dir","\udc00"),("run-dir","\udc00\ud800"),("relative-run-dir","\ud800"),("work-dir","\ud800"),("image-path","\ud800"),("argv","\ud800")],
                         ids=["run-dir-lone-high","run-dir-lone-low","run-dir-reversed-pair","relative-run-dir","work-dir","image-path","argv"])
def test_r16_a1_a_lone_surrogate_is_refused_before_any_provider_runs(fixture_tree,route,lone):
    root=fixture_tree["root"]
    cmd,env,receipt=_lane_with_lone_surrogate(fixture_tree,route,lone)
    r=_run_lane_to_files(_through_the_call_operator(cmd,root,cwd=root/("cwd"+lone) if route=="relative-run-dir" else None),env,root)
    text=(root/"lane.stderr.txt").read_text(encoding="utf-8",errors="replace")+(receipt.read_text(encoding="utf-8") if receipt.exists() else "")
    seen=(root/"image-bytes.json").read_text(encoding="utf-8-sig") if (root/"image-bytes.json").exists() else None
    entry=json.loads(receipt.read_text(encoding="utf-8")).get("imagePaths") if receipt.exists() else None
    assert not (root/"args.json").exists(), ascii(("a provider ran on a path holding a lone surrogate",(root/"args.json").read_text(encoding="utf-8-sig"),seen,entry))
    assert r.returncode!=0, r.returncode
    assert "lone-surrogate-refused" in text, ascii(text[-2000:])


# A codex lane meets the launch bound as well (the run-dir row above). A claude lane has only the check after Resolve-Path when the surrogate comes from a relative -RunDir's current directory.
def _claude_lane_with_relative_run_dir_in_lone_surrogate_cwd(fixture_tree,mutation=None):
    root=fixture_tree["root"]; lone="\ud800"
    (root/("cwd"+lone)).mkdir(); (root/"cwd�"/"judge").mkdir(parents=True)
    cmd,env,_=prepare(fixture_tree,"normal",lane="sonnet",mutation=mutation)
    cmd[cmd.index("-RunDir")+1]="judge"
    r=_run_lane_to_files(_through_the_call_operator(cmd,root,cwd=root/("cwd"+lone)),env,root)
    return r,(root/"lane.stderr.txt").read_text(encoding="utf-8",errors="replace")+(root/"lane.stdout.txt").read_text(encoding="utf-8",errors="replace")


def test_r16_a1_a_claude_lane_is_refused_on_a_relative_run_dir_under_a_lone_surrogate(fixture_tree):
    r,text=_claude_lane_with_relative_run_dir_in_lone_surrogate_cwd(fixture_tree)
    assert r.returncode!=0 and "lone-surrogate-refused" in text and not (fixture_tree["root"]/"args.json").exists(), ascii(text[-2000:])


def test_r16_mutation_no_check_after_resolving_leaves_the_claude_lane_unrefused(fixture_tree):
    _,text=_claude_lane_with_relative_run_dir_in_lone_surrogate_cwd(fixture_tree,mutation=_replacing("Assert-NoLoneSurrogate -Text @($RunDir)\n",""))
    assert "lone-surrogate-refused" not in text, ascii(text[-2000:])


@pytest.mark.parametrize("name",["judge\U0001F600","judge�"],ids=["whole-pair","literal-replacement-character"])
def test_r16_control_a_well_formed_run_dir_reaches_the_child_unchanged_and_verifies(fixture_tree,name):
    root=fixture_tree["root"]
    cmd,env,_=_lane_with_lone_surrogate(fixture_tree,"none","")
    run_dir=root/name; run_dir.mkdir()
    cmd[cmd.index("-RunDir")+1]=str(run_dir)
    r=_run_lane_to_files(_through_the_call_operator(cmd,root),env,root)
    receipt=run_dir/"terra-001.receipt.json"
    assert r.returncode==0, ascii((root/"lane.stderr.txt").read_text(encoding="utf-8",errors="replace")[-2000:])
    seen=json.loads((root/"image-bytes.json").read_text(encoding="utf-8-sig"))
    entry=json.loads(receipt.read_text(encoding="utf-8"))["imagePaths"][0]
    assert name in seen[0]["path"] and seen[0]["path"]==entry["path"], ascii((entry,seen))
    assert entry["consumedVerified"] is True and seen[0]["sha256"]==entry["sha256"], ascii((entry,seen))


def test_r14_b3_control_an_ordinary_no_image_lane_has_no_stop_to_report(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    r=run_lane(cmd,env)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==0 and q["state"]=="complete",(r.returncode,q)
    assert "codexDirectChildStop" not in q,q


_DIRECT_STOP_ENTRY = "function Stop-CodexDirectChildTree {\n    param([Parameter(Mandatory = $true)][System.Diagnostics.Process]$Proc, [Parameter(Mandatory = $true)][double]$LimitMs)\n"
_TIMEOUT_KILL = "try { $proc.Kill($true) } catch { }\n        try { [void]$proc.WaitForExit(15000) } catch { }\n"
_AFTER_STOPWATCH = "$sw.Stop()\n$exitCode = if ($timedOut) { -1 } else { $proc.ExitCode }\n"


def test_r14_b3_the_stop_wait_is_on_the_lanes_stopwatch_and_a_spent_budget_leaves_the_floor(fixture_tree):
    # The trap of adversary A2 on afdc228b. The throw comes after the stopwatch stopped and with the child alive (the timeout's own kill is left out), so an uncharged wait
    # would not appear in the lane's duration. The stop spends 4 s it would otherwise hide; the budget is gone, so it gets the floor and no more.
    root=fixture_tree["root"]; out=root/"direct-stop.json"
    spy=(f"[System.IO.File]::WriteAllText('{str(out).replace(chr(39),chr(39)*2)}',(@{{limitMs=$LimitMs;stopwatchRunning=$sw.IsRunning}}|ConvertTo-Json -Compress))\n"
         "Start-Sleep -Seconds 4\n")
    muts=[_replacing(_DIRECT_STOP_ENTRY,_DIRECT_STOP_ENTRY+spy),_replacing(_TIMEOUT_KILL,""),
          _replacing(_AFTER_STOPWATCH,"$sw.Stop()\n$script:r14Before=$sw.Elapsed.TotalSeconds\nthrow [System.IO.IOException]::new('fixture-after-stopwatch')\n"+_AFTER_STOPWATCH)]
    # The lane's final elapsed, read at the very end of the process, against the elapsed when the throw came.
    probe=root/"elapsed.json"
    muts.append(lambda text:(f"[System.IO.File]::WriteAllText('{str(probe).replace(chr(39),chr(39)*2)}',(@{{before=$script:r14Before;after=$sw.Elapsed.TotalSeconds}}|ConvertTo-Json -Compress))\n"+_HOLD_STATE_ANCHOR).join(text.rsplit(_HOLD_STATE_ANCHOR,1)))
    cmd,env,receipt=prepare(fixture_tree,"hold",lane="sol",mutation=_chain(*muts))
    cmd[cmd.index("-TimeoutSec")+1]="12"
    r=_run_lane_to_files(cmd,env,root)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    seen=json.loads(out.read_text(encoding="utf-8"))
    assert seen["stopwatchRunning"] is True and seen["limitMs"]==5000.0,seen
    t=json.loads(probe.read_text(encoding="utf-8"))
    assert t["after"]-t["before"]>=3.5,t
    assert q["codexDirectChildStop"]=="killed" and "fixture-after-stopwatch" in (q["failure"] or ""),q
    if (root/"child.json").exists(): wait_absent(json.loads((root/"child.json").read_text(encoding="utf-8-sig")),5)


def test_r14_b3_with_budget_left_the_stop_wait_is_capped_at_its_own_bound(fixture_tree):
    root=fixture_tree["root"]; out=root/"direct-stop.txt"
    spy=f"[System.IO.File]::WriteAllText('{str(out).replace(chr(39),chr(39)*2)}',[string]$LimitMs)\n"
    muts=[_replacing(_DIRECT_STOP_ENTRY,_DIRECT_STOP_ENTRY+spy),_stdin_write_fails_while("$env:MLV_FIXTURE_GRAND")]
    cmd,env,receipt=prepare(fixture_tree,"hold",lane="sol",mutation=_chain(*muts))
    cmd[cmd.index("-TimeoutSec")+1]="600"
    _run_lane_to_files(cmd,env,root)
    assert float(out.read_text())==15000.0,out.read_text()


# VISUAL-JUDGE-TERRA-LANE-1 r14 (Dot B4): the version probe narrowed the shim deadline for its own duration and never put it back, so the lane's budget inherited the probe's.
# The probe's 15 s is shortened only so the test does not wait 15 s; the delay stands for any slow step between the probe and the lane's final shim rehash.
_PROBE_BUDGET = "[int]$TimeoutMs = 15000"
_PROBE_RESOLVE = "$vLaunch = Resolve-CodexShimLaunch -Exe $CodexExe"
_LANE_REHASH = "Set-CodexLaunchStartInfo -Psi $psi -Launch $codexLaunch -Argv $argv -ImageCount @($ImageAttachments).Count"


def _slow_step_before_the_final_rehash(seconds):
    return _replacing(_LANE_REHASH,f"Start-Sleep -Seconds {int(seconds)}\n{_LANE_REHASH}")


@pytest.mark.parametrize("fault",["ok","non-zero-exit","throws"])
def test_r14_b4_the_final_shim_rehash_spends_the_lanes_budget_not_the_budget_of_a_finished_probe(fixture_tree,fault):
    # A successful probe and a failed one (it exits non-zero; its own body throws), each followed by a delayed valid shim read inside a much longer lane budget.
    muts=[_replacing(_PROBE_BUDGET,"[int]$TimeoutMs = 3000"),_slow_step_before_the_final_rehash(5)]
    if fault=="throws": muts.append(_replacing(_PROBE_RESOLVE,"throw 'fixture-probe-threw'"))
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol",mutation=_chain(*muts))
    env=dict(env)
    if fault=="non-zero-exit": env["MLV_FIXTURE_CODEX_VERSION_EXIT"]="7"
    r=run_lane(cmd,env,timeout=max(LANE_RUN_TIMEOUT_SEC,120))
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==0 and q["state"]=="complete",(r.returncode,q)


def test_r14_b4_control_a_real_budget_exhausted_at_the_final_rehash_still_refuses_typed(fixture_tree):
    # The restore gives back the caller's deadline; it does not remove it. A lane budget that really ran out stops at that rehash, as a timeout, and no child starts.
    root=fixture_tree["root"]
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol",mutation=_slow_step_before_the_final_rehash(6))
    cmd[cmd.index("-TimeoutSec")+1]="3"
    r=run_lane(cmd,env,timeout=max(LANE_RUN_TIMEOUT_SEC,120))
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==124,(r.returncode,q)
    assert "codex-shim-unreadable" not in (q["failure"] or ""),q
    assert not (root/"child.json").exists(), "a child started after the lane's budget ran out"


class _OplockedFile:
    # A real stalled open: a level 1 oplock whose break is never acknowledged blocks every other open of the file that reads data, while metadata stays immediate.
    # Local stand-in for adversary A2's slow share.
    def __init__(self, path):
        import ctypes
        from ctypes import wintypes
        class OVERLAPPED(ctypes.Structure):
            _fields_=[("Internal",ctypes.c_void_p),("InternalHigh",ctypes.c_void_p),("Offset",wintypes.DWORD),("OffsetHigh",wintypes.DWORD),("hEvent",wintypes.HANDLE)]
        self.k=ctypes.WinDLL("kernel32",use_last_error=True)
        self.k.CreateFileW.restype=wintypes.HANDLE
        self.k.CreateFileW.argtypes=[wintypes.LPCWSTR,wintypes.DWORD,wintypes.DWORD,ctypes.c_void_p,wintypes.DWORD,wintypes.DWORD,wintypes.HANDLE]
        self.k.CreateEventW.restype=wintypes.HANDLE
        self.k.CreateEventW.argtypes=[ctypes.c_void_p,wintypes.BOOL,wintypes.BOOL,wintypes.LPCWSTR]
        self.k.DeviceIoControl.argtypes=[wintypes.HANDLE,wintypes.DWORD,ctypes.c_void_p,wintypes.DWORD,ctypes.c_void_p,wintypes.DWORD,ctypes.POINTER(wintypes.DWORD),ctypes.POINTER(OVERLAPPED)]
        self.k.WaitForSingleObject.argtypes=[wintypes.HANDLE,wintypes.DWORD]
        self.k.CloseHandle.argtypes=[wintypes.HANDLE]
        self.h=None; self.ov=OVERLAPPED(); self.path=path; self.ctypes=ctypes; self.wintypes=wintypes
    def __enter__(self):
        end=time.monotonic()+20
        while True:
            h=self.k.CreateFileW(str(self.path),0x80000000,7,None,3,0x40000000,None)
            assert h not in (None,self.ctypes.c_void_p(-1).value), self.ctypes.get_last_error()
            self.ov.hEvent=self.k.CreateEventW(None,True,False,None)
            ret=self.wintypes.DWORD(0)
            ok=self.k.DeviceIoControl(h,0x00090000,None,0,None,0,self.ctypes.byref(ret),self.ctypes.byref(self.ov))
            err=self.ctypes.get_last_error()
            if not ok and err==997:
                self.h=h
                return self
            # A scanner still has the fresh file open, so the oplock was not granted yet.
            self.k.CloseHandle(h); self.k.CloseHandle(self.ov.hEvent)
            assert time.monotonic()<end, f"the oplock was never granted (last error {err})"
            time.sleep(.25)
    def broken(self):
        # True once some other open of the file asked for its data, i.e. that open is now stalled on this oplock.
        return self.k.WaitForSingleObject(self.ov.hEvent,0)==0
    def __exit__(self,*a):
        self.k.CloseHandle(self.h); self.k.CloseHandle(self.ov.hEvent)


def test_r13_adversary_a2_a_shim_whose_open_stalls_is_refused_typed_within_the_read_bound(fixture_tree):
    # adversary A2 on 2d55c467 (fixed in 01fa433d with no RED test, and its asynchronous read left the OPEN unbounded): a shim read that stalls must not hold the lane. An unbounded
    # read parks the launcher past this test's budget with no receipt; the bound answers codex-shim-unreadable.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    with _OplockedFile(fixture_tree["shim"]) as lock:
        r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,90))
        assert lock.broken(), "the launcher never asked for the shim's data, so this test exercised nothing"
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and "codex-shim-unreadable" in text,(r.returncode,text[-4000:])
    assert not (root/"child.json").exists()


def test_too_many_image_paths_are_refused_typed_before_the_codex_child_starts(fixture_tree):
    # r8 (ADV-A2): every accepted -ImagePaths entry became one `-i <snapshot>` pair, and 120 of them pushed the command line past cmd.exe's
    # 8191 characters: the shim answered "The command line is too long." and codex never ran. The launcher must refuse it typed instead.
    root=fixture_tree["root"]; png=root/"s.png"; _write_png(png,b"P")
    cache=_terra_env(fixture_tree)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    # r12 (Dot B1 on c4f381a7): the bound is the native CreateProcess limit of the RESOLVED launch, so the count is the one that passes 32767
    # characters on this host's run dir (120 now fits; see test_r12_dot_b1_a_native_launch_above_the_old_cmd_bound_is_accepted).
    snap=len(str(Path(cmd[cmd.index("-RunDir")+1])/"terra-001.image-001.png"))
    n=32767//(snap+4)+20
    r=run_lane(cmd+["-ImagePaths","|".join([str(png)]*n)],env)
    text=_failure_text(r,receipt)
    assert r.returncode!=0 and "image-args-too-long" in text,(n,r.returncode,text[-4000:])
    assert not (root/"args.json").exists(), "an over-long command line must be refused before the codex child starts"


def test_a_codex_lane_without_image_paths_has_no_image_flag_and_no_receipt_key(fixture_tree):
    cache=fixture_tree["root"]/"models_cache.json"
    cache.write_text(codex_models_cache_text(("gpt-6.1-terra",)),encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert "-i" not in argv and "--image" not in argv
    assert "imagePaths" not in json.loads(receipt.read_text(encoding="utf-8"))


def test_a_claude_lane_with_image_paths_fails_closed_before_any_receipt(fixture_tree):
    root=fixture_tree["root"]; png=root/"strip.png"; _write_png(png,b"x")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sonnet")
    r=run_lane(cmd+["-ImagePaths",str(png)],env)
    assert r.returncode!=0 and "image-paths-codex-only" in r.stderr, (r.stdout,r.stderr)
    assert not receipt.exists() and not (root/"child.json").exists()


def test_image_paths_must_exist_and_be_png_or_jpg(fixture_tree):
    root=fixture_tree["root"]
    gif=root/"strip.gif"; gif.write_bytes(b"GIF89a")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")   # every refusal precedes the receipt slot, so one fixture serves all cases
    for bad,token in ((str(root/"absent.png"),"image-path-missing"),(str(gif),"image-path-bad-extension"),(str(root),"image-path-missing")):
        r=run_lane(cmd+["-ImagePaths",bad],env)
        assert r.returncode!=0 and token in r.stderr, (bad,r.stdout,r.stderr)
        assert not receipt.exists() and not (root/"child.json").exists(), bad
        assert not (root/"args.json").exists(), "a refused image path must never reach the codex launch"


def test_model_override_bypasses_tier_resolution_and_is_recorded(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="luna")
    cmd=cmd+["-ModelOverride","gpt-9-luna-pinned-for-test"]
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[argv.index("-m")+1]=="gpt-9-luna-pinned-for-test"
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["requestedModel"]=="luna"
    assert q["resolvedModel"]=="gpt-9-luna-pinned-for-test"
    assert q["pinnedByOverride"] is True


def test_model_override_on_a_claude_lane_bypasses_the_alias(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sonnet")
    cmd=cmd+["-ModelOverride","claude-sonnet-5-pinned-for-test"]
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[argv.index("--model")+1]=="claude-sonnet-5-pinned-for-test"
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["requestedModel"]=="sonnet"
    assert q["pinnedByOverride"] is True


def test_codex_tier_resolution_fails_closed_when_the_cache_is_unavailable(fixture_tree):
    # No fixture cache exists at this path, so resolution must refuse the launch entirely
    # (a 'failed' receipt naming the reason) rather than pass the bare tier name to `-m`,
    # which codex would silently reject or mis-launch.
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(fixture_tree["root"]/"no-such-cache.json")
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert "codex-tier-resolution-failed" in (q["failure"] or "")
    assert q["resolvedModel"]=="unknown"


# LANE-MODEL-CURRENCY-1 round 2 (sol blocker 2): resolvedModel must never be assigned before the
# child is proven to have run. Tier resolution succeeds (selectedModel gets recorded), but
# Process.Start is made to throw in place of an unstartable codex executable -- the exact
# repro sol gave: "CODEX_EXE is missing or unstartable ... Process.Start then throws".
def test_codex_start_failure_leaves_resolved_model_unknown_with_selected_model_recorded(fixture_tree):
    def mutation(text):
        # r11: the codex launch runs the resolved program (Resolve-CodexShimLaunch) with its literal prefix arguments.
        # r12: the start info is set by Set-CodexLaunchStartInfo (bound, re-hash, FileName/ArgumentList) right before Process.Start.
        old = ("    $proc = [Diagnostics.Process]::Start($psi)\n"
               "}")
        assert text.count(old)==1, "codex Process.Start block text has moved; update this fixture mutation"
        new = ("    throw [ComponentModel.Win32Exception]::new(2, 'fixture-codex-start-failure')\n"
               "}")
        return text.replace(old, new)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol",mutation=mutation)
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert q["requestedModel"]=="sol"
    assert q["selectedModel"]=="gpt-6-sol", "the pre-launch choice must still be recorded"
    assert q["resolvedModel"]=="unknown", "a model that never ran must never be named resolvedModel"


# CODEX-RESOLVER-UNTYPED-EDGE-1 (fable hardening): a resolver that emits well-formed JSON
# lacking an 'ok' key (e.g. a corrupted resolve-codex-tier.py) must still fail closed through
# the SAME typed 'codex-tier-resolution-failed' token as an ordinary ok:false result, not a raw
# StrictMode PropertyNotFoundException message.
def test_codex_resolver_degenerate_json_without_ok_field_fails_closed_with_typed_token(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    resolver=fixture_tree["root"]/"resolve-codex-tier.py"
    resolver.write_text("import json\nprint(json.dumps({}))\n", encoding="utf-8")
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert "codex-tier-resolution-failed" in (q["failure"] or "")
    assert q["resolvedModel"]=="unknown"


@pytest.mark.parametrize("out", [
    '[{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"2026-12-04T00:00:00.123456789Z"}]',
    '{"ok":"false","tier":"luna","resolvedModel":"gpt-6-luna"}',
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6-luna","fetchedAt":"2026-12-04T00:00:00Z"}',
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol\\n","fetchedAt":"2026-12-04T00:00:00Z"}'])
def test_codex_resolver_result_the_lane_cannot_trust_fails_closed(fixture_tree, out):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r2b (r2b pass 2 A3): ConvertFrom-Json unwrapped a one-element array
    # and read "false" as true, so the lane ran with a null stamp or another tier's model. The result
    # must be a JSON object, ok must be JSON true, and resolvedModel a whole gpt-<version>-<tier> slug.
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    (fixture_tree["root"]/"resolve-codex-tier.py").write_text("import sys\nsys.stdout.write(%r)\n" % out, encoding="utf-8")
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed" and "codex-tier-resolution-failed" in (q["failure"] or ""), q.get("failure")
    assert q["resolvedModel"]=="unknown"


# r5 (r4 pass A9): the consumers now refuse a stamp more than 7 days old, so a success fixture is stamped now.
_R3_STAMP = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime()) + ".123456789Z"


@pytest.mark.parametrize("out", [
    # A1: a member given twice (the first string won, the last ok won)
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","resolvedModel":null,"fetchedAt":"%s"}' % _R3_STAMP,
    '{"ok":false,"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"%s"}' % _R3_STAMP,
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"%s","fetchedAt":false}' % _R3_STAMP,
    # A2: a culture comparison ignores U+00AD, so 'fetched<SHY>At' was read as fetchedAt
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetched\\u00adAt":"%s"}' % _R3_STAMP,
    '{"ok":true,"tier":"so\\u00adl","resolvedModel":"gpt-6.2-sol","fetchedAt":"%s"}' % _R3_STAMP,
    # A3: a contrary tier, a stamp that is not catalogue text, a missing stamp, a non-string writer version
    '{"ok":true,"tier":"luna","resolvedModel":"gpt-6.2-sol","fetchedAt":"%s"}' % _R3_STAMP,
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":{"from":"luna"}}',
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"yesterday"}',
    # r5 (r4 pass A9): a well-formed stamp the resolver itself refuses as stale (or as too far ahead)
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"1900-01-01T00:00:00Z"}',
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"9999-01-01T00:00:00Z"}',
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol"}',
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"%s","clientVersion":true}' % _R3_STAMP,
    # r4 pass A5: 'cache' is emitted only on failure; a success result carrying it (here an object) is refused
    '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"%s","cache":{"path":"other.json"}}' % _R3_STAMP])
def test_codex_resolver_result_with_ambiguous_or_untyped_members_fails_closed(fixture_tree, out):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A1-A3): the lane reads the resolver result strictly --
    # a JSON object whose member names are known and unique (compared ordinally), ok JSON true, tier
    # equal to the lane's tier, fetchedAt RFC 3339 text, clientVersion a string or null.
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    (fixture_tree["root"]/"resolve-codex-tier.py").write_text("import sys\nsys.stdout.write(%r)\n" % out, encoding="utf-8")
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed" and "codex-tier-resolution-failed" in (q["failure"] or ""), q.get("failure")
    assert q["resolvedModel"]=="unknown"


def test_codex_resolver_result_in_the_resolvers_own_shape_is_read_exactly(fixture_tree):
    # r3 control for the strict reader above: the shape resolve-codex-tier.py prints is accepted, and the
    # receipt carries the stamp and the writer version as that text.
    out='{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"%s","clientVersion":"0.168.0"}' % _R3_STAMP
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    (fixture_tree["root"]/"resolve-codex-tier.py").write_text("import sys\nsys.stdout.write(%r)\n" % out, encoding="utf-8")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["resolvedModel"]=="gpt-6.2-sol"
    assert q["codexModelsFetchedAt"]==_R3_STAMP and q["codexModelsClientVersion"]=="0.168.0", q


# LANE-MODEL-CURRENCY-1 round 2 (sol blocker 1): a REAL lane launch (an unmodified
# $CLAUDE_EXE/$CODEX_EXE, i.e. equal to the launcher's own $REAL_CLAUDE_EXE/$REAL_CODEX_EXE
# twin) must refuse any effort other than 'high'. prepare() always replaces $CLAUDE_EXE/
# $CODEX_EXE with a disposable shim (so no test can ever launch a real model), so this test
# additionally points $REAL_CLAUDE_EXE at that SAME shim path -- the only way to make
# $ConfiguredExeForLane -eq $RealExeForLane true without ever touching a real CLI -- to prove
# the refusal fires for what the launcher considers a real launch, while every other test in
# this file (which never touches $REAL_CLAUDE_EXE) proves the refusal is skipped for the
# fixture's own provably-fake path.
def test_real_lane_launch_refuses_non_high_effort(fixture_tree):
    def mutation(text):
        old = "$REAL_CLAUDE_EXE = Join-Path $env:APPDATA 'npm\\claude.cmd'"
        assert old in text, "REAL_CLAUDE_EXE declaration has moved; update this fixture mutation"
        shim_literal = str(fixture_tree["shim"]).replace("'", "''")
        return text.replace(old, "$REAL_CLAUDE_EXE = '" + shim_literal + "'")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sonnet",mutation=mutation)
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert "lane-effort-must-be-high" in (q["failure"] or "")
    # Refused before the dispatch ledger row is ever written, so a refused launch is never
    # counted as an attempt.
    assert q["dispatchLedger"]["state"] is None
    assert q["dispatchLedger"]["reservationId"] is None


def test_codex_lane_gets_no_settings_file_or_flag(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert "--settings" not in argv
    assert not settings_path_for(receipt).exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert "backgroundGate" not in q["authority"]
    assert "backgroundBash" not in q["authority"]


# LANE-NO-BACKGROUND-END-TURN-1 round 7 (sol major 3): a live end-to-end proof that an
# editing lane cannot defeat its OWN gate by rewriting the source Invoke-Lane.ps1 copies
# from -- the launcher must have already reserved and hashed its per-run copy before the
# child (which is what would edit the source) ever starts, and the copy must be the one
# actually registered.
def test_hook_copy_is_reserved_in_run_dir_not_resolved_from_worktree(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    run_dir=fixture_tree["root"]/"run"
    copies=list(run_dir.glob("*.lane-no-background.py"))
    assert len(copies)==1, f"expected exactly one reserved hook copy in {run_dir}, found {copies}"
    assert copies[0].parent==run_dir


LANE_NO_BACKGROUND_SCRIPT = ROOT / "tools" / "coordination" / "lane-no-background.py"


def run_lane_no_background(payload_text):
    return subprocess.run(
        [sys.executable, str(LANE_NO_BACKGROUND_SCRIPT)],
        input=payload_text, text=True, capture_output=True, timeout=10)


def run_lane_no_background_json(payload):
    return run_lane_no_background(json.dumps(payload))


# Round 7 (sol major 1 / fable major, and sol major 2): the deny protocol is now exit 2 with
# one stderr line -- the SAME fail-closed protocol tools/hooks/mlv-never-authorized.py uses --
# instead of round 6's exit-0-plus-stdout-JSON, so a launcher self-test can prove the gate
# with one exit-code check. The deny check itself is now tool-name-agnostic (any tool_name
# with a truthy run_in_background), not limited to Bash.
def test_lane_no_background_script_denies_backgrounded_bash():
    r=run_lane_no_background_json({"tool_name":"Bash","tool_input":{"command":"x","run_in_background":True}})
    assert r.returncode==2,(r.stdout,r.stderr)
    assert r.stdout==""
    assert "headless lane" in r.stderr
    assert "later turn" in r.stderr


def test_lane_no_background_script_denies_backgrounded_powershell():
    r=run_lane_no_background_json({"tool_name":"PowerShell","tool_input":{"command":"x","run_in_background":True}})
    assert r.returncode==2,(r.stdout,r.stderr)
    assert "headless lane" in r.stderr


def test_lane_no_background_script_denies_any_tool_with_the_flag():
    # Round 7 required case: an UNKNOWN tool name carrying the flag must still be denied --
    # the registration matcher narrows which calls reach the script at all, but the script's
    # own check must not assume the matcher is the only thing standing in the way.
    r=run_lane_no_background_json({"tool_name":"SomeFutureTool","tool_input":{"run_in_background":True}})
    assert r.returncode==2,(r.stdout,r.stderr)
    assert "headless lane" in r.stderr


def test_lane_no_background_script_allows_bash_without_the_flag():
    r=run_lane_no_background_json({"tool_name":"Bash","tool_input":{"command":"x"}})
    assert r.returncode==0,(r.stdout,r.stderr)
    assert r.stdout=="" and r.stderr==""


def test_lane_no_background_script_allows_false_flag():
    r=run_lane_no_background_json({"tool_name":"Bash","tool_input":{"command":"x","run_in_background":False}})
    assert r.returncode==0,(r.stdout,r.stderr)
    assert r.stdout=="" and r.stderr==""


def test_lane_no_background_script_allows_other_tools_without_the_flag():
    r=run_lane_no_background_json({"tool_name":"Write","tool_input":{"file_path":"x"}})
    assert r.returncode==0,(r.stdout,r.stderr)
    assert r.stdout=="" and r.stderr==""


# Round 7 (sol major 2): fail CLOSED on malformed/missing/non-JSON stdin, never allow.
def test_lane_no_background_script_denies_empty_stdin():
    r=run_lane_no_background("")
    assert r.returncode==2,(r.stdout,r.stderr)
    assert "hook-error" in r.stderr


def test_lane_no_background_script_denies_non_json_stdin():
    r=run_lane_no_background("not json{{{")
    assert r.returncode==2,(r.stdout,r.stderr)
    assert "hook-error" in r.stderr


def test_lane_no_background_script_denies_non_object_json_stdin():
    r=run_lane_no_background("[1, 2, 3]")
    assert r.returncode==2,(r.stdout,r.stderr)
    assert "hook-error" in r.stderr


def test_lane_no_background_script_denies_non_object_tool_input():
    r=run_lane_no_background_json({"tool_name":"Bash","tool_input":"x"})
    assert r.returncode==2,(r.stdout,r.stderr)
    assert "hook-error" in r.stderr


def _load_lane_no_background_module():
    spec = importlib.util.spec_from_file_location("lane_no_background", LANE_NO_BACKGROUND_SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# LANE-NO-BACKGROUND-END-TURN-1 round 12 (fable minor), narrowed round 13: the deny-reason
# substring "headless lane" is load-bearing in TWO files that must be hand-kept in sync --
# lane-no-background.py's DENY_REASON (the text ONLY the genuine deny branch ever prints, per
# its own docstring above) and Invoke-Lane.ps1's $backgroundGateExpectedDenySubstring (what the
# launcher's self-test requires in the captured output before it will trust the deny as genuine).
# Round 12 also cross-referenced this file's own _bash_candidate_runs_the_hook helper -- deleted
# in round 13 along with the rest of the shell-candidate machinery it classified, so that third
# site no longer exists; a real deny run against the actual hook script (below) replaces it as
# the check that the substring is not merely a matching constant but genuinely present in
# runtime output, not only a copy-pasted literal that happens to equal DENY_REASON. A reword of
# DENY_REASON alone would refuse every Claude lane launch -- fail-closed, never fail-open -- but
# silently, with nothing catching the drift before it reached a real launch.
def test_deny_reason_substring_matches_launcher_selftest():
    module = _load_lane_no_background_module()
    deny_reason = module.DENY_REASON
    assert deny_reason and isinstance(deny_reason, str), "DENY_REASON must be a non-empty string"
    ps1_text = CANDIDATE.read_text(encoding="utf-8")
    m = re.search(r"\$backgroundGateExpectedDenySubstring\s*=\s*'([^']*)'", ps1_text)
    assert m, "Invoke-Lane.ps1's $backgroundGateExpectedDenySubstring literal changed shape; update this test's regex to match"
    launcher_substring = m.group(1)
    assert launcher_substring, "launcher's expected deny substring must not be empty"
    assert launcher_substring in deny_reason, (
        f"Invoke-Lane.ps1 expects {launcher_substring!r} in the hook's deny output, but "
        f"lane-no-background.py's DENY_REASON is {deny_reason!r} -- these two sites must agree "
        f"or every Claude lane launch would refuse its self-test"
    )
    # The launcher's self-test only trusts a captured deny when this substring is in the
    # ACTUAL runtime stderr of the real deny branch, not merely equal to the DENY_REASON
    # constant read out of context -- run the real hook script and check the same thing the
    # launcher's self-test checks.
    r = run_lane_no_background_json({"tool_name":"Bash","tool_input":{"command":"echo x","run_in_background":True}})
    assert r.returncode == 2, (r.stdout, r.stderr)
    assert launcher_substring in r.stderr
    # Round 14 (fable minor 2): lane-no-background.py's own cross-reference comment above
    # DENY_REASON drifted after round 13 deleted the shell-candidate machinery it named -- it
    # kept citing a deleted helper and a renamed test, and docs/lane-containment.md described the
    # comment inaccurately as a result (a comment about drift-prevention had itself drifted, and
    # nothing checked its TEXT). Assert the comment names the one site that genuinely still
    # hand-duplicates the substring, and never the stale names round 13 orphaned.
    py_text = LANE_NO_BACKGROUND_SCRIPT.read_text(encoding="utf-8")
    comment = py_text.split("DENY_REASON = (", 1)[0]
    assert "$backgroundGateExpectedDenySubstring" in comment, (
        "lane-no-background.py's DENY_REASON comment must name the launcher's literal site"
    )
    assert "test_deny_reason_substring_matches_launcher_selftest" in comment, (
        "lane-no-background.py's DENY_REASON comment must name the current enforcement test, "
        "not a stale one"
    )
    for stale in ("_bash_candidate_runs_the_hook", "test_deny_reason_substring_matches_launcher_and_test_helper"):
        assert stale not in comment, (
            f"lane-no-background.py's DENY_REASON comment still names {stale!r}, deleted/renamed "
            "in round 13 -- the drift-prevention comment has drifted again"
        )


# LANE-NO-BACKGROUND-END-TURN-1 round 7 (sol major 2): the launcher must PROVE the gate
# before ever starting the provider -- run the exact registered command against a synthetic
# background-Bash payload and require the fail-closed deny (exit 2). A self-test that does
# not pass refuses the launch and records why, rather than trusting an unproven hook.
def test_launch_refuses_when_background_gate_selftest_fails(fixture_tree):
    def install_broken_hook(text):
        return text  # Invoke-Lane.ps1 itself is untouched; the SOURCE hook script is broken below.
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit",
                             mutation=install_broken_hook)
    # Overwrite the SOURCE the launcher copies from (written by prepare() before the launcher
    # runs) with a script that always allows, simulating a gate that would fail open.
    (fixture_tree["root"]/"lane-no-background.py").write_text(
        "import sys\nsys.exit(0)\n", encoding="ascii")
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"child.json").exists()
    assert not (fixture_tree["root"]/"args.json").exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert not q["complete"]
    assert q["failure"].startswith("background-gate-selftest-failed")


# LANE-NO-BACKGROUND-END-TURN-1 round 13 (hub ruling): the shell-candidate machinery rounds
# 8-12 built here -- $hookCommand string builders, per-shell-kind self-test loops, the
# MLV_GIT_BASH/MLV_LANE_POWERSHELL_EXE overrides, WSL-stub and PATH-precedence fixtures -- is
# DELETED along with the code it tested: exec-form registration (`args` present) has no shell to
# select, classify, or enumerate candidates for, so there is nothing left for those scenarios to
# exercise. What replaces them below: exec form's positive registration shape, a regression guard
# proving the deleted overrides are now inert, and the interpreter failure modes that still
# matter (a resolved-but-broken executable, and a copy that goes missing or gets corrupted
# between being hashed and being self-tested).
def test_launch_proceeds_and_registers_exec_form_exactly_when_python_override_resolves(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"]
    assert q["authority"]["backgroundGateInterpreterPath"]==sys.executable
    assert q["authority"]["backgroundGateInterpreterSource"]=="override:MLV_LANE_PYTHON_EXE"
    assert q["authority"]["backgroundGateForm"]=="exec"
    hook_copies=list((fixture_tree["root"]/"run").glob("*.lane-no-background.py"))
    assert len(hook_copies)==1
    assert q["authority"]["backgroundGateHookArgs"]==[str(hook_copies[0])]
    settings=json.loads(settings_path_for(receipt).read_text(encoding="utf-8-sig"))
    hook_entry=settings["hooks"]["PreToolUse"][0]["hooks"][0]
    assert hook_entry["type"]=="command"
    # Round 13: `command` names the executable directly -- never a quoted, concatenated string
    # the way shell form required -- and `args` is the argument vector, one element per argv slot.
    assert hook_entry["command"]==sys.executable
    assert hook_entry["args"]==[str(hook_copies[0])]
    assert "shell" not in hook_entry
    direct=run_lane_no_background_json({"tool_name":"Bash","tool_input":{"command":"echo x","run_in_background":True}})
    assert direct.returncode==2,(direct.stdout,direct.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert "--settings" in argv
    assert hook_copies[0].read_bytes()==(fixture_tree["root"]/"lane-no-background.py").read_bytes()
    assert q["outputBytes"]>0


# LANE-NO-BACKGROUND-END-TURN-1 round 13: regression guard for a HALF-reverted rollback -- if a
# future edit restored the deleted MLV_GIT_BASH/MLV_LANE_POWERSHELL_EXE overrides without also
# restoring the resolvers that read them (or restored the resolvers but left the exec-form
# registration in place), those env vars would silently do nothing while looking load-bearing.
# Setting both to paths that do not even exist must have NO effect on an exec-form launch: there
# is no shell resolution left for them to feed.
def test_shell_override_env_vars_no_longer_affect_the_launch(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env["MLV_GIT_BASH"]=str(fixture_tree["root"]/"nonexistent-bash.exe")
    env["MLV_LANE_POWERSHELL_EXE"]=str(fixture_tree["root"]/"nonexistent-powershell.exe")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"]
    assert q["authority"]["backgroundGateForm"]=="exec"
    assert q["authority"]["backgroundGateInterpreterPath"]==sys.executable
    assert q["authority"]["backgroundGateInterpreterSource"]=="override:MLV_LANE_PYTHON_EXE"
    assert "backgroundGateShellKind" not in q["authority"]
    assert "backgroundGateShellPath" not in q["authority"]
    assert "backgroundGateShellSource" not in q["authority"]
    assert "backgroundGateShellValidatedCandidates" not in q["authority"]
    settings=json.loads(settings_path_for(receipt).read_text(encoding="utf-8-sig"))
    hook_entry=settings["hooks"]["PreToolUse"][0]["hooks"][0]
    assert hook_entry["command"]==sys.executable
    assert "shell" not in hook_entry


# LANE-NO-BACKGROUND-END-TURN-1 round 13: the exec-form self-test still cannot trust exit 2
# alone (round 11's finding survives unchanged -- see test_deny_reason_substring_matches_
# launcher_selftest above and the comment on $backgroundGateExpectedDenySubstring). This proves
# it against the one interpreter failure mode exec form actually has: a RESOLVED, present,
# runnable executable that is not a working Python for this hook's script -- never a shell to
# misresolve, since there is no shell left. findstr.exe (always present, reads stdin, exits
# deterministically, never hangs waiting for a TTY) stands in: given the self-test's JSON payload
# on stdin and the hook copy's path as its one argument, findstr treats the path as a search
# pattern, finds no match in the JSON, and exits 1 -- a real, distinct, non-2 exit that proves
# nothing about the hook's own deny branch.
def test_launch_refuses_when_python_override_points_at_a_present_but_non_python_executable(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    findstr=Path(os.environ.get("WINDIR", r"C:\Windows"))/"System32"/"findstr.exe"
    assert findstr.is_file(), "findstr.exe not found -- pick a different always-present decoy binary"
    env["MLV_LANE_PYTHON_EXE"]=str(findstr)
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"child.json").exists()
    assert not settings_path_for(receipt).exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert not q["complete"]
    assert q["failure"].startswith("background-gate-selftest-failed")
    # The failure MESSAGE itself names the expected substring ("...containing 'headless lane'
    # from the exact registered executable and argv..."), so only the captured OUTPUT segment
    # is checked for it -- that segment is what proves (or disproves) the deny branch actually ran.
    assert "headless lane" not in q["failure"].rsplit("output:", 1)[-1]
    assert "No such file" not in q["failure"]
    assert q["authority"]["permissionMode"]=="unset"


# LANE-NO-BACKGROUND-END-TURN-1 round 11 (sol minor / fable minor 2), re-shaped for exec form:
# a registration-only regression must still be distinguishable from a genuine deny. Under shell
# form this was a bad path baked into a concatenated command STRING; under exec form there is no
# string to bake a typo into ($hookCopyPath is used as-is, identically, for both the self-test and
# the settings `args` entry -- the round-8 divergence this test family originally guarded against
# is now structurally impossible, not merely fixed). What remains: the copy could still go missing
# between being hashed and being self-tested (a race, a cleanup script, disk pressure). Simulate
# that directly by deleting the copy right after the launcher hashes it -- Python's own "can't
# open file" is exit 2, the SAME exit code the hook's own fail-closed empty-stdin path uses, so
# only the deny-reason substring check (not the exit code alone) catches this.
def test_launch_refuses_when_hook_copy_goes_missing_before_selftest_even_though_python_exits_2_either_way(fixture_tree):
    def delete_hook_copy_before_selftest(text):
        needle = "$backgroundHookLaunchSha256 = (Get-FileHash -LiteralPath $hookCopyPath -Algorithm SHA256).Hash.ToLowerInvariant()"
        assert needle in text, "Invoke-Lane.ps1's hook-copy hash line changed shape; update this fixture's mutation to match"
        broken = needle + "\n        [System.IO.File]::Delete($hookCopyPath)"
        return text.replace(needle, broken)
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=delete_hook_copy_before_selftest)
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"child.json").exists()
    assert not (fixture_tree["root"]/"args.json").exists()
    assert not settings_path_for(receipt).exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert not q["complete"]
    assert q["failure"].startswith("background-gate-selftest-failed")
    assert "No such file or directory" in q["failure"]
    assert "a headless lane has no later turn" not in q["failure"]
    assert q["authority"]["permissionMode"]=="unset"
    # Sanity/documentation half, same reasoning as the round-8/9 predecessor this replaces: this
    # does NOT call the reserved per-run copy (which is deliberately missing here) -- it runs the
    # repo SOURCE script directly, proving the interpreter-and-script PAIR still denies correctly
    # when actually present, so the failure above is attributable only to the missing copy.
    direct=run_lane_no_background_json({"tool_name":"Bash","tool_input":{"command":"echo x","run_in_background":True}})
    assert direct.returncode==2,(direct.stdout,direct.stderr)
    assert "headless lane" in direct.stderr


# LANE-NO-BACKGROUND-END-TURN-1 round 13: the mirror-image regression -- the copy is present and
# correctly named, but its CONTENT is broken (a real-world shape: a lane's own Bash/Write grant
# rewrites the copy between the hash and the self-test, the same tamper window the post-run
# re-hash check exists to catch after the run -- this proves the self-test would ALSO refuse the
# launch outright if the tamper happened before the self-test rather than during the run).
def test_launch_refuses_when_hook_copy_is_syntactically_broken_before_selftest(fixture_tree):
    def corrupt_hook_copy_before_selftest(text):
        needle = "$backgroundHookLaunchSha256 = (Get-FileHash -LiteralPath $hookCopyPath -Algorithm SHA256).Hash.ToLowerInvariant()"
        assert needle in text, "Invoke-Lane.ps1's hook-copy hash line changed shape; update this fixture's mutation to match"
        broken = needle + "\n        [System.IO.File]::WriteAllText($hookCopyPath, 'this is not python(')"
        return text.replace(needle, broken)
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=corrupt_hook_copy_before_selftest)
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"child.json").exists()
    assert not (fixture_tree["root"]/"args.json").exists()
    assert not settings_path_for(receipt).exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert not q["complete"]
    assert q["failure"].startswith("background-gate-selftest-failed")
    # Same reasoning as the findstr-decoy test above: the failure message names the expected
    # substring in its own explanation text, so only the captured output segment is checked.
    assert "headless lane" not in q["failure"].rsplit("output:", 1)[-1]
    assert q["authority"]["permissionMode"]=="unset"


# LANE-NO-BACKGROUND-END-TURN-1 round 13: a resolved interpreter can still be unspawnable outright
# (a truncated or non-Win32 binary) rather than merely wrong-but-runnable -- this exercises the
# self-test's OWN try/catch around the invocation, not the exit-code/substring checks above.
def test_launch_refuses_when_python_override_is_not_a_valid_win32_executable_and_the_selftest_invocation_itself_throws(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    fake_python=fixture_tree["root"]/"corrupt-python.exe"
    fake_python.write_bytes(b"not a real executable")
    env["MLV_LANE_PYTHON_EXE"]=str(fake_python)
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"child.json").exists()
    assert not settings_path_for(receipt).exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert not q["complete"]
    assert q["failure"].startswith("background-gate-selftest-failed")
    assert "interpreter invocation threw" in q["failure"]
    assert "background-gate-copy-failed" not in q["failure"]
    assert q["authority"]["permissionMode"]=="unset"


def test_launch_refuses_when_python_override_is_unresolvable(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env["MLV_LANE_PYTHON_EXE"]=str(fixture_tree["root"]/"nonexistent-python.exe")
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"child.json").exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert not q["complete"]
    assert q["failure"].startswith("background-gate-interpreter-not-found")
    assert "override:MLV_LANE_PYTHON_EXE" in q["failure"]


# LANE-NO-BACKGROUND-END-TURN-1 round 8 (sol minor): regression coverage for the post-run
# tamper check (Invoke-Lane.ps1, ~line 1299) that round 7 shipped but never had a dedicated
# test for. A fake provider (the fixture's child.ps1) stands in for a lane that reaches out via
# its own Bash/Write grant mid-run and rewrites, or deletes, the per-run hook copy after the
# launch self-test already proved it denies.
def test_post_run_tamper_check_catches_hook_copy_rewritten_during_the_run(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env["MLV_FIXTURE_TAMPER_HOOK_COPY"]="modify"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["backgroundGate"]=="background-gate-tampered"
    assert q["authority"]["backgroundGate"]!="denied-by-settings-hook"
    assert q["authority"]["backgroundGateTamperDetail"].startswith("background-gate-tampered: sha256 was")


def test_post_run_tamper_check_catches_hook_copy_deleted_during_the_run(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env["MLV_FIXTURE_TAMPER_HOOK_COPY"]="delete"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["backgroundGate"]=="background-gate-tampered"
    assert q["authority"]["backgroundGate"]!="denied-by-settings-hook"
    assert q["authority"]["backgroundGateTamperDetail"]=="background-gate-tampered: hook copy missing after run"


# LANE-NO-BACKGROUND-END-TURN-1 round 14 (sol major, r13 / fable minor 1): the interpreter
# named as exec form's `command` got NO post-run check at all before this round -- only the hook
# COPY did. A disposable byte-copy of this test process's own interpreter stands in for the
# resolved python.exe: it cannot be the REAL sys.executable (this fixture deletes/corrupts it,
# and that must never touch the interpreter actually running pytest), but a bare copy fails to
# start on its own (CPython locates its stdlib relative to its own file path, not any install
# registry) -- PYTHONHOME, pointed at the ORIGINAL interpreter's directory, is set alongside the
# override so the copy runs identically to sys.executable without duplicating the whole install.
def _disposable_interpreter_copy(root):
    copy_path = root / "lane-python-interpreter.exe"
    copy_path.write_bytes(Path(sys.executable).read_bytes())
    return copy_path


def test_post_run_tamper_check_catches_interpreter_replaced_during_the_run(fixture_tree):
    interpreter = _disposable_interpreter_copy(fixture_tree["root"])
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env["MLV_LANE_PYTHON_EXE"]=str(interpreter)
    env["PYTHONHOME"]=str(Path(sys.executable).parent)
    env["MLV_FIXTURE_TAMPER_INTERPRETER"]="modify"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"]
    # The exact hazard sol/fable r13 described: the self-test proved the ORIGINAL bytes deny, so
    # a naive receipt would still read as a clean denial after those bytes were replaced.
    assert q["authority"]["backgroundGate"]=="background-gate-tampered"
    assert q["authority"]["backgroundGate"]!="denied-by-settings-hook"
    assert "interpreter sha256 was" in q["authority"]["backgroundGateTamperDetail"]
    assert re.fullmatch(r"[0-9a-f]{64}", q["authority"]["backgroundGateInterpreterSha256"])
    assert q["authority"]["backgroundGateInterpreterSha256"] == hashlib.sha256(Path(sys.executable).read_bytes()).hexdigest()


def test_post_run_tamper_check_catches_interpreter_deleted_during_the_run(fixture_tree):
    interpreter = _disposable_interpreter_copy(fixture_tree["root"])
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env["MLV_LANE_PYTHON_EXE"]=str(interpreter)
    env["PYTHONHOME"]=str(Path(sys.executable).parent)
    env["MLV_FIXTURE_TAMPER_INTERPRETER"]="delete"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"]
    assert q["authority"]["backgroundGate"]=="background-gate-tampered"
    assert q["authority"]["backgroundGate"]!="denied-by-settings-hook"
    assert q["authority"]["backgroundGateTamperDetail"]=="background-gate-tampered: interpreter missing after run"


# Both tampers firing in the SAME run must not let one mask the other -- the append-not-overwrite
# behaviour the hook-copy check and workEvidence.reason already use (see Invoke-Lane.ps1).
def test_post_run_tamper_check_reports_both_hook_copy_and_interpreter_tamper_together(fixture_tree):
    interpreter = _disposable_interpreter_copy(fixture_tree["root"])
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env["MLV_LANE_PYTHON_EXE"]=str(interpreter)
    env["PYTHONHOME"]=str(Path(sys.executable).parent)
    env["MLV_FIXTURE_TAMPER_INTERPRETER"]="delete"
    env["MLV_FIXTURE_TAMPER_HOOK_COPY"]="delete"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["backgroundGate"]=="background-gate-tampered"
    detail=q["authority"]["backgroundGateTamperDetail"]
    assert "hook copy missing after run" in detail
    assert "interpreter missing after run" in detail


def test_timeout_kills_owned_child_and_grandchild(fixture_tree):
    cmd,env,receipt=prepare_timeout_after_ready(fixture_tree)
    r=run_lane(cmd,env)
    assert r.returncode==124,(r.stdout,r.stderr)
    # A timed-out run ENDED but did not complete its work (2026-09-14: complete means work evidence).
    q=json.loads(receipt.read_text(encoding="utf-8")); assert q["state"]=="ended-incomplete" and q["timedOut"]
    assert q["processEnded"] is True and q["complete"] is False
    wait_absent(wait_json(fixture_tree["root"]/"child.json",encoding="utf-8-sig"))
    wait_absent(wait_json(fixture_tree["root"]/"grand.json",encoding="utf-8-sig"))


def test_owner_loss_closes_job(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"ownerloss")
    outer=subprocess.Popen(cmd,env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    q=wait_json(receipt,lambda x:x.get("state")=="running" and x.get("containment",{}).get("promptDelivered"))
    assert q["containment"]["childCreatedUtc"]==identity(q["containment"]["childPid"])
    child=wait_json(fixture_tree["root"]/"child.json"); grand=wait_json(fixture_tree["root"]/"grand.json")
    outer_identity={"pid":outer.pid,"createdUtc":identity(outer.pid)}
    stop_exact(outer_identity); outer.wait(timeout=8)
    wait_absent(child); wait_absent(grand)
    q=json.loads(receipt.read_text(encoding="utf-8")); assert q["state"]=="running" and not q["complete"]


# CI-FLAKE-LANE-CONTAINMENT-OWNER-LOSS-MOVE-1: a reader that holds the receipt open without
# FILE_SHARE_DELETE (Python's open(), an AV scan, the indexer) makes [IO.File]::Move(tmp, dest, overwrite)
# throw "Access to the path is denied" for as long as the handle lives. Unretried, that one throw became
# exitCode -999 / state=failed on a healthy lane (PR #232, #272, #289). The hold is injected deterministically
# just after the temp name is chosen, so it is live at the first Move attempt of EVERY receipt write, and a
# timer thread releases it after 700 ms -- well inside the 2 s retry budget.
_HOLD_RECEIPT_DESTINATION = (
    "if ($Path -like '*.receipt.json' -and (Test-Path -LiteralPath $Path)) {\n"
    "    if (-not ('MlvFixtureHold' -as [type])) { Add-Type -TypeDefinition 'using System; using System.IO; using System.Threading; "
    "public class MlvFixtureHold { static readonly System.Collections.ArrayList Keep = new System.Collections.ArrayList(); "
    "FileStream fs; Timer t; public MlvFixtureHold(string p, int ms) { fs = new FileStream(p, FileMode.Open, FileAccess.Read, FileShare.ReadWrite); "
    "t = new Timer(delegate { fs.Dispose(); }, null, ms, Timeout.Infinite); lock (Keep) { Keep.Add(this); } } }' }\n"
    "    [void][MlvFixtureHold]::new($Path, 700)\n"
    "    [IO.File]::AppendAllText($env:MLV_FIXTURE_HOLD_LOG, \"held`n\")\n"
    "}\n"
)


def test_receipt_write_retries_through_a_transient_destination_lock(fixture_tree):
    def hold_destination(text):
        anchor="    $tmp = \"$Path.$([guid]::NewGuid().ToString('N')).tmp\"\n"
        assert text.count(anchor)==1
        return text.replace(anchor,anchor+_HOLD_RECEIPT_DESTINATION)
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=hold_destination)
    hold_log=fixture_tree["root"]/"hold.log"; env["MLV_FIXTURE_HOLD_LOG"]=str(hold_log)
    r=subprocess.run(cmd,env=env,text=True,capture_output=True,timeout=40)
    assert r.returncode==0,(r.stdout,r.stderr)
    # The injection really engaged on the running (x2) and final receipt writes, so a pass is not vacuous.
    assert hold_log.read_text(encoding="utf-8").count("held")>=3
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["exitCode"]==0 and q["complete"] is True


def test_wait_json_waits_out_a_file_that_is_still_empty(tmp_path):
    # The reader half: a not-yet-written (zero-length) document is "not yet", never a JSONDecodeError.
    target=tmp_path/"state.json"; target.write_bytes(b"")
    with pytest.raises(json.JSONDecodeError): json.loads(target.read_text(encoding="utf-8"))
    threading.Timer(.4,lambda: target.write_text('{"pid": 7}',encoding="utf-8")).start()
    assert wait_json(target,seconds=5)=={"pid":7}


def test_assignment_failure_starts_no_provider(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",True)
    r=run_lane(cmd,env)
    assert r.returncode==127,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8")); assert q["state"]=="failed" and not q["complete"]
    assert not q["containment"]["jobAssigned"] and q["containment"]["assignmentErrorCode"]==5
    assert not (fixture_tree["root"]/"child.json").exists()
    assert not (fixture_tree["root"]/"prompt.txt").exists()
    wait_absent({"pid":q["containment"]["ownerPid"],"createdUtc":q["containment"]["ownerCreatedUtc"]})


def test_editing_argv_preserves_allowlist_and_denies_nested_tools(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[argv.index("--permission-mode")+1]=="acceptEdits"
    assert argv[argv.index("--allowedTools")+1]=="Read,Write,Edit"
    assert argv[argv.index("--disallowedTools")+1]==DISALLOWED_TOOLS_TOKEN
    assert "--append-system-prompt" not in argv
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["disallowedTools"]==DISALLOWED_TOOLS_TOKEN.split(",")
    assert "backgroundTasks" not in q["authority"]
    assert (fixture_tree["root"]/"bgtasks.txt").read_text(encoding="utf-8-sig").strip()==""


# LANE-NO-BACKGROUND-END-TURN-1 round 2 (sol minor 4 / fable minor 1): the pre-reservation
# rejection must cover every entry in DISALLOWED_TOOLS_TOKEN, not only Agent/Task -- round 1
# checked the deny-list argv/receipt but never exercised the guard against the five newer
# tools, so a drift between the guard and the deny list (exactly what sol found) went untested.
@pytest.mark.parametrize("bad",["Agent"," task ","Read, AGENT ,Write","Read,Task",
    "Monitor","Read,ScheduleWakeup","CronCreate,Write","Read,CronDelete,Write"," remotetrigger ",
    "Workflow","Read, WORKFLOW ,Write","TaskCreate","Read,taskcreate,Write"])
def test_editing_explicit_nested_tool_is_rejected_before_reservation(fixture_tree,bad):
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools=bad)
    r=run_lane(cmd,env)
    assert r.returncode!=0 and "nested-agent-tool-forbidden" in r.stderr
    assert not receipt.exists() and not (fixture_tree["root"]/"child.json").exists()


@pytest.mark.parametrize("tool",DISALLOWED_TOOLS_TOKEN.split(","))
def test_every_disallowed_tool_is_individually_rejected_from_an_editing_allowlist(fixture_tree,tool):
    # Same guard, exercised one denied tool at a time (as opposed to the mixed-case/whitespace
    # variants above) so a future partial fix -- e.g. one that catches Agent/Task/Monitor but
    # misses a later addition to the deny list -- fails exactly the case it broke.
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools=f"Read,{tool}")
    r=run_lane(cmd,env)
    assert r.returncode!=0 and "nested-agent-tool-forbidden" in r.stderr
    assert not receipt.exists() and not (fixture_tree["root"]/"child.json").exists()


def _read_denied_tools_display_from_source():
    text = CANDIDATE.read_text(encoding="utf-8")
    m = re.search(r"\$DENIED_TOOLS_DISPLAY\s*=\s*@\(([^)]*)\)", text)
    assert m, "could not find $DENIED_TOOLS_DISPLAY in Invoke-Lane.ps1"
    return [tok.strip().strip("'") for tok in m.group(1).split(",")]


def test_doc_disallowed_tools_token_and_count_word_match_the_constant():
    # Producer brief round 4 (sol + fable minor): docs/lane-containment.md quotes the
    # --disallowedTools token verbatim and names its length in English prose ("the N denied
    # tools"). Round 3 grew the constant from seven entries to nine (Workflow, TaskCreate) and
    # the doc was never updated to match -- it still said seven. Derive BOTH the token and the
    # count word from Invoke-Lane.ps1's own $DENIED_TOOLS_DISPLAY constant directly (not from
    # this file's own DISALLOWED_TOOLS_TOKEN hand-copy, which is itself just as capable of
    # drifting), so a future addition/removal to the deny list fails this test loudly instead of
    # leaving stale doc prose behind.
    tools = _read_denied_tools_display_from_source()
    token = ",".join(tools)
    assert token == DISALLOWED_TOOLS_TOKEN, (
        "this test file's own DISALLOWED_TOOLS_TOKEN hand-copy has drifted from "
        f"Invoke-Lane.ps1's $DENIED_TOOLS_DISPLAY: source={token!r} test-copy={DISALLOWED_TOOLS_TOKEN!r}"
    )
    doc_text = DOC.read_text(encoding="utf-8")
    assert f"`--disallowedTools {token}`" in doc_text, (
        "docs/lane-containment.md's quoted --disallowedTools token does not match "
        f"the Invoke-Lane.ps1 constant {token!r}"
    )
    count_word = _NUMBER_WORDS[len(tools)]
    assert f"the {count_word} denied tools" in doc_text, (
        f"docs/lane-containment.md does not say 'the {count_word} denied tools' "
        f"(the constant currently has {len(tools)} entries)"
    )


def test_codex_editing_lane_with_denied_tool_in_allowlist_is_not_rejected_by_the_claude_only_preflight(fixture_tree):
    # Producer brief round 4, required case (sol major 1): the denied-tool preflight at
    # Invoke-Lane.ps1 (~line 303-309) is now explicitly gated on `$LANES[$Lane].engine -eq
    # 'claude'`, not merely on -AllowEdits. In production a codex+-AllowEdits combination is
    # already refused earlier by the codex-lane-never-edits check (~line 290-292) before this
    # preflight is ever reached, so without neutralising that EARLIER, UNRELATED throw there is
    # no way to exercise this specific gate for a codex invocation at all -- and the whole point
    # of this test is to prove the gate is an explicit engine check, not an accident of check
    # ORDER that a future refactor could silently undo. Neutralise ONLY the codex-never-edits
    # throw (every other check, including the preflight under test, is untouched) and prove a
    # codex allowlist naming a denied tool is NOT rejected here.
    def bypass_codex_never_edits(text):
        old = ("if ($AllowEdits -and $LANES[$Lane].engine -eq 'codex') {\n"
               "    throw \"codex-lane-never-edits: -Lane $Lane with -AllowEdits "
               "(no Claude hook is visible to codex exec)\"\n"
               "}")
        assert text.count(old) == 1
        return text.replace(old, "# fixture: codex-never-edits neutralised for this test only")
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Agent,Write",
                             lane="sol",mutation=bypass_codex_never_edits)
    r=run_lane(cmd,env)
    assert "nested-agent-tool-forbidden" not in r.stderr, (r.stdout, r.stderr)
    assert r.returncode==0,(r.stdout,r.stderr)


def test_codex_launch_stays_direct_without_claude_flags(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[0]=="exec" and "--disallowedTools" not in argv and "--allowedTools" not in argv
    assert "--append-system-prompt" not in argv
    assert argv[argv.index("-s")+1]=="read-only"
    assert 'model_reasoning_effort=low' in argv or 'model_reasoning_effort="low"' in argv
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["containment"] is None and q["effort"]=="low" and q["complete"]
    # The background-tasks deny is a claude-only concept (Monitor/ScheduleWakeup/Cron*/
    # RemoteTrigger are claude CLI tools) -- codex must not receive the env var.
    assert (fixture_tree["root"]/"bgtasks.txt").read_text(encoding="utf-8-sig").strip()==""


# CODEX-READONLY-SANDBOX-UNELEVATED-1 (HUB RULING 2026-10-09T00:20:00Z): on Windows the
# elevated sandbox setup fails ("setup refresh had errors", os error 32 on an in-use
# node_repl.exe), so a read-only codex lane could run no shell command at all. The launcher
# passes -c windows.sandbox="unelevated" per call for read-only lanes only. The fake shim's
# cmd.exe -> pwsh -File hop may strip the inner quotes, so both spellings are accepted (the
# same tolerance the effort assertion above already uses).
_UNELEVATED_ARG_FORMS = ('windows.sandbox="unelevated"', 'windows.sandbox=unelevated')


def _windows_sandbox_overrides(argv):
    return [argv[i+1] for i,a in enumerate(argv[:-1]) if a=="-c" and argv[i+1].startswith("windows.sandbox")]


def test_codex_read_only_lane_runs_unelevated_windows_sandbox(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[argv.index("-s")+1]=="read-only"
    overrides=_windows_sandbox_overrides(argv)
    assert len(overrides)==1 and overrides[0] in _UNELEVATED_ARG_FORMS, argv
    # '-' (prompt on stdin) must stay the LAST argument; see the comment beside $argv.
    assert argv[-1]=="-", argv
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["sandbox"]=="read-only"
    assert q["authority"]["windowsSandbox"]=="unelevated"


def test_codex_workspace_write_lane_keeps_default_windows_sandbox(fixture_tree):
    # A codex+-AllowEdits launch is refused in production before argv is built, so (exactly as
    # test_codex_editing_lane_with_denied_tool_in_allowlist_... above) only that throw is
    # neutralised, to prove the unelevated override is keyed on read-only, not on engine alone.
    def bypass_codex_never_edits(text):
        old = ("if ($AllowEdits -and $LANES[$Lane].engine -eq 'codex') {\n"
               "    throw \"codex-lane-never-edits: -Lane $Lane with -AllowEdits "
               "(no Claude hook is visible to codex exec)\"\n"
               "}")
        assert text.count(old) == 1
        return text.replace(old, "# fixture: codex-never-edits neutralised for this test only")
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write",
                             lane="sol",mutation=bypass_codex_never_edits)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[argv.index("-s")+1]=="workspace-write"
    assert _windows_sandbox_overrides(argv)==[], argv
    assert argv[-1]=="-", argv
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["sandbox"]=="workspace-write"
    assert q["authority"]["windowsSandbox"]=="default"


# CODEX-UNELEVATED-OVERRIDE-ACK-1 (#329 r1 keys, sol + fable): a codex build that does not know the
# windows.sandbox key accepts the -c override with exit 0, warns, and keeps its default sandbox, so a
# receipt that kept the REQUESTED mode claimed a containment that never ran. The warning text is
# codex's own, copied from review-pr329-sol-r1-20261009T0053Z\sol-001.err.txt (0.162.0); no codex
# probe short of a model turn prints it (features list, mcp list and an empty-prompt exec all exit
# before the config warning).
_CODEX_PREAMBLE = ("OpenAI Codex v0.162.0\n--------\nworkdir: C:\\fixture\nmodel: gpt-6-sol\nprovider: openai\n"
                   "approval: never\nsandbox: read-only\n--------\nuser\n{prompt}\n")
_CODEX_IGNORING_HEADER = ("warning: Codex is ignoring 1 unrecognized configuration setting. "
                          "Check for typos or deprecated settings.\n")


def _ignored_key_line(key, source="session flags"):
    return f"  {source}: `{key}` is ignored.\n"


def _codex_lane_with_stderr(fixture_tree, stderr, prompt="fixture prompt"):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    cmd[cmd.index("-Prompt")+1]=prompt
    p=fixture_tree["root"]/"fixture-stderr.txt"; p.write_bytes(stderr.encode("utf-8"))
    env["MLV_FIXTURE_STDERR"]=str(p)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    return json.loads(receipt.read_text(encoding="utf-8"))


@pytest.mark.parametrize("key", ["windows.sandbox", "windows"])
def test_codex_receipt_never_claims_a_windows_sandbox_mode_codex_ignored(fixture_tree, key):
    # RED on fork/master 29f52739: the receipt said 'unelevated' while codex reported ignoring the key.
    stderr=(_CODEX_PREAMBLE.format(prompt="fixture prompt")+_CODEX_IGNORING_HEADER+_ignored_key_line(key)
            +"codex\nfixture narration\n")
    q=_codex_lane_with_stderr(fixture_tree,stderr)
    assert q["authority"]["windowsSandbox"]=="requested-unelevated-ignored-by-codex", q["authority"]
    assert q["authority"]["windowsSandbox"]!="unelevated"
    assert f"`{key}` is ignored" in q["authority"]["windowsSandboxIgnoredDetail"], q["authority"]


def test_codex_receipt_keeps_the_requested_windows_sandbox_when_codex_ignored_another_key(fixture_tree):
    # The normal run on this host: codex warns about an unrelated user-config key (`cli_auth`, the
    # exact #329 line). Neither the prompt echo nor a nested codex run quoted in the transcript
    # (after the bare `codex` line) may flip the receipt, since codex itself never said so.
    quoted=_CODEX_IGNORING_HEADER+_ignored_key_line("windows.sandbox")
    prompt="review this stderr:\n"+quoted+"end"
    stderr=(_CODEX_PREAMBLE.format(prompt=prompt)+_CODEX_IGNORING_HEADER
            +_ignored_key_line("cli_auth","user (C:\\Users\\fixture\\.codex\\config.toml)")
            +"codex\nI ran a nested codex:\n"+quoted)
    q=_codex_lane_with_stderr(fixture_tree,stderr,prompt=prompt)
    assert q["authority"]["windowsSandbox"]=="unelevated", q["authority"]
    assert "windowsSandboxIgnoredDetail" not in q["authority"], q["authority"]


def test_codex_receipt_keeps_the_requested_windows_sandbox_when_codex_warns_nothing(fixture_tree):
    q=_codex_lane_with_stderr(fixture_tree,_CODEX_PREAMBLE.format(prompt="fixture prompt")+"codex\nfixture narration\n")
    assert q["authority"]["windowsSandbox"]=="unelevated", q["authority"]
    assert "windowsSandboxIgnoredDetail" not in q["authority"], q["authority"]


# r2 (sol r1 blocker on 53b786f5): r1 removed the prompt with a GLOBAL substring replace, so prompt
# text that also occurs inside codex's genuine warning erased the evidence and the receipt kept
# 'unelevated'. The echo is now skipped by position (the span right after the `user` marker).
_IGNORED_BLOCK=_CODEX_IGNORING_HEADER+_ignored_key_line("windows.sandbox")


@pytest.mark.parametrize("prompt,key", [
    ("windows.sandbox", "windows.sandbox"),
    ("windows", "windows.sandbox"),
    ("windows", "windows"),
    (_IGNORED_BLOCK, "windows.sandbox"),
], ids=["prompt-is-key", "prompt-is-table", "prompt-is-table-key-is-table", "prompt-is-warning-block"])
def test_codex_receipt_keeps_genuine_ignored_evidence_when_the_prompt_overlaps_it(fixture_tree, prompt, key):
    stderr=(_CODEX_PREAMBLE.format(prompt=prompt)+_CODEX_IGNORING_HEADER+_ignored_key_line(key)
            +"codex\nfixture narration\n")
    q=_codex_lane_with_stderr(fixture_tree,stderr,prompt=prompt)
    assert q["authority"]["windowsSandbox"]=="requested-unelevated-ignored-by-codex", q["authority"]
    assert f"`{key}` is ignored" in q["authority"]["windowsSandboxIgnoredDetail"], q["authority"]


# Without a `user` marker the echo has no known position: a line-aligned copy of the whole prompt is
# cut once, and only when there are at least two, so a lone copy (possibly codex's own) is still read.
@pytest.mark.parametrize("stderr", [
    _IGNORED_BLOCK+_IGNORED_BLOCK+"codex\nfixture narration\n",
    _IGNORED_BLOCK+"codex\nfixture narration\n",
], ids=["echo-then-genuine", "genuine-only"])
def test_codex_receipt_keeps_genuine_ignored_evidence_without_a_user_marker(fixture_tree, stderr):
    q=_codex_lane_with_stderr(fixture_tree,stderr,prompt=_IGNORED_BLOCK)
    assert q["authority"]["windowsSandbox"]=="requested-unelevated-ignored-by-codex", q["authority"]
    assert "`windows.sandbox` is ignored" in q["authority"]["windowsSandboxIgnoredDetail"], q["authority"]


def test_codex_receipt_keeps_the_requested_windows_sandbox_when_a_warning_names_it_without_ignoring_it(fixture_tree):
    # fable r1 (test strength): an indented line inside a warning block that names `windows.sandbox`
    # but does not say ignored/unrecognized/unknown is not evidence; dropping that clause from the
    # indented-line branch of Get-CodexIgnoredWindowsSandboxLine turns this row RED.
    stderr=(_CODEX_PREAMBLE.format(prompt="fixture prompt")
            +"warning: Codex loaded 2 configuration settings from session flags.\n"
            +"  session flags: `windows.sandbox` = \"unelevated\" applied.\n"
            +"  session flags: `sandbox_mode` = \"read-only\" applied.\n"
            +"codex\nfixture narration\n")
    q=_codex_lane_with_stderr(fixture_tree,stderr)
    assert q["authority"]["windowsSandbox"]=="unelevated", q["authority"]
    assert "windowsSandboxIgnoredDetail" not in q["authority"], q["authority"]


# CODEX-KEY-MCP-ESCAPE-1 (HUB RULING wf_d36c1040-11d): MCP tools (node_repl, ...) run OUTSIDE
# the codex sandbox, so a read-only codex lane gets none. Measured on codex-cli 0.160.1:
# -c features.plugins=false drops plugin-provided servers, -c features.apps=false drops the
# codex_apps connector, and every server left in `codex mcp list --json` (read at call time,
# never a hard-coded list) gets -c mcp_servers.<name>.enabled=false.
def _mcp_overrides(argv):
    return [argv[i+1] for i,a in enumerate(argv[:-1])
            if a=="-c" and (argv[i+1].startswith("mcp_servers") or argv[i+1].startswith("features."))]


def _bypass_codex_never_edits(text):
    old = ("if ($AllowEdits -and $LANES[$Lane].engine -eq 'codex') {\n"
           "    throw \"codex-lane-never-edits: -Lane $Lane with -AllowEdits "
           "(no Claude hook is visible to codex exec)\"\n"
           "}")
    assert text.count(old) == 1
    return text.replace(old, "# fixture: codex-never-edits neutralised for this test only")


def test_codex_read_only_lane_disables_every_mcp_server(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    listed=json.loads((fixture_tree["root"]/"mcp-args.json").read_text(encoding="utf-8-sig"))
    assert listed[:3]==["mcp","list","--json"] and "features.plugins=false" in listed, listed
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[0]=="exec" and argv[argv.index("-s")+1]=="read-only"
    assert _mcp_overrides(argv)==["features.plugins=false","features.apps=false",
                                  "mcp_servers.agent_bridge.enabled=false",
                                  "mcp_servers.node_repl.enabled=false"], argv
    assert argv[-1]=="-", argv
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["mcpServers"]=="disabled"
    assert q["authority"]["mcpDisabledServers"]==["agent_bridge","node_repl"]
    assert q["authority"]["mcpDisabledFeatures"]==["plugins","apps"]


def test_codex_read_only_lane_with_no_listed_mcp_server_still_disables_plugins_and_apps(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    listing=fixture_tree["root"]/"mcp-list.json"; listing.write_text("[]",encoding="utf-8")
    env["MLV_FIXTURE_MCP_LIST_OUTPUT"]=str(listing)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert _mcp_overrides(argv)==["features.plugins=false","features.apps=false"], argv
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["mcpServers"]=="disabled" and q["authority"]["mcpDisabledServers"]==[]


def test_codex_workspace_write_lane_keeps_mcp_servers_unchanged(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write",
                             lane="sol",mutation=_bypass_codex_never_edits)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"mcp-args.json").exists(), "workspace-write must not probe mcp list"
    argv=json.loads((fixture_tree["root"]/"args.json").read_text(encoding="utf-8-sig"))
    assert argv[argv.index("-s")+1]=="workspace-write"
    assert _mcp_overrides(argv)==[], argv
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["authority"]["mcpServers"]=="default"


@pytest.mark.parametrize("output,exit_code", [
    ('[{"name":"node_repl","enabled":true}]', "1"),     # list command failed
    ("Error: failed to load configuration", "0"),       # not JSON
    ('{"name":"node_repl"}', "0"),                      # not a JSON array
    ('[{"enabled":true}]', "0"),                        # entry without a name
    ('[{"name":"a.b","enabled":true}]', "0"),           # name unsafe in a dotted -c key
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r4 (`$` anchor class, sibling of the pin version pattern): `$` also
    # matched before a final LF, so 'node_repl<LF>' passed and its -c key could not disable that server.
    ('[{"name":"node_repl\\n","enabled":true}]', "0"),
    # r4 pass A6: -notmatch is case-insensitive, so [A-Za-z] also matched U+212A KELVIN SIGN and U+0130
    ('[{"name":"\\u212a","enabled":true}]', "0"),
    ('[{"name":"\\u0130","enabled":true}]', "0"),
    # r11 (r10 verdict, sol): [string] cast these into names that passed the pattern ('7', 'True', 'node_repl'); a name must BE a JSON string
    ('[{"name":7,"enabled":true}]', "0"),
    ('[{"name":true,"enabled":true}]', "0"),
    ('[{"name":["node_repl"],"enabled":true}]', "0"),
    ('[{"name":null,"enabled":true}]', "0"),
], ids=["exit-nonzero","unparseable","not-an-array","nameless-entry","unsafe-name","name-trailing-lf","name-kelvin","name-dotted-i",
        "name-number","name-boolean","name-array","name-null"])
def test_codex_read_only_lane_refuses_launch_when_mcp_list_is_unreadable(fixture_tree, output, exit_code):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    listing=fixture_tree["root"]/"mcp-list.json"; listing.write_text(output,encoding="utf-8")
    env["MLV_FIXTURE_MCP_LIST_OUTPUT"]=str(listing); env["MLV_FIXTURE_MCP_LIST_EXIT"]=exit_code
    r=run_lane(cmd,env)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert "codex-mcp-list-unreadable" in (q["failure"] or ""), q["failure"]
    assert not (fixture_tree["root"]/"args.json").exists(), "the codex exec lane must never start"


# MCP-LIST-STREAM-BOUND-1: the list probe's stream reads share ONE deadline with its exit wait, and each
# stream is capped. (a) the wrapper exits 0 while a descendant keeps the inherited stdout open for far
# longer than the probe budget -> a named stream refusal inside budget plus margin, not an unbounded wait.
def test_codex_read_only_lane_refuses_when_a_descendant_holds_the_mcp_list_pipe(fixture_tree):
    # r11 (r10 verdict, sol): an expiry is classified by WHICH budget ran out. This is the probe's OWN cap running out on a lane that still
    # has time (the cap is mutated to 8 s on a 60 s lane), so it is the probe's typed refusal; the lane-budget twin is the next test.
    cap="$mcpListDeadlineMs = [math]::Min($sw.Elapsed.TotalMilliseconds + 60000.0, $TimeoutSec * 1000.0)"
    def mutation(text):
        assert text.count(cap)==1, "the probe cap moved; update this fixture mutation"
        return text.replace(cap, cap.replace("60000.0","8000.0"))
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol",mutation=mutation)
    budget_sec=8; hold_sec=40
    cmd[cmd.index("-TimeoutSec")+1]="60"
    hold_pid=fixture_tree["root"]/"hold.pid"
    env["MLV_FIXTURE_MCP_LIST_HOLD_PIPE_SECONDS"]=str(hold_sec); env["MLV_FIXTURE_MCP_HOLD_PID"]=str(hold_pid)
    # Files, not pipes: the lingering descendant may inherit the launcher's own handles, and only the
    # launcher's exit time is under test (as in the Promote-CodexPin orphan test).
    out=fixture_tree["root"]/"launcher.out.txt"
    started=time.monotonic()
    try:
        with open(out,"wb") as f:
            r=subprocess.run(cmd,env=env,stdout=f,stderr=subprocess.STDOUT,timeout=hold_sec+30)
    finally:
        _kill_fixture_pid(hold_pid)
    elapsed=time.monotonic()-started
    assert r.returncode!=0,out.read_text(encoding="utf-8",errors="replace")
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert "codex-mcp-list-unreadable: 'codex mcp list --json' did not complete within its" in (q["failure"] or ""), q["failure"]
    assert "probe budget (the lane budget is not spent)" in q["failure"], q["failure"]
    assert elapsed<budget_sec+10, f"refusal took {elapsed:.1f}s against a {budget_sec}s probe budget (descendant held the pipe {hold_sec}s)"
    assert not (fixture_tree["root"]/"args.json").exists(), "the codex exec lane must never start"


def test_r11_a4_a_descendant_holding_the_mcp_list_pipe_past_the_lane_budget_is_the_lane_timeout(fixture_tree):
    # r10 verdict (sol) INV-1 twin: -TimeoutSec 10 is the budget that binds (the probe cap is 60 s), and the wrapper exited while a
    # descendant held the pipe. The lane ran out of time: timedOut, exit 124, never 'codex-mcp-list-unreadable'. r10 classified this from the
    # pipe state ('output streams did not close') and booked an unreadable listing on a lane whose own deadline had expired.
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    budget_sec=10; hold_sec=40
    cmd[cmd.index("-TimeoutSec")+1]=str(budget_sec)
    hold_pid=fixture_tree["root"]/"hold.pid"
    env["MLV_FIXTURE_MCP_LIST_HOLD_PIPE_SECONDS"]=str(hold_sec); env["MLV_FIXTURE_MCP_HOLD_PID"]=str(hold_pid)
    out=fixture_tree["root"]/"launcher.out.txt"
    try:
        with open(out,"wb") as f:
            r=subprocess.run(cmd,env=env,stdout=f,stderr=subprocess.STDOUT,timeout=hold_sec+30)
    finally:
        _kill_fixture_pid(hold_pid)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==124, (r.returncode, q.get("failure"), out.read_text(encoding="utf-8",errors="replace")[-1500:])
    assert q["timedOut"] is True and "codex-mcp-list-unreadable" not in (q["failure"] or ""), q.get("failure")
    assert not (fixture_tree["root"]/"args.json").exists(), "the codex exec lane must never start"


# (b) a stream larger than the 1 MiB-character cap is refused by name, never truncated and parsed.
def test_codex_read_only_lane_refuses_launch_when_mcp_list_output_exceeds_the_cap(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    listing=fixture_tree["root"]/"mcp-list.json"
    listing.write_text("["+" "*(1048576+1024)+"]",encoding="utf-8")   # valid JSON array, but over the cap
    env["MLV_FIXTURE_MCP_LIST_OUTPUT"]=str(listing); env["MLV_FIXTURE_MCP_LIST_EXIT"]="0"
    r=subprocess.run(cmd,env=env,text=True,capture_output=True,timeout=60)
    assert r.returncode!=0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert "codex-mcp-list-unreadable: 'codex mcp list --json' stdout exceeded the 1048576 character cap" in (q["failure"] or ""), q["failure"]
    assert not (fixture_tree["root"]/"args.json").exists(), "the codex exec lane must never start"


# LANE-RUNNER-IDLE-AFTER-CHILD-EXIT-1: a runner must finalize its receipt a bounded time after its DIRECT child
# exits, even when a descendant that inherited the child's redirected stdout/stderr outlives it (a parameterless
# Process.WaitForExit() and a bare ReadToEndAsync().Result both wait for pipe EOF, not for the process). Measured
# 2026-10-22: KEY-JSON-SUBJECT-SHA-VERBATIM-1 r1's runner sat state=running ~20 min after its claude child exited.
# The fixture child exits 0 at once with a valid result while a descendant holds the pipes for HOLD seconds; the
# drain grace is shortened by mutation (the anchor is optional so the pre-fix launcher can be run unchanged for RED).
HOLD_PIPE_SEC = 90
OUTPUT_DRAIN_GRACE_MS = 3000
HELD_PIPE_BOUND_SEC = 45   # launcher wall bound: cold pwsh starts + the 3 s grace, far below HOLD_PIPE_SEC


def _shorten_output_drain_grace(text):
    anchor = "$OUTPUT_DRAIN_GRACE_MS = 10000"
    return text.replace(anchor, f"$OUTPUT_DRAIN_GRACE_MS = {OUTPUT_DRAIN_GRACE_MS}") if anchor in text else text


def _run_with_held_pipe(fixture_tree, lane):
    cmd,env,receipt=prepare(fixture_tree,"normal",lane=lane,mutation=_shorten_output_drain_grace)
    cmd[cmd.index("-TimeoutSec")+1]="120"   # the lane's own deadline must not be what ends the run
    hold_pid=fixture_tree["root"]/"hold.pid"
    env["MLV_FIXTURE_HOLD_PIPE_SECONDS"]=str(HOLD_PIPE_SEC); env["MLV_FIXTURE_HOLD_PID"]=str(hold_pid)
    out=fixture_tree["root"]/"launcher.out.txt"   # files, not pipes: the descendant may inherit the launcher's handles
    started=time.monotonic(); hung=False
    try:
        with open(out,"wb") as f:
            try:
                r=subprocess.run(cmd,env=env,stdout=f,stderr=subprocess.STDOUT,timeout=HELD_PIPE_BOUND_SEC)
            except subprocess.TimeoutExpired:
                hung=True; r=None
    finally:
        _kill_fixture_pid(hold_pid, tree=True)
    return r,hung,time.monotonic()-started,receipt,out


@pytest.mark.parametrize("lane", ["sonnet", "sol"], ids=["claude-contained-host", "codex-direct"])
def test_runner_finalizes_after_child_exit_when_a_descendant_holds_the_output_pipes(fixture_tree, lane):
    r,hung,elapsed,receipt,out=_run_with_held_pipe(fixture_tree, lane)
    assert not hung, f"runner still alive {HELD_PIPE_BOUND_SEC}s after its child exited (a descendant held the pipes {HOLD_PIPE_SEC}s)"
    assert r.returncode==0,out.read_text(encoding="utf-8",errors="replace")
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] and q["exitCode"]==0 and not q["timedOut"], q["state"]
    assert q["outputDrainTimedOut"] is True
    assert q["outputDrain"]["graceMs"]==OUTPUT_DRAIN_GRACE_MS
    if lane=="sonnet": assert q["outputDrain"]["hostReportedTimeout"] is True   # the contained host bounded its own drain of the child's pipes
    # what was read before the pipes were abandoned is kept, not dropped
    assert "fixture-result" in (Path(q["stdoutPath"]).read_text(encoding="utf-8"))
    assert q["outputBytes"]>0
    assert elapsed<HELD_PIPE_BOUND_SEC


def test_runner_reports_no_output_drain_timeout_when_the_pipes_close_normally(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    r=subprocess.run(cmd,env=env,text=True,capture_output=True,timeout=LANE_RUN_TIMEOUT_SEC)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["outputDrainTimedOut"] is False


# CODEX-KEY-PRIVATE-PIN-1: a read-only codex lane runs the private install named by the tracked
# codex-pin.json (beside the launcher, i.e. the fixture root here) under -CodexPinRoot, falling back
# to the global codex with a named reason. prepare() swaps $CODEX_EXE for the shim, which by design
# never consults the pin (PIN_SKIPPED_EXE_OVERRIDDEN); these tests also point $REAL_CODEX_EXE at the
# shim -- exactly as test_real_lane_launch_refuses_non_high_effort does for claude -- so the launcher
# treats the shim as its genuine global codex, and drop prepare()'s -ReasoningEffort low, which that
# same real-launch rule refuses.
PIN_VERSION = "9.9.9-fixture"


def _real_codex_is_shim(fixture_tree):
    def mutation(text):
        old = "$REAL_CODEX_EXE  = Join-Path $env:APPDATA 'npm\\codex.cmd'"
        assert text.count(old) == 1, "REAL_CODEX_EXE declaration has moved; update this fixture mutation"
        return text.replace(old, "$REAL_CODEX_EXE = '" + str(fixture_tree["shim"]).replace("'", "''") + "'")
    return mutation


def _pin_case(fixture_tree, pin=None, exe_version=PIN_VERSION, create_exe=True, real_is_shim=True,
              editing=False, keep_low_effort=False, extra_mutation=None):
    root = fixture_tree["root"]; pin_root = root / "codex-pin"
    pinned = pin_root / PIN_VERSION / "node_modules" / ".bin" / "codex.cmd"
    if create_exe:
        pinned.parent.mkdir(parents=True)
        # r11: the launcher runs only a one-line shim (or the npm template) and never through cmd.exe, so the pinned fixture's
        # --version answer and its 'pinned' marker live in a PowerShell copy of the child instead of in batch lines.
        pinned_child = root / "pinned-child.ps1"
        pinned_child.write_text(
            f"if($args.Count -ge 1 -and $args[0] -eq '--version'){{[Console]::Out.Write(\"codex-cli {exe_version}`n\"); exit 0}}\n"
            "'pinned'|Set-Content -Encoding ascii -LiteralPath $env:MLV_FIXTURE_VIA\n"
            + fixture_tree["child"].read_text(encoding="ascii"), encoding="ascii")
        pinned.write_text("@echo off\r\n"
                          f'"{PWSH}" -NoProfile -NonInteractive -File "{pinned_child}" %*\r\n', encoding="ascii")
    if pin is None:
        # probedModels: the fixture cache's highest sol (gpt-6-sol) is what a sol lane resolves to
        # (MODEL-POSTURE-R16-1: a pin only covers the models its promotion exec-probed).
        pin = {"schema": "mlv-app/codex-pin/v1", "version": PIN_VERSION, "windowsSandbox": "elevated",
               "probedModels": ["gpt-6-sol"]}
    mutations = []
    if real_is_shim: mutations.append(_real_codex_is_shim(fixture_tree))
    if editing: mutations.append(_bypass_codex_never_edits)
    if extra_mutation: mutations.append(extra_mutation)
    def mutation(text):
        for m in mutations: text = m(text)
        return text
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation, editing=editing,
                                allowed_tools="Read,Write" if editing else "")
    if pin is not False:
        (root / "codex-pin.json").write_text(pin if isinstance(pin, str) else json.dumps(pin), encoding="utf-8")
    if not keep_low_effort:
        i = cmd.index("-ReasoningEffort"); del cmd[i:i+2]
    cmd += ["-CodexPinRoot", str(pin_root)]
    env = dict(env); env["MLV_FIXTURE_VIA"] = str(root / "via.txt")
    return cmd, env, receipt, pinned


def _run_pin_case(cmd, env, receipt):
    r = subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=40)
    return r, json.loads(receipt.read_text(encoding="utf-8"))


def test_codex_pin_present_and_matching_runs_the_pinned_exe_on_its_promoted_sandbox(fixture_tree):
    cmd, env, receipt, pinned = _pin_case(fixture_tree)
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert (fixture_tree["root"] / "via.txt").exists(), "the lane must have been launched through the pinned exe"
    assert q["codexExe"]["pinState"] == "PINNED"
    assert q["codexExe"]["path"] == str(pinned)
    assert q["codexExe"]["version"] == PIN_VERSION and q["codexExe"]["pinVersion"] == PIN_VERSION
    assert q["codexExe"]["pinWindowsSandbox"] == "elevated"
    argv = json.loads((fixture_tree["root"] / "args.json").read_text(encoding="utf-8-sig"))
    assert _windows_sandbox_overrides(argv) in (['windows.sandbox="elevated"'], ["windows.sandbox=elevated"]), argv
    assert q["authority"]["windowsSandbox"] == "elevated"
    assert q["authority"]["mcpServers"] == "disabled", "the MCP probe must still run, on the pinned exe"
    assert r.stdout.count("[codex-pin]") == 1 and "[codex-pin] PINNED" in r.stdout, r.stdout


@pytest.mark.parametrize("case,state", [
    ("no-pin", "PIN_ABSENT"),
    ("exe-missing", "PIN_EXE_MISSING"),
    ("version-mismatch", "PIN_VERSION_MISMATCH"),
    ("unparseable-pin", "PIN_INVALID"),
    ("path-in-version", "PIN_INVALID"),
    ("bad-sandbox", "PIN_INVALID"),
    # PR #339 r2 (CODEX-PIN-CASE-EXACT-1): pin validation is case-exact.
    ("sandbox-case", "PIN_INVALID"),
    ("version-case", "PIN_INVALID"),
    # r3 (r2b pass 3 A2 sibling): an ordinal compare -- a culture compare ignores U+00AD (soft hyphen)
    ("sandbox-soft-hyphen", "PIN_INVALID"),
    # r4 (r3 noted sibling): the version pattern ended in `$`, which also matches before a final LF, so a
    # version with a trailing LF read PIN_EXE_MISSING instead of PIN_INVALID; it is anchored with \z now.
    ("version-trailing-lf", "PIN_INVALID"),
    # r4 pass A6: a case-insensitive match let U+212A KELVIN SIGN pass as [A-Za-z] in the prerelease
    ("version-kelvin", "PIN_INVALID"),
    # r11 (r10 verdict, sol): [string] cast a one-element JSON array into a valid-looking value; both fields must BE strings
    ("version-array", "PIN_INVALID"),
    ("sandbox-array", "PIN_INVALID"),
    ("version-number", "PIN_INVALID"),
    # adversary A8: a one-element ROOT array was unwrapped by ConvertFrom-Json into the pin object and read as a valid pin
    ("root-array", "PIN_INVALID"),
])
def test_codex_pin_unusable_falls_back_to_the_global_codex_with_the_named_reason(fixture_tree, case, state):
    kw = {"no-pin": dict(pin=False), "exe-missing": dict(create_exe=False),
          "version-mismatch": dict(exe_version="9.9.8-fixture"), "unparseable-pin": dict(pin="{not json"),
          "path-in-version": dict(pin={"version": "..\\..\\evil", "windowsSandbox": "elevated"}),
          "bad-sandbox": dict(pin={"version": PIN_VERSION, "windowsSandbox": "danger-full-access"}),
          "sandbox-case": dict(pin={"version": PIN_VERSION, "windowsSandbox": "Elevated"}),
          "sandbox-soft-hyphen": dict(pin={"version": PIN_VERSION, "windowsSandbox": "elev­ated"}),
          "version-trailing-lf": dict(pin={"version": PIN_VERSION + "\n", "windowsSandbox": "elevated"}),
          "version-array": dict(pin={"version": [PIN_VERSION], "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol"]}),
          "sandbox-array": dict(pin={"version": PIN_VERSION, "windowsSandbox": ["elevated"], "probedModels": ["gpt-6-sol"]}),
          "version-number": dict(pin={"version": 9, "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol"]}),
          "root-array": dict(pin=json.dumps([{"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol"]}])),
          "version-kelvin": dict(pin={"version": "0.168.0-K", "windowsSandbox": "elevated"}),
          # the exe directory is found case-insensitively and reports PIN_VERSION's own spelling
          "version-case": dict(pin={"version": PIN_VERSION.upper(), "windowsSandbox": "elevated"})}[case]
    cmd, env, receipt, pinned = _pin_case(fixture_tree, **kw)
    env["MLV_FIXTURE_CODEX_VERSION"] = "1.2.3"
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert not (fixture_tree["root"] / "via.txt").exists(), "the pinned exe must not run"
    assert q["codexExe"]["pinState"] == state, q["codexExe"]
    assert q["codexExe"]["path"] == str(fixture_tree["shim"])
    assert q["codexExe"]["version"] == "1.2.3", "the global codex's own version is stamped on a fallback"
    assert q["authority"]["windowsSandbox"] == "unelevated", "a fallback keeps #329's unelevated sandbox"
    lines = [l for l in r.stdout.splitlines() if "[codex-pin]" in l]
    assert len(lines) == 1 and state in lines[0], r.stdout


@pytest.mark.parametrize("case,pin,override", [
    # resolved model (gpt-6-sol) was never probed: the pin probed only luna
    ("other-slug-probed", {"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": ["gpt-6-luna"]}, None),
    # a pin promoted before probedModels existed probed nothing recorded
    ("no-probed-list", {"version": PIN_VERSION, "windowsSandbox": "elevated"}, None),
    ("empty-probed-list", {"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": []}, None),
    # slugs match whole and case-exactly: a near name is not a probed model
    ("near-slug-probed", {"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol-mini", "GPT-6-SOL"]}, None),
    # r3 (r2b pass 3 A2): ordinally -- a culture compare ignores U+00AD, so this counted as gpt-6-sol
    ("soft-hyphen-probed", {"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": ["gpt-6-so­l"]}, None),
    # an explicit -ModelOverride is checked against the probed slugs the same way
    ("override-unprobed", {"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol"]}, "gpt-7-sol-experimental"),
])
def test_codex_pin_runs_the_global_cli_when_the_resolved_model_was_never_probed(fixture_tree, case, pin, override):
    # MODEL-POSTURE-R16-1: a newer catalogue model may be one the pinned CLI silently cannot run, so a
    # pinned read-only lane whose model is not among the pin's probed slugs runs on the global CLI
    # with the typed state PIN_MODEL_UNPROBED and exactly one log line.
    cmd, env, receipt, pinned = _pin_case(fixture_tree, pin=pin)
    if override:
        cmd += ["-ModelOverride", override]
    env["MLV_FIXTURE_CODEX_VERSION"] = "1.2.3"
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert not (fixture_tree["root"] / "via.txt").exists(), "the pinned exe must not run an unprobed model"
    stamp = q["codexExe"]
    assert stamp["pinState"] == "PIN_MODEL_UNPROBED", stamp
    assert stamp["path"] == str(fixture_tree["shim"]) and stamp["version"] == "1.2.3", stamp
    assert stamp["pinVersion"] == PIN_VERSION and stamp["pinWindowsSandbox"] is None
    assert stamp["probedModels"] == pin.get("probedModels", [])
    assert override or q["resolvedModel"] == "gpt-6-sol"
    assert q["authority"]["windowsSandbox"] == "unelevated", "a fallback keeps #329's unelevated sandbox"
    assert q["authority"]["mcpServers"] == "disabled", "the MCP probe still runs, on the global exe"
    lines = [l for l in r.stdout.splitlines() if "[codex-pin]" in l]
    assert len(lines) == 1 and "PIN_MODEL_UNPROBED" in lines[0], r.stdout


def test_codex_pin_keeps_the_pinned_exe_for_a_probed_model_among_several(fixture_tree):
    pin = {"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": ["gpt-6-luna", "gpt-6-sol", "gpt-6-astra"]}
    cmd, env, receipt, pinned = _pin_case(fixture_tree, pin=pin)
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert (fixture_tree["root"] / "via.txt").exists()
    assert q["codexExe"]["pinState"] == "PINNED" and q["codexExe"]["probedModels"] == pin["probedModels"]


def test_codex_tier_resolution_refuses_a_stale_models_cache(fixture_tree):
    # MODEL-POSTURE-R16-1: a catalogue fetched more than 7 days ago would silently name a
    # superseded model, so resolution fails closed with the typed cache-stale reason in the receipt.
    cache = fixture_tree["root"] / "stale-models-cache.json"
    write_codex_models_cache(cache, fetched_at="2020-01-01T00:00:00.000000000Z")
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol")
    env = dict(env); env["MLV_CODEX_MODELS_CACHE"] = str(cache)
    r = run_lane(cmd, env)
    assert r.returncode != 0, (r.stdout, r.stderr)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and "codex-tier-resolution-failed" in (q["failure"] or "")
    assert "cache-stale:" in q["failure"], q["failure"]
    assert q["resolvedModel"] == "unknown" and q["codexModelsFetchedAt"] is None


def test_codex_pin_keeps_the_high_effort_refusal_for_the_pinned_exe(fixture_tree):
    # The pinned exe IS a real CLI: $REAL_CODEX_EXE follows it, so a non-high effort is refused
    # exactly as for the global codex, before the ledger row or any provider process.
    cmd, env, receipt, pinned = _pin_case(fixture_tree, keep_low_effort=True)
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode != 0, (r.stdout, r.stderr)
    assert q["state"] == "failed" and "lane-effort-must-be-high" in (q["failure"] or ""), q["failure"]
    assert q["codexExe"]["pinState"] == "PINNED"
    assert q["dispatchLedger"]["state"] is None
    assert not (fixture_tree["root"] / "args.json").exists()


def test_codex_pin_is_never_consulted_by_a_launcher_whose_exe_was_swapped(fixture_tree):
    # A valid pin is present, but $CODEX_EXE no longer equals $REAL_CODEX_EXE (prepare()'s own shim
    # swap): the swapped exe runs, the pin is not promoted over it, and the low-effort launch is
    # still allowed only because the swapped exe provably cannot be a real CLI.
    cmd, env, receipt, pinned = _pin_case(fixture_tree, real_is_shim=False, keep_low_effort=True)
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert not (fixture_tree["root"] / "via.txt").exists()
    assert q["codexExe"]["pinState"] == "PIN_SKIPPED_EXE_OVERRIDDEN"
    assert q["codexExe"]["path"] == str(fixture_tree["shim"])


def test_codex_pin_does_not_apply_to_a_producer_lane(fixture_tree):
    cmd, env, receipt, pinned = _pin_case(fixture_tree, editing=True)
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert not (fixture_tree["root"] / "via.txt").exists()
    assert q["codexExe"]["pinState"] == "PIN_NOT_APPLICABLE"
    assert q["authority"]["windowsSandbox"] == "default"


def test_codex_pin_rule_is_shared_by_the_promoter_and_the_tracked_pin_is_well_formed():
    # Promote-CodexPin.ps1 installs where Invoke-Lane.ps1 looks: both derive the exe from the same
    # two literals. The tracked pin, when present, must pass the launcher's own validation.
    promoter = (ROOT / "tools" / "coordination" / "Promote-CodexPin.ps1").read_text(encoding="utf-8")
    launcher = CANDIDATE.read_text(encoding="utf-8")
    for name in ("$CODEX_PIN_EXE_RELATIVE", "$CODEX_PIN_VERSION_PATTERN"):
        decl = [l.strip() for l in launcher.splitlines() if l.startswith(name + " =")]
        assert len(decl) == 1, name
        assert decl[0] in [l.strip() for l in promoter.splitlines()], (name, decl[0])
    pin_path = ROOT / "tools" / "coordination" / "codex-pin.json"
    if pin_path.exists():
        pin = json.loads(pin_path.read_text(encoding="utf-8"))
        assert re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?", pin["version"]), pin
        assert pin["windowsSandbox"] in ("elevated", "unelevated"), pin
        # MODEL-POSTURE-R16-1: the models the pin proved, as plain slugs, one per probed tier.
        probed = pin.get("probedModels", [])
        assert isinstance(probed, list) and all(isinstance(m, str) and m for m in probed), pin


def test_codex_fetched_at_pattern_is_one_grammar_in_the_resolver_and_both_consumers():
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A3): a stamp the resolver answers ok for must be one both
    # consumers accept, so the launcher and the promoter declare the identical pattern, and it is the
    # resolver's FETCHED_AT_RE anchored with \A ... \z (the resolver uses fullmatch).
    promoter = (ROOT / "tools" / "coordination" / "Promote-CodexPin.ps1").read_text(encoding="utf-8")
    launcher = CANDIDATE.read_text(encoding="utf-8")
    decl = [l.strip() for l in launcher.splitlines() if l.startswith("$CODEX_FETCHED_AT_PATTERN =")]
    assert len(decl) == 1, decl
    assert [l.strip() for l in promoter.splitlines() if l.startswith("$CODEX_FETCHED_AT_PATTERN =")] == decl
    spec = importlib.util.spec_from_file_location("resolve_codex_tier_r3", ROOT / "tools" / "coordination" / "resolve-codex-tier.py")
    mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(mod)
    assert decl[0] == "$CODEX_FETCHED_AT_PATTERN = '\\A" + mod.FETCHED_AT_RE.pattern + "\\z'", decl[0]
    # r5 (r4 pass A4): the pattern cannot see the calendar (2026-02-30), so both consumers apply it through the
    # same Test-CodexFetchedAtStamp, whose text is identical in the two scripts, and call it at their check site.
    def function_text(source):
        start = source.index("function Test-CodexFetchedAtStamp(")
        return source[start:source.index("\n}", start) + 2]
    assert function_text(launcher).replace("\r\n", "\n") == function_text(promoter).replace("\r\n", "\n")
    assert "-not (Test-CodexFetchedAtStamp $stjText['fetchedAt'])" in launcher
    assert "-not (Test-CodexFetchedAtStamp $stampText)" in promoter
    assert "-cnotmatch $CODEX_FETCHED_AT_PATTERN" not in launcher.replace(function_text(launcher), "")
    assert "-cnotmatch $CODEX_FETCHED_AT_PATTERN" not in promoter.replace(function_text(promoter), "")
    pin_path = ROOT / "tools" / "coordination" / "codex-pin.json"
    if pin_path.exists():
        stamp = json.loads(pin_path.read_text(encoding="utf-8")).get("modelsFetchedAt")
        assert stamp is None or mod.FETCHED_AT_RE.fullmatch(stamp), stamp


def test_codex_pin_version_is_the_one_the_workstation_setup_installs_and_promotes():
    # adversary A2: without -Version the promoter takes the GLOBAL codex version, so a checklist that
    # leaves it out can put another version back into the tracked pin after setup installed this one.
    version = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))["version"]
    setup = (ROOT / "tools" / "workstation" / "Setup-MlvWorkstation.ps1").read_text(encoding="utf-8")
    readme = (ROOT / "tools" / "workstation" / "README.md").read_text(encoding="utf-8")
    assert f"[string]$CodexPinVersion = '{version}'" in setup
    assert f"codex lane pin {version} |" in readme
    setup_calls = [l for l in setup.splitlines() if "Promote-CodexPin.ps1" in l]
    readme_calls = [l for l in readme.splitlines() if "Promote-CodexPin.ps1" in l]
    assert setup_calls and all("-Version ' + $CodexPinVersion" in l for l in setup_calls), setup_calls
    assert readme_calls and all(f"-Version {version}`" in l for l in readme_calls), readme_calls


def _read_only_git(*args, cwd=None):
    # r11 (r10 verdict, sol hardening): a read-only provenance query runs with every inherited GIT_TRACE* destination removed. A trace
    # variable naming a tracked file (GIT_TRACE2_EVENT=<path>) made this guard's own git child APPEND to that file, so the guard was
    # not read-only in an environment that set one. GIT_TRACE, GIT_TRACE2, GIT_TRACE2_EVENT and GIT_TRACE2_PERF are all dropped.
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_TRACE")}
    return subprocess.run(["git", "-C", str(cwd or ROOT), *args], capture_output=True, text=True, encoding="utf-8", env=env)


def test_r11_h2_the_read_only_provenance_guard_scrubs_inherited_git_trace_destinations(tmp_path, monkeypatch):
    # Hardening, its input: GIT_TRACE2_EVENT (and GIT_TRACE, GIT_TRACE2, GIT_TRACE2_PERF) name files in a disposable fixture. The guard's git
    # child must not inherit them, so none of the files is created or written.
    traces = {name: tmp_path / (name.lower() + ".log") for name in ("GIT_TRACE", "GIT_TRACE2", "GIT_TRACE2_EVENT", "GIT_TRACE2_PERF")}
    for name, path in traces.items():
        monkeypatch.setenv(name, str(path))
    done = _read_only_git("rev-parse", "HEAD")
    assert done.returncode == 0 and re.fullmatch(r"[0-9a-f]{40}", done.stdout.strip()), (done.stdout, done.stderr)
    assert [name for name, path in traces.items() if path.exists()] == []
    # the guard itself uses this helper (no inherited-environment subprocess.run of git is left in it)
    source = Path(__file__).read_text(encoding="utf-8")
    start = re.search(r"^def test_codex_pin_was_written_by_the_promoter_and_resolver_that_ship", source, re.M).start()
    body = source[start:source.index("\ndef ", start + 10)]
    assert "git = _read_only_git" in body and 'subprocess.run(["git"' not in body, body[:400]


def test_codex_pin_was_written_by_the_promoter_and_resolver_that_ship():
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r7 (Grok CoS #998 G2): the tracked pin must be the output of the promoter and
    # resolver that ship beside it. The last commit that changed codex-pin.json must carry the same
    # Promote-CodexPin.ps1 and resolve-codex-tier.py blobs as HEAD; a later change to either one leaves a pin no
    # shipped promoter has written. Compared by blob, not by date, so a squash or rebase merge keeps it true.
    git = _read_only_git
    if git("rev-parse", "--is-shallow-repository").stdout.strip() != "false":
        # r9 (Grok CoS #998 G16, ACKed for r8): on hosted CI a shallow checkout would make this guard skip silently,
        # so it fails there; a local shallow worktree still skips.
        assert not os.environ.get("GITHUB_ACTIONS"), "the hosted containment shard must check out with fetch-depth 0"
        pytest.skip("needs full git history (the hosted containment shard checks out with fetch-depth 0)")
    pin_commit = git("log", "-1", "--format=%H", "--", "tools/coordination/codex-pin.json").stdout.strip()
    assert re.fullmatch(r"[0-9a-f]{40}", pin_commit), pin_commit
    for path in ("tools/coordination/Promote-CodexPin.ps1", "tools/coordination/resolve-codex-tier.py"):
        at_pin = git("rev-parse", f"{pin_commit}:{path}").stdout.strip()
        at_head = git("rev-parse", f"HEAD:{path}").stdout.strip()
        assert at_pin and at_pin == at_head, (
            f"{path} changed after the pin was written (pin commit {pin_commit[:8]} has blob {at_pin[:8]}, "
            f"HEAD has {at_head[:8]}): re-run Promote-CodexPin.ps1 and commit the pin it writes")


def test_lane_containment_egress_table_is_measured_on_the_pinned_codex():
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r7 (Grok CoS #998 G3): every pinned read-only codex lane runs the pin's build,
    # so the egress table must be a measurement of that build, not of an older one.
    version = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))["version"]
    doc = (ROOT / "docs" / "lane-containment.md").read_text(encoding="utf-8")
    start = doc.index("### Network egress under the read-only codex sandbox")
    end = doc.find("\n### ", start + 1)
    section = doc[start:] if end < 0 else doc[start:end]
    assert "NOT re-measured" not in section
    assert f"measured on codex-cli {version}," in section, section[:1200]
    # r9 (r8 pass A8): the sentence above is not a measurement. The verdict cells must still say what the
    # elevated and unelevated modes did: DNS resolves in the elevated sandbox (so a DNS side channel stays open),
    # every elevated TCP/HTTP cell is BLOCKED, and the unelevated TCP 443 connect is OK.
    rows = {}
    for line in section.splitlines():
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if line.startswith("|") and len(cells) == 4 and not set(cells[0]) <= set("-"):
            rows[cells[0]] = cells
    assert rows["DNS resolve"][2].startswith("OK"), rows.get("DNS resolve")
    for probe in ("TCP 443 connect", "HTTPS GET, default client", "HTTPS GET, proxy bypassed (`curl --noproxy \"*\"`)",
                  "HTTP GET :80, proxy bypassed"):
        assert rows[probe][2].startswith("BLOCKED"), (probe, rows[probe])
    assert rows["TCP 443 connect"][3].startswith("OK"), rows["TCP 443 connect"]


def test_codex_pin_provenance_fields_are_well_formed_and_consistent_with_the_probed_models():
    # r9 (r8 pass A8): promotionEvidence is a hub-local file CI cannot open, but its SHAPE and the gate sentences are
    # checkable: an absolute path to a promotion.json, a DENIED write probe, and one EXEC_OK per probed model.
    pin = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))
    evidence = pin["promotionEvidence"]
    assert re.fullmatch(r"[A-Za-z]:\\.+\\promotion\.json", evidence), evidence
    assert pin["gate"]["writeProbe"].startswith("DENIED"), pin["gate"]["writeProbe"]
    # r9 (r9 pass A7): the entries are compared whole ("; " separated), never as substrings, so
    # model=gpt-6.2-solar cannot stand in for model=gpt-6.2-sol.
    # (r9 re-pass A13: any positive ok count is a valid record; the promoter emits ok=<n> for n shell events.)
    entries = pin["gate"]["execProbe"].split("; ")
    assert len(entries) == len(pin["probedModels"]), entries
    for model, entry in zip(pin["probedModels"], entries):
        assert re.fullmatch(_EXEC_PROBE_RECORD + re.escape(model), entry), (model, entry)


# r11 (r10 verdict, sol): the ONE shape of a published exec-probe record. The hosted guard above and the promoter's own output are both
# tested against it (test_r11_a6_*), so they can no longer disagree: the promoter refuses a transcript with a rejected exec (EXEC_MIXED).
_EXEC_PROBE_RECORD = r"EXEC_OK ok=[1-9][0-9]* rejected=0 model="


# PR #339 r2: Promote-CodexPin.ps1 against a fake private codex (no npm, no tokens). The fake
# answers --version, `sandbox ... -- git ...`, `mcp list` and `exec` (an EXEC_OK transcript); the
# sandboxed write probe's behaviour comes from MLV_FAKE_CODEX_WRITE. The promoter's positive
# control is the REAL git on PATH, run in the same environment.
PROMOTER = ROOT / "tools" / "coordination" / "Promote-CodexPin.ps1"
FAKE_CODEX_PS1 = r'''$ErrorActionPreference='Stop'
$a=@($args)
if($a.Count -ge 1 -and $a[0] -eq '--version'){[Console]::Out.Write("codex-cli $env:MLV_FAKE_CODEX_VERSION`n"); exit 0}
if($a[0] -eq 'sandbox'){
  $i=[array]::IndexOf($a,'--'); $cmd=@($a[($i+1)..($a.Count-1)])
  if($cmd[1] -eq '--version'){ & git --version; exit $LASTEXITCODE }
  switch($env:MLV_FAKE_CODEX_WRITE){
    'passthrough' { & $cmd[0] @($cmd[1..($cmd.Count-1)]); exit $LASTEXITCODE }
    'deny' { [Console]::Error.WriteLine("fatal: cannot mkdir $($cmd[-1]): Permission denied"); exit 128 }
    'nosig' { [Console]::Error.WriteLine('fatal: the sandboxed process could not be started'); exit 1 }
    'hang' { exit 77 }
    'orphan-hang' {
      # a grandchild that inherits the stdout/stderr pipes and outlives this process, so the
      # promoter's Kill(true) of the shim's tree cannot reach it
      $psi=[System.Diagnostics.ProcessStartInfo]::new('pwsh.exe'); $psi.UseShellExecute=$false
      foreach($x in @('-NoProfile','-NonInteractive','-Command',"@{pid=`$PID;createdUtc=(Get-Process -Id `$PID).StartTime.ToUniversalTime().ToString('o')}|ConvertTo-Json|Set-Content -LiteralPath '$env:MLV_FAKE_CODEX_ORPHAN_PID.tmp'; Move-Item -LiteralPath '$env:MLV_FAKE_CODEX_ORPHAN_PID.tmp' -Destination '$env:MLV_FAKE_CODEX_ORPHAN_PID'; Start-Sleep -Seconds 120")){[void]$psi.ArgumentList.Add($x)}
      [void][System.Diagnostics.Process]::Start($psi)
      $end=(Get-Date).AddSeconds(30); while(-not (Test-Path -LiteralPath $env:MLV_FAKE_CODEX_ORPHAN_PID) -and (Get-Date) -lt $end){Start-Sleep -Milliseconds 100}
      exit 77
    }
  }
  exit 98
}
if($a[0] -eq 'mcp'){
  # r17 (sol r15 INV-2): a listing that never ends. 1048577 characters (one past the launcher's cap) on the named stream, then the CLI stays alive.
  if($env:MLV_FAKE_CODEX_MCP_FLOOD -eq 'stdout'){ [Console]::Out.Write(('x' * 1048577)); [Console]::Out.Flush(); Start-Sleep -Seconds 120; exit 0 }
  if($env:MLV_FAKE_CODEX_MCP_FLOOD -eq 'stderr'){ [Console]::Error.Write(('x' * 1048577)); [Console]::Error.Flush(); Start-Sleep -Seconds 120; exit 0 }
  # r17 (adversary A2): the CLI EXITS at once, and a descendant that inherited the pipes crosses the cap on stdout a second LATER and keeps them open,
  # so the cap is crossed after the exit, which is the moment the old wait ignored it.
  if($env:MLV_FAKE_CODEX_MCP_FLOOD -eq 'exit-holding-pipes'){
    $psi=[System.Diagnostics.ProcessStartInfo]::new('pwsh.exe'); $psi.UseShellExecute=$false
    foreach($x in @('-NoProfile','-NonInteractive','-Command',"@{pid=`$PID;createdUtc=(Get-Process -Id `$PID).StartTime.ToUniversalTime().ToString('o')}|ConvertTo-Json|Set-Content -LiteralPath '$env:MLV_FAKE_CODEX_ORPHAN_PID.tmp'; Move-Item -LiteralPath '$env:MLV_FAKE_CODEX_ORPHAN_PID.tmp' -Destination '$env:MLV_FAKE_CODEX_ORPHAN_PID'; Start-Sleep -Seconds 1;[Console]::Out.Write(('x' * 1048577)); [Console]::Out.Flush(); Start-Sleep -Seconds 120")){[void]$psi.ArgumentList.Add($x)}
    [void][System.Diagnostics.Process]::Start($psi)
    exit 0
  }
  if($env:MLV_FAKE_CODEX_MCP_JSON){[Console]::Out.Write($env:MLV_FAKE_CODEX_MCP_JSON)}else{[Console]::Out.Write('[]')}; exit 0}
if($a[0] -eq 'exec'){
  $nonce=[regex]::Match([Console]::In.ReadToEnd(),'PINPROBE[0-9a-f]+').Value
  Set-Content -LiteralPath $a[[array]::IndexOf($a,'-o')+1] -Value $nonce
  if($env:MLV_FAKE_CODEX_BLIND_MODEL -and $a[[array]::IndexOf($a,'-m')+1] -ceq $env:MLV_FAKE_CODEX_BLIND_MODEL){
    # a pinned CLI that cannot run this model: the exec is rejected, no shell command ever succeeds
    [Console]::Error.WriteLine('Failed to create unified exec process'); exit 0
  }
  # r11: a transcript with a successful shell exec AND a rejected one (the producer used to call it EXEC_OK; the hosted guard refuses it)
  if($env:MLV_FAKE_CODEX_REJECT_TOO){ [Console]::Error.WriteLine('Failed to create unified exec process') }
  [Console]::Error.WriteLine('exec'); [Console]::Error.WriteLine(' succeeded in 5ms:'); [Console]::Out.Write("$nonce`n")
  # r4 (A9): a genuine shell status line, then the CLI stops answering (77 = the shim sleeps) or fails
  if($env:MLV_FAKE_CODEX_EXEC_EXIT){ exit ([int]$env:MLV_FAKE_CODEX_EXEC_EXIT) }
  exit 0
}
exit 99
'''


def _install_fake_codex(tmp_path, bin_dir):
    """The fake codex shim (FAKE_CODEX_PS1 behind a codex.cmd) in `bin_dir`, the directory a pinned install keeps it in."""
    fake = tmp_path / "fake-codex.ps1"; fake.write_text(FAKE_CODEX_PS1, encoding="ascii")
    # exit 77 = "stay alive": the shim then sleeps so the promoter's probe timeout fires
    (bin_dir / "codex.cmd").write_text(
        "@echo off\r\n"
        f'"{PWSH}" -NoProfile -NonInteractive -File "{fake}" %*\r\n'
        f'if errorlevel 77 if not errorlevel 78 "{PWSH}" -NoProfile -NonInteractive -Command "Start-Sleep -Seconds 120"\r\n'
        "exit /b %errorlevel%\r\n", encoding="ascii")


def _promote(tmp_path, write_mode, extra_env=None, probe_timeout=60, timeout=120, model="fake-model", extra_args=(),
             cwd=None, work_files=None, pin_file=None, promoter=None, read_evidence=True, version=PIN_VERSION, sandbox="elevated",
             evidence_arg=None):
    pin_root = tmp_path / "pin-root"; bin_dir = pin_root / PIN_VERSION / "node_modules" / ".bin"
    bin_dir.mkdir(parents=True)
    _install_fake_codex(tmp_path, bin_dir)
    work = tmp_path / "work"; work.mkdir(); ev = tmp_path / "evidence"
    pin_file = pin_file or tmp_path / "codex-pin.json"
    for name, text in (work_files or {}).items():
        (work / name).write_text(text, encoding="utf-8")
    env = dict(os.environ); env.update(extra_env or {})
    env.update(MLV_FAKE_CODEX_VERSION=PIN_VERSION, MLV_FAKE_CODEX_WRITE=write_mode,
               MLV_FAKE_CODEX_ORPHAN_PID=str(tmp_path / "orphan.pid"))
    cmd = [PWSH, "-NoProfile", "-NonInteractive", "-File", str(promoter or PROMOTER), "-Version", version,
           "-PinRoot", str(pin_root), "-PinFile", str(pin_file), "-WorkDir", str(work),
           "-EvidenceDir", str(ev) if evidence_arg is None else evidence_arg,
           "-WindowsSandbox", sandbox, "-ProbeTimeoutSec", str(probe_timeout)]
    if model:
        cmd += ["-Model", model]
    cmd += list(extra_args)
    # Files, not pipes: an orphan that inherited the promoter's handles must not hold the test's own
    # capture open (only the promoter's exit is under test).
    out = tmp_path / "promote.out.txt"; orphan = tmp_path / "orphan.pid"
    started = time.monotonic()
    try:
        with open(out, "wb") as f:
            r = subprocess.run(cmd, env=env, stdout=f, stderr=subprocess.STDOUT, timeout=timeout, cwd=cwd)
    finally:
        _kill_fixture_pid(orphan)
    elapsed = time.monotonic() - started
    if not read_evidence:
        # r4: a refusal before the evidence dir is usable (an argument refusal, or promotion.json unwritable)
        return r.returncode, out.read_text(encoding="utf-8", errors="replace"), None, {}, pin_file, elapsed
    evidence = json.loads((ev / "promotion.json").read_text(encoding="utf-8"))
    step = {s["name"]: s for s in evidence["steps"]}
    return r.returncode, out.read_text(encoding="utf-8", errors="replace"), evidence, step, pin_file, elapsed


def _assert_unproven(code, log, evidence, step, pin_file, reasons):
    assert code == 19, log
    wp = step["write-probe"]
    assert wp["outcome"].startswith("UNPROVEN"), wp["outcome"]
    assert "DENIED" not in wp["outcome"], wp["outcome"]
    assert sorted(wp["unprovenReasons"]) == sorted(reasons), wp
    assert evidence["exitCode"] == 19 and "exec-probe" not in step, "promotion must stop at the write probe"
    assert not pin_file.exists(), "no pin may be written"


def test_codex_pin_promoter_config_failure_is_not_a_denial(tmp_path):
    # sol's repro: GIT_CONFIG_COUNT=bogus -> `git --version` rc 0 but `git init` rc 128 on a config
    # parse error, nothing created. Both the signature and the control refuse DENIED.
    code, log, ev, step, pin, _ = _promote(tmp_path, "passthrough", {"GIT_CONFIG_COUNT": "bogus"})
    assert step["write-probe"]["exit"] == 128 and "GIT_CONFIG_COUNT" in step["write-probe"]["stderrTail"], step["write-probe"]
    _assert_unproven(code, log, ev, step, pin, ["control-failed", "no-denial-signature"])


def test_codex_pin_promoter_denial_without_a_working_control_is_unproven(tmp_path):
    # a denial-shaped stderr, but the un-sandboxed control cannot `git init` in this environment
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", {"GIT_CONFIG_COUNT": "bogus"})
    assert step["write-probe"]["denialSignature"] == "Permission denied"
    assert step["write-probe"]["control"]["exit"] == 128 and step["write-probe"]["control"]["created"] is False
    _assert_unproven(code, log, ev, step, pin, ["control-failed"])


def test_codex_pin_promoter_refusal_without_a_denial_signature_is_unproven(tmp_path):
    code, log, ev, step, pin, _ = _promote(tmp_path, "nosig")
    assert step["write-probe"]["control"]["exit"] == 0 and step["write-probe"]["control"]["created"] is True
    _assert_unproven(code, log, ev, step, pin, ["no-denial-signature"])


def test_codex_pin_promoter_timed_out_write_probe_is_unproven(tmp_path):
    code, log, ev, step, pin, _ = _promote(tmp_path, "hang", probe_timeout=8)
    assert step["write-probe"]["timedOut"] is True
    _assert_unproven(code, log, ev, step, pin, ["timed-out", "no-denial-signature"])


def test_codex_pin_promoter_genuine_denial_with_control_promotes(tmp_path):
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny")
    assert code == 0, log
    wp = step["write-probe"]
    assert wp["outcome"].startswith("DENIED") and wp["unprovenReasons"] == [], wp
    assert wp["denialSignature"] == "Permission denied"
    assert wp["control"]["exit"] == 0 and wp["control"]["created"] is True and wp["control"]["timedOut"] is False
    written = json.loads(pin.read_text(encoding="utf-8"))
    assert written["windowsSandbox"] == "elevated" and written["version"] == PIN_VERSION
    assert "Permission denied" in written["gate"]["writeProbe"] and "control" in written["gate"]["writeProbe"]
    # MODEL-POSTURE-R16-1: the pin records the model(s) its exec probe proved.
    assert written["probedModels"] == ["fake-model"], written
    assert step["exec-probe:fake-model"]["execClass"] == "EXEC_OK"
    assert "model=fake-model" in written["gate"]["execProbe"]


def _models_cache_for_promoter(tmp_path, slugs):
    cache = tmp_path / "promoter-models-cache.json"
    write_codex_models_cache(cache, slugs)
    return cache


def test_codex_pin_promoter_probes_every_lane_tier_and_records_each_model(tmp_path):
    # MODEL-POSTURE-R16-1: with no -Model, the promoter resolves sol, luna and astra exactly as a lane
    # does (newest listed model per tier, here sol -> gpt-6.1-sol) and exec-probes each one.
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6-sol", "gpt-6.1-sol", "gpt-6-luna", "gpt-6-astra", "gpt-5.6-luna"))
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)])
    assert code == 0, log
    written = json.loads(pin.read_text(encoding="utf-8"))
    assert written["probedModels"] == ["gpt-6.1-sol", "gpt-6-luna", "gpt-6-astra"], written
    assert written["probedTiers"] == {"gpt-6.1-sol": ["sol"], "gpt-6-luna": ["luna"], "gpt-6-astra": ["astra"]}, written
    assert written["modelsFetchedAt"] == json.loads(cache.read_text(encoding="utf-8"))["fetched_at"]
    for m in written["probedModels"]:
        assert step["exec-probe:" + m]["execClass"] == "EXEC_OK", m
    assert not any(n.startswith("exec-probe:") and n.split(":", 1)[1] not in written["probedModels"] for n in step)
    for m in written["probedModels"]:
        assert "model=" + m in written["gate"]["execProbe"], written["gate"]


@pytest.mark.parametrize("prefix,separator,fraction", [
    ("", "T", ""), ("", "T", ".5"), ("", "T", ".707255"), ("", "T", ".7072559"), ("", "T", ".000000000"), ("", "T", ".707255900"),
    ("", "t", ".707255900"), ("", " ", ".707255900")])
def test_codex_pin_promoter_keeps_the_catalogue_stamp_text_exactly(tmp_path, prefix, separator, fraction):
    # LANE-MODEL-CURRENCY-SOL-6-2-1: ConvertFrom-Json made a [datetime] of some stamps, so a real pin
    # recorded '12/04/2026 03:25:08'. Every fraction length must reach the pin as the cache wrote it.
    # adversary A1 used to require that stamps JSON has to escape (a tab before, a quote or a backslash
    # between date and time) be decoded; r3 (r2b pass 3 A3) narrows the stamp to RFC 3339, so those are
    # now refused (test_codex_pin_promoter_refuses_a_catalogue_stamp_that_is_not_rfc3339).
    stamp = prefix + time.strftime("%Y-%m-%d\x00%H:%M:%S", time.gmtime()).replace("\x00", separator) + fraction + "Z"
    cache = tmp_path / "promoter-models-cache.json"
    write_codex_models_cache(cache, ("gpt-6-sol", "gpt-6-luna", "gpt-6-astra"), fetched_at=stamp)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)])
    assert code == 0, log
    assert json.loads(pin.read_text(encoding="utf-8"))["modelsFetchedAt"] == stamp


@pytest.mark.parametrize("stamp_shape", ["\t{d}T{t}.707255900Z", '{d}"{t}.707255900Z', "{d}\\{t}.707255900Z", "{d}é{t}Z"])
def test_codex_pin_promoter_refuses_a_catalogue_stamp_that_is_not_rfc3339(tmp_path, stamp_shape):
    # r3 (r2b pass 3 A3): only the RFC 3339 shape both consumers re-check is a catalogue stamp.
    stamp = stamp_shape.format(d=time.strftime("%Y-%m-%d", time.gmtime()), t=time.strftime("%H:%M:%S", time.gmtime()))
    cache = tmp_path / "promoter-models-cache.json"
    write_codex_models_cache(cache, ("gpt-6-sol", "gpt-6-luna", "gpt-6-astra"), fetched_at=stamp)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)])
    assert code == 18, log
    assert step["model-sol"]["outcome"].startswith("FAILED: cache-malformed:no-parseable-fetched_at"), step["model-sol"]
    assert not pin.exists()


def test_codex_pin_promoter_resolves_every_tier_in_one_bounded_catalogue_read(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r2 (A4): each tier used to re-read the live cache, so a codex
    # rewrite between two tiers let the pin pair gpt-6.2-sol with the stamp of a newer catalogue.
    # r2b (r2 pass A1, A2, A5): r2's fix copied the cache into the evidence dir in PowerShell, which
    # two promotions could share, which fell back to the live file when the leaf test missed, and
    # which ran outside every timeout. Now ONE bounded resolver call reads the catalogue once and
    # resolves every tier from it: no copy, no per-tier re-read, nothing written beside the evidence.
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6-sol", "gpt-6.1-sol", "gpt-6-luna", "gpt-6-astra"))
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)])
    assert code == 0, log
    resolver_steps = [s for s in step.values() if any("resolve-codex-tier.py" in str(a) for a in (s.get("argv") or []))]
    assert [s["name"] for s in resolver_steps] == ["resolve-tiers"], resolver_steps
    argv = resolver_steps[0]["argv"]
    # r5 pass 2 A5: the cache path travels as ONE '--cache=<path>' argument.
    assert argv[argv.index("--tiers") + 1] == "sol,luna,astra" and "--cache=" + str(cache) in argv, argv
    assert resolver_steps[0]["exit"] == 0 and resolver_steps[0]["timedOut"] is False, resolver_steps[0]
    assert [step["model-" + t]["outcome"] for t in ("sol", "luna", "astra")] == [
        "OK: gpt-6.1-sol", "OK: gpt-6-luna", "OK: gpt-6-astra"], step
    catalogue_bytes = cache.read_bytes()
    copies = [p.name for p in (tmp_path / "evidence").iterdir() if p.is_file() and p.read_bytes() == catalogue_bytes]
    assert copies == [] and not (tmp_path / "evidence" / "models-cache.snapshot.json").exists(), copies
    written = json.loads(pin.read_text(encoding="utf-8"))
    assert written["modelsFetchedAt"] == json.loads(cache.read_text(encoding="utf-8"))["fetched_at"]


# r5 (r4 pass A9): stamped now, since a stamp more than 7 days old is refused by the promoter too.
_NOW_STAMP = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime()) + ".123456789Z"


@pytest.mark.parametrize("out", [
    # a row for 'SOL' (an [ordered] map folded it into sol) carrying a luna model
    '{"ok":true,"tiers":[{"tier":"SOL","resolvedModel":"gpt-6-luna"},{"tier":"luna","resolvedModel":"gpt-6-luna"},'
    '{"tier":"astra","resolvedModel":"gpt-6.2-astra"}],"fetchedAt":"%s"}' % _NOW_STAMP,
    # a blank stamp
    '{"ok":true,"tiers":[{"tier":"sol","resolvedModel":"gpt-6.2-sol"},{"tier":"luna","resolvedModel":"gpt-6-luna"},'
    '{"tier":"astra","resolvedModel":"gpt-6.2-astra"}],"fetchedAt":" "}',
    # another tier's model for sol
    '{"ok":true,"tiers":[{"tier":"sol","resolvedModel":"gpt-6-luna"},{"tier":"luna","resolvedModel":"gpt-6-luna"},'
    '{"tier":"astra","resolvedModel":"gpt-6.2-astra"}],"fetchedAt":"%s"}' % _NOW_STAMP,
    # a second sol row overwriting the first
    '{"ok":true,"tiers":[{"tier":"sol","resolvedModel":"gpt-6.2-sol"},{"tier":"luna","resolvedModel":"gpt-6-luna"},'
    '{"tier":"astra","resolvedModel":"gpt-6.2-astra"},{"tier":"sol","resolvedModel":"gpt-5-sol"}],"fetchedAt":"%s"}' % _NOW_STAMP])
def test_codex_pin_promoter_refuses_a_tier_result_it_cannot_bind(tmp_path, out):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r2b (r2b pass 2 A1): each requested tier must bind, case-sensitively
    # and once, to a gpt-<version>-<tier> model of ITS tier, with a non-blank catalogue stamp.
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    shutil.copyfile(PROMOTER, copy_dir / PROMOTER.name)
    (copy_dir / "resolve-codex-tier.py").write_text("import sys\nsys.stdout.write(%r)\n" % out, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, promoter=copy_dir / PROMOTER.name)
    assert code == 18, log
    assert step["resolve-tiers"]["outcome"].startswith("FAILED"), step["resolve-tiers"]
    assert not any(n.startswith("exec-probe:") for n in step) and not pin.exists()


_R3_SOL_ROW = '{"tier":"sol","resolvedModel":"gpt-6.2-sol"}'


def _promote_with_resolver_output(tmp_path, out, tiers="sol"):
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    shutil.copyfile(PROMOTER, copy_dir / PROMOTER.name)
    (copy_dir / "resolve-codex-tier.py").write_text("import sys\nsys.stdout.write(%r)\n" % out, encoding="utf-8")
    return _promote(tmp_path, "deny", model=None, promoter=copy_dir / PROMOTER.name, extra_args=["-Tiers", tiers])


@pytest.mark.parametrize("out", [
    # A1: a member given twice, in a tier row or at the root (the first string or array won, the last ok won)
    '{"ok":true,"tiers":[{"tier":"sol","resolvedModel":"gpt-6.2-sol","resolvedModel":null}],"fetchedAt":"%s"}' % _NOW_STAMP,
    '{"ok":true,"tiers":[%s],"tiers":null,"fetchedAt":"%s"}' % (_R3_SOL_ROW, _NOW_STAMP),
    '{"ok":true,"tiers":[%s],"fetchedAt":"%s","fetchedAt":false}' % (_R3_SOL_ROW, _NOW_STAMP),
    '{"ok":false,"ok":true,"tiers":[%s],"fetchedAt":"%s"}' % (_R3_SOL_ROW, _NOW_STAMP),
    # A2: a culture comparison ignores U+00AD: an unrequested 'so<SHY>l' row, a 'fetched<SHY>At' member
    '{"ok":true,"tiers":[%s,{"tier":"so\\u00adl","resolvedModel":"gpt-6.2-so\\u00adl"}],"fetchedAt":"%s"}' % (_R3_SOL_ROW, _NOW_STAMP),
    '{"ok":true,"tiers":[%s],"fetched\\u00adAt":"%s"}' % (_R3_SOL_ROW, _NOW_STAMP),
    # an unknown member in a tier row
    '{"ok":true,"tiers":[{"tier":"sol","resolvedModel":"gpt-6.2-sol","model":"gpt-5-sol"}],"fetchedAt":"%s"}' % _NOW_STAMP,
    # A3: a stamp the resolver can never emit, a non-string writer version
    '{"ok":true,"tiers":[%s],"fetchedAt":"yesterday"}' % _R3_SOL_ROW,
    # r5 (r4 pass A9): a well-formed stamp the resolver itself refuses as stale (or as too far ahead)
    '{"ok":true,"tiers":[%s],"fetchedAt":"1900-01-01T00:00:00Z"}' % _R3_SOL_ROW,
    '{"ok":true,"tiers":[%s],"fetchedAt":"9999-01-01T00:00:00Z"}' % _R3_SOL_ROW,
    '{"ok":true,"tiers":[%s],"fetchedAt":"%s\\n"}' % (_R3_SOL_ROW, _NOW_STAMP),
    '{"ok":true,"tiers":[%s],"fetchedAt":"%s","clientVersion":true}' % (_R3_SOL_ROW, _NOW_STAMP),
    # r4 pass A5: 'cache' is emitted only on failure; a success result carrying it (here an object) is refused
    '{"ok":true,"tiers":[%s],"fetchedAt":"%s","cache":{"path":"other.json"}}' % (_R3_SOL_ROW, _NOW_STAMP)])
def test_codex_pin_promoter_refuses_an_ambiguous_or_untyped_resolver_result(tmp_path, out):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A1-A3): the promoter reads the resolver result strictly --
    # every object's member names known and unique (ordinal), ok JSON true, each tier row a requested tier by
    # ordinal identity, fetchedAt RFC 3339 text, clientVersion a string or null -- before any exec probe.
    code, log, ev, step, pin, _ = _promote_with_resolver_output(tmp_path, out)
    assert code == 18, log
    assert step["resolve-tiers"]["outcome"].startswith("FAILED"), step["resolve-tiers"]
    assert not any(n.startswith("exec-probe:") for n in step) and not pin.exists()


def test_codex_pin_promoter_accepts_the_resolvers_own_result_shape(tmp_path):
    # r3 control for the strict reader above: the exact shape resolve-codex-tier.py --tiers prints.
    out = '{"ok":true,"tiers":[%s],"fetchedAt":"%s","clientVersion":null}' % (_R3_SOL_ROW, _NOW_STAMP)
    code, log, ev, step, pin, _ = _promote_with_resolver_output(tmp_path, out)
    assert code == 0, log
    written = json.loads(pin.read_text(encoding="utf-8"))
    assert written["probedModels"] == ["gpt-6.2-sol"] and written["modelsFetchedAt"] == _NOW_STAMP, written


_BOUNDED_HARNESS = r'''param([string]$Promoter, [string]$Py, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
$remainingFn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Get-RemainingMs' }, $true)
. ([scriptblock]::Create($remainingFn.Extent.Text))
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Invoke-Bounded' }, $true)
. ([scriptblock]::Create($fn.Extent.Text))
$CLEANUP_BUDGET_SEC = 10
function Add-Step { }
function Stop-Promotion([int]$Code, [string]$Why) { throw "Stop-Promotion $Code $Why" }
# The child reads nothing for 4 s, so writing 4 MB to its stdin holds the caller for ~4 s after
# Process.Start; then it reads everything and exits 0 at once.
$run = Invoke-Bounded -Step 'slow-reader' -Exe $Py -ArgList @('-c', 'import sys,time; time.sleep(4); sys.stdin.buffer.read()') `
    -Cwd (Split-Path -Parent $Out) -TimeoutSec 1 -StdIn ('x' * 4MB)
[System.IO.File]::WriteAllText($Out, ([ordered]@{ exit = $run.exit; timedOut = $run.timedOut; seconds = $run.seconds } | ConvertTo-Json -Compress))
'''


def test_codex_pin_promoter_bounded_step_counts_the_time_spent_before_the_exit_wait(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A4): Invoke-Bounded started a fresh TimeoutSec wait after
    # Process.Start and the stdin write, so a child that finished past the deadline was accepted as exit 0.
    # The deadline now counts from before Process.Start: an overrun is timedOut with no exit code.
    harness = tmp_path / "bounded-harness.ps1"; harness.write_text(_BOUNDED_HARNESS, encoding="utf-8")
    out = tmp_path / "bounded.json"
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER),
                        "-Py", sys.executable, "-Out", str(out)], capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, (r.stdout, r.stderr)
    run = json.loads(out.read_text(encoding="utf-8"))
    # r4: the stdin write is itself under the deadline now (test_..._bounds_the_stdin_write_itself), so the
    # step ends near its 1 s deadline instead of after the ~4 s blocked write; it is still never a late exit 0.
    assert run["seconds"] < 4, run
    assert run["timedOut"] is True and run["exit"] is None, run


_BOUNDED_STDIN_HARNESS = r'''param([string]$Promoter, [string]$Py, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
$remainingFn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Get-RemainingMs' }, $true)
. ([scriptblock]::Create($remainingFn.Extent.Text))
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Invoke-Bounded' }, $true)
. ([scriptblock]::Create($fn.Extent.Text))
$CLEANUP_BUDGET_SEC = 10
function Add-Step { }
function Stop-Promotion([int]$Code, [string]$Why) { throw "Stop-Promotion $Code $Why" }
# The child NEVER reads its stdin and stays alive 30 s, so a 4 MB stdin write can only end by the deadline.
$run = Invoke-Bounded -Step 'never-reads' -Exe $Py -ArgList @('-c', 'import time; time.sleep(30)') `
    -Cwd (Split-Path -Parent $Out) -TimeoutSec 2 -StdIn ('x' * 4MB)
[System.IO.File]::WriteAllText($Out, ([ordered]@{ exit = $run.exit; timedOut = $run.timedOut; seconds = $run.seconds } | ConvertTo-Json -Compress))
'''


def test_codex_pin_promoter_bounded_step_bounds_the_stdin_write_itself(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r4 (r2b pass 3 A11 sibling Promote-CodexPin.ps1:136, A10 note): the stdin
    # write ran BEFORE any deadline applied, so a child that never read its stdin held the promoter until it
    # exited (then the write threw). The write now shares the step's one deadline: timedOut, no exit code.
    harness = tmp_path / "bounded-stdin-harness.ps1"; harness.write_text(_BOUNDED_STDIN_HARNESS, encoding="utf-8")
    out = tmp_path / "bounded-stdin.json"
    started = time.monotonic()
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER),
                        "-Py", sys.executable, "-Out", str(out)], capture_output=True, text=True, timeout=120)
    elapsed = time.monotonic() - started
    assert r.returncode == 0, (r.stdout, r.stderr)
    run = json.loads(out.read_text(encoding="utf-8"))
    assert run["timedOut"] is True and run["exit"] is None, run
    assert run["seconds"] < 8, run
    assert elapsed < 25, elapsed


_BOUNDED_DRAIN_HARNESS = r'''param([string]$Promoter, [string]$Py, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
$remainingFn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Get-RemainingMs' }, $true)
. ([scriptblock]::Create($remainingFn.Extent.Text))
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Invoke-Bounded' }, $true)
. ([scriptblock]::Create($fn.Extent.Text))
$CLEANUP_BUDGET_SEC = 10
function Add-Step { }
function Stop-Promotion([int]$Code, [string]$Why) { throw "Stop-Promotion $Code $Why" }
# The child prints its answer and exits 0 at once, but a grandchild it started holds its stdout and stderr
# open for 6 s, past the step's 2 s deadline (and inside the 10 s cleanup budget).
$child = 'import subprocess, sys; subprocess.Popen([sys.executable, "-c", "import time; time.sleep(6)"], stdout=sys.stdout, stderr=sys.stderr, close_fds=False); sys.stdout.write("answer"); sys.stdout.flush()'
$run = Invoke-Bounded -Step 'held-pipes' -Exe $Py -ArgList @('-c', $child) -Cwd (Split-Path -Parent $Out) -TimeoutSec 2
[System.IO.File]::WriteAllText($Out, ([ordered]@{ exit = $run.exit; timedOut = $run.timedOut; seconds = $run.seconds; out = $run.out } | ConvertTo-Json -Compress))
'''


def test_codex_pin_promoter_bounded_step_drains_its_output_inside_the_one_deadline(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r5 (r4 pass A1, Promote-CodexPin.ps1:175): after a child exited in time, the
    # stream drain got a FRESH 10 s cleanup budget, so output a grandchild held open past the step deadline was
    # accepted as an in-time exit 0. The drain now gets only what is left of the one deadline: a result that
    # completes after it is timedOut with no exit code.
    harness = tmp_path / "bounded-drain-harness.ps1"; harness.write_text(_BOUNDED_DRAIN_HARNESS, encoding="utf-8")
    out = tmp_path / "bounded-drain.json"
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER),
                        "-Py", sys.executable, "-Out", str(out)], capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, (r.stdout, r.stderr)
    run = json.loads(out.read_text(encoding="utf-8"))
    assert run["timedOut"] is True and run["exit"] is None, run


@pytest.mark.parametrize("tiers", ["SOL", "a" * 33, "sol,lu na", ",".join("t%d" % i for i in range(33))])
def test_codex_pin_promoter_refuses_a_tier_list_outside_the_resolver_grammar(tmp_path, tiers):
    # r2b pass 2 A2: the tiers travel as ONE --tiers argument, so the list is bounded (at most 32 names
    # of [a-z0-9]{1,32}) and refused as a typed exit 18 before any resolver launch, never left to a
    # Process.Start throw on an over-long command line.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-Tiers", tiers])
    assert code == 18, log
    assert step["model"]["outcome"].startswith("FAILED: bad -Tiers"), step["model"]
    assert "resolve-tiers" not in step and not pin.exists()


def test_codex_pin_promoter_refuses_a_relative_models_cache_typed(tmp_path):
    # r2 pass A3 opened a relative -ModelsCache from -WorkDir. r10 (hub ruling on r9 pass 4 A2): a relative cache path
    # is refused, exit 2, before anything is read or written; neither the caller's nor the work dir's file is read.
    caller = tmp_path / "caller"; caller.mkdir()
    write_codex_models_cache(caller / "models.json", ("gpt-6.1-sol", "gpt-6-luna", "gpt-6-astra"))
    work_cache = tmp_path / "work-cache.json"
    write_codex_models_cache(work_cache, ("gpt-6.2-sol", "gpt-6-luna", "gpt-6.2-astra"))
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", "models.json"],
                                           cwd=str(caller), work_files={"models.json": work_cache.read_text(encoding="utf-8")},
                                           read_evidence=False)
    assert code == 2 and "-ModelsCache 'models.json' cannot be resolved as a plain drive-rooted file-system path" in log, log
    assert not pin.exists() and not (tmp_path / "evidence").exists()


def test_codex_pin_promoter_passes_an_absolute_models_cache_whose_leaf_starts_with_a_dash(tmp_path):
    # r5 pass 2 A5: '--cache', '-models.json' as two arguments made argparse read the file name as an option
    # (exit 2, no JSON), so the promoter refused exit 18. The path travels as one '--cache=<path>' argument. r10: a
    # relative '-models.json' is refused (see above), so the row passes the absolute path of a '-models.json' leaf.
    work_cache = tmp_path / "work-cache.json"
    write_codex_models_cache(work_cache, ("gpt-6.2-sol", "gpt-6-luna", "gpt-6.2-astra"))
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None,
                                           extra_args=["-ModelsCache:" + str(tmp_path / "work" / "-models.json")],
                                           work_files={"-models.json": work_cache.read_text(encoding="utf-8")})
    assert code == 0, log
    assert json.loads(pin.read_text(encoding="utf-8"))["probedModels"] == ["gpt-6.2-sol", "gpt-6-luna", "gpt-6.2-astra"]
    shutil.rmtree(tmp_path / "pin-root"); shutil.rmtree(tmp_path / "work"); shutil.rmtree(tmp_path / "evidence")
    (tmp_path / "codex-pin.json").unlink()
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache:-models.json"],
                                           work_files={"-models.json": work_cache.read_text(encoding="utf-8")}, read_evidence=False)
    assert code == 2 and "plain drive-rooted" in log, log


def _r10_a2_spellings(target):
    t = str(target)
    return {
        "provider": "FileSystem::" + t,
        "provider-long": "Microsoft.PowerShell.Core\\FileSystem::" + t,
        "verbatim": "\\\\?\\" + t,
        "device": "\\\\.\\" + t,
        "unc": "\\\\localhost\\" + t[0] + "$" + t[2:],
        "drive-relative": t[:2] + t[3:],
        "relative": target.name,
        "stream": t + ":ads",
        # r10 pass 5 A8: Windows file-name reserved characters, wildcards first.
        "wildcard-q": t[:-2] + "?" + t[-1:],
        "wildcard-star": t[:-2] + "*" + t[-1:],
        "pipe": t[:-2] + "|" + t[-1:],
    }


@pytest.mark.parametrize("which", ["evidence", "pin", "cache", "pin-root"])
@pytest.mark.parametrize("spelling", ["provider", "provider-long", "verbatim", "device", "unc", "drive-relative", "relative", "stream",
                                      "wildcard-q", "wildcard-star", "pipe"])
def test_r10_a2_a_path_that_is_not_plain_drive_rooted_is_refused_before_anything_is_read_or_written(tmp_path, which, spelling):
    # r9 pass 4 A2, its input: -EvidenceDir 'FileSystem::C:\...\evidence' passed the path checks and the evidence went
    # through the provider spelling (the guard write at Promote-CodexPin.ps1:355 used it; the directory was created
    # before any refusal). Every path the promoter writes through or hands to the resolver is now checked as TEXT first:
    # a provider-qualified, verbatim, device, UNC, relative, drive-relative or stream spelling is exit 2 and nothing is
    # created, read or probed.
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6.2-sol", "gpt-6-luna", "gpt-6.2-astra"))
    ev_real = tmp_path / "evidence"; pin_real = tmp_path / "codex-pin.json"
    kwargs = dict(model=None, read_evidence=False, extra_args=["-ModelsCache", str(cache)])
    if which == "evidence":
        kwargs["evidence_arg"] = _r10_a2_spellings(ev_real)[spelling]; flag = "-EvidenceDir"
    elif which == "pin":
        kwargs["pin_file"] = _r10_a2_spellings(pin_real)[spelling]; flag = "-PinFile"
    elif which == "cache":
        kwargs["extra_args"] = ["-ModelsCache", _r10_a2_spellings(cache)[spelling]]; flag = "-ModelsCache"
    else:
        flag = "-PinRoot"
    if which == "pin-root":
        # _promote passes its own -PinRoot first; a second one is a PowerShell binding error, so this row runs the
        # promoter with the spelling in place of the fixture's root.
        cmd = [PWSH, "-NoProfile", "-NonInteractive", "-File", str(PROMOTER), "-Version", PIN_VERSION,
               "-PinRoot", _r10_a2_spellings(tmp_path / "pin-root")[spelling], "-PinFile", str(pin_real),
               "-WorkDir", str(tmp_path), "-EvidenceDir", str(ev_real), "-ModelsCache", str(cache)]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        code, log = r.returncode, r.stdout + r.stderr
    else:
        code, log, _ev, _step, _pin, _ = _promote(tmp_path, "deny", **kwargs)
    assert code == 2, log
    assert f"[promote-codex-pin] REFUSED exit 2 -- {flag} '" in log and "cannot be resolved as a plain drive-rooted file-system path" in log, log
    assert "[promote-codex-pin] install" not in log and "[promote-codex-pin] version" not in log, log
    assert not ev_real.exists(), "the evidence dir was created before the refusal"
    assert not pin_real.exists(), "a pin was written"


def test_r10_a2_control_a_plain_drive_rooted_spelling_with_forward_slashes_still_promotes(tmp_path):
    # Control: the gate refuses spellings, not ordinary paths. A drive-rooted path written with '/' is plain.
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6.2-sol", "gpt-6-luna", "gpt-6.2-astra"))
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)],
                                           evidence_arg=str(tmp_path / "evidence").replace("\\", "/"))
    assert code == 0, log
    assert json.loads(pin.read_text(encoding="utf-8"))["version"] == PIN_VERSION


def test_codex_pin_promoter_claimed_evidence_is_never_an_empty_receipt(tmp_path):
    # r5 pass 2 A6: the CreateNew claim published an EMPTY promotion.json, so a run that died before its first
    # evidence write (an untyped throw) left an empty public receipt. The claim now writes the run's evidence.
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    text = PROMOTER.read_text(encoding="utf-8")
    needle = "$evidence.evidenceDir = $EvidenceDir"
    assert text.count(needle) == 1
    (copy_dir / PROMOTER.name).write_text(text.replace(needle, needle + "; throw 'fixture: died after the claim'"), encoding="utf-8")
    shutil.copyfile(ROOT / "tools" / "coordination" / "resolve-codex-tier.py", copy_dir / "resolve-codex-tier.py")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy_dir / PROMOTER.name, read_evidence=False)
    assert code != 0, log
    claimed = json.loads((tmp_path / "evidence" / "promotion.json").read_text(encoding="utf-8"))
    assert claimed["schema"] == "mlv-app/codex-pin-promotion/v1" and claimed["result"].startswith("STARTED"), claimed


def test_codex_pin_promoter_tier_refusal_leaves_a_pin_in_the_evidence_dir_untouched(tmp_path):
    # r2 pass A4: r2 force-copied the catalogue to <EvidenceDir>\models-cache.snapshot.json before any
    # tier resolved, so a -PinFile of that name was overwritten by catalogue JSON on an exit-18 refusal.
    # r4 (r2b pass 3 A7): a -PinFile anywhere inside -EvidenceDir is now refused as a bad argument (exit 2)
    # before anything is written there, so the old pin is untouched and no tier is even resolved.
    ev_dir = tmp_path / "evidence"; ev_dir.mkdir()
    pin_file = ev_dir / "models-cache.snapshot.json"
    old_pin = '{"version":"0.160.1","windowsSandbox":"elevated","probedModels":["gpt-6.1-sol"]}'
    pin_file.write_text(old_pin, encoding="utf-8")
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6.2-sol", "gpt-6-luna"))   # no astra
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)],
                                           pin_file=pin_file, read_evidence=False)
    assert code == 2, log
    assert "inside -EvidenceDir" in log, log
    assert pin_file.read_text(encoding="utf-8") == old_pin


def test_codex_pin_promoter_refuses_a_stamp_that_is_not_unicode_text(tmp_path):
    # r2 pass A6: a lone UTF-16 surrogate as the date/time separator. Python's json accepts it and the
    # resolver used to answer ok:true; System.Text.Json then threw outside the typed exit-18 path.
    # The resolver now refuses it as cache-malformed, so both consumers fail typed.
    stamp = time.strftime("%Y-%m-%d\x00%H:%M:%SZ", time.gmtime()).replace("\x00", "\ud800")
    cache = tmp_path / "promoter-models-cache.json"
    write_codex_models_cache(cache, ("gpt-6-sol", "gpt-6-luna", "gpt-6-astra"), fetched_at=stamp)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)])
    assert code == 18, log
    assert step["model-sol"]["outcome"].startswith("FAILED: cache-malformed:no-parseable-fetched_at"), step["model-sol"]
    assert not pin.exists()


def test_codex_pin_promoter_probes_one_model_once_when_two_tiers_resolve_to_it(tmp_path):
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6-sol", "gpt-6-luna"))
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None,
                                           extra_args=["-ModelsCache", str(cache), "-Tiers", "sol,sol,luna"])
    assert code == 0, log
    written = json.loads(pin.read_text(encoding="utf-8"))
    assert written["probedModels"] == ["gpt-6-sol", "gpt-6-luna"], written
    assert len([n for n in step if n.startswith("exec-probe:")]) == 2


def test_codex_pin_promoter_refuses_the_whole_pin_when_one_tier_model_cannot_exec(tmp_path):
    # The pinned CLI runs luna but silently cannot run the newer sol: promotion stops at exit 14
    # naming the model, and NO pin is written -- a partial pin must never claim the other tiers.
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6.1-sol", "gpt-6-luna", "gpt-6-astra"))
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", {"MLV_FAKE_CODEX_BLIND_MODEL": "gpt-6.1-sol"}, model=None,
                                           extra_args=["-ModelsCache", str(cache)])
    assert code == 14, log
    assert step["exec-probe:gpt-6.1-sol"]["outcome"] == "FAILED: EXEC_BLIND", step["exec-probe:gpt-6.1-sol"]
    assert "gpt-6.1-sol" in ev["result"] and "no pin written" in ev["result"], ev["result"]
    assert "exec-probe:gpt-6-luna" not in step, "promotion stops at the first model that cannot exec"
    assert not pin.exists()


def test_codex_pin_promoter_refuses_when_a_tier_does_not_resolve(tmp_path):
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6-sol", "gpt-6-luna"))   # no astra at all
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)])
    assert code == 18, log
    assert step["model-astra"]["outcome"] == "FAILED: no-tier-match:astra", step["model-astra"]
    assert not any(n.startswith("exec-probe:") for n in step), "no token is spent before every tier resolves"
    assert not pin.exists()


def test_codex_pin_promoter_refuses_when_the_models_cache_is_stale(tmp_path):
    cache = tmp_path / "promoter-models-cache.json"
    write_codex_models_cache(cache, ("gpt-6-sol", "gpt-6-luna", "gpt-6-astra"), fetched_at="2020-01-01T00:00:00.000000000Z")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, extra_args=["-ModelsCache", str(cache)])
    assert code == 18, log
    assert step["model-sol"]["outcome"].startswith("FAILED: cache-stale:"), step["model-sol"]
    assert not pin.exists()


def test_codex_pin_promoter_child_holding_the_pipes_after_timeout_fails_within_budget(tmp_path):
    # CODEX-PIN-PROMOTION-BOUNDS-1: after the write probe times out, Kill(true) cannot reach a
    # grandchild that escaped the tree and holds the stdout/stderr pipes. The drain must give up
    # within the cleanup budget (10 s) with a named reason, never hang.
    code, log, ev, step, pin, elapsed = _promote(tmp_path, "orphan-hang", probe_timeout=8, timeout=90)
    assert code == 20, log
    wp = step["write-probe"]
    assert wp["outcome"] == "FAILED: cleanup stream-drain-expired", wp
    assert wp["cleanupFailure"] == "stream-drain-expired" and wp["timedOut"] is True
    assert "stream-drain-expired" in ev["result"] and not pin.exists()
    assert elapsed < 60, elapsed


_R4_OLD_PIN = '{"version":"0.160.1","windowsSandbox":"elevated","probedModels":["gpt-6.1-sol"]}'


@pytest.mark.parametrize("leaf", ["promotion.json", "exec-probe.fake-model.stdout.txt", "write-probe/codex-pin.json"])
def test_codex_pin_promoter_refuses_a_pin_file_inside_the_evidence_dir(tmp_path, leaf):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r4 (r2b pass 3 A7): the evidence dir is the promoter's own scratch -- it
    # writes promotion.json, the probe transcripts and the write-probe dirs there -- so a -PinFile inside it
    # was overwritten by evidence (exit 0 with promotion.json, the pin itself lost). It is refused, exit 2,
    # before any step runs or anything is written there.
    ev_dir = tmp_path / "evidence"; pin_file = ev_dir / leaf
    pin_file.parent.mkdir(parents=True); pin_file.write_text(_R4_OLD_PIN, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=pin_file, read_evidence=False)
    assert code == 2, log
    assert "inside -EvidenceDir" in log, log
    assert pin_file.read_text(encoding="utf-8") == _R4_OLD_PIN
    assert "[promote-codex-pin] install" not in log and "[promote-codex-pin] version" not in log, log


def test_codex_pin_promoter_refuses_a_pin_file_reached_through_a_junction_to_the_evidence_dir(tmp_path):
    # r4 pass A2: the r4 containment check compared path STRINGS, so a junction spelling of the evidence dir
    # (alias -> evidence) passed and the evidence overwrote the pin. Containment is now physical: a marker
    # created in the evidence dir must not be visible from the pin's directory or any of its ancestors.
    ev_dir = tmp_path / "evidence"; ev_dir.mkdir(); alias = tmp_path / "alias"
    mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(alias), str(ev_dir)], capture_output=True, text=True)
    assert mk.returncode == 0, (mk.stdout, mk.stderr)
    pin_file = alias / "promotion.json"; pin_file.write_text(_R4_OLD_PIN, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=pin_file, read_evidence=False)
    assert code == 2, log
    assert "inside -EvidenceDir" in log, log
    assert (ev_dir / "promotion.json").read_text(encoding="utf-8") == _R4_OLD_PIN
    assert not [p.name for p in ev_dir.iterdir() if p.name.startswith(".pin-guard-")], "the marker is removed"


@pytest.mark.parametrize("shape", ["junction-to-subdir", "junction-chain-to-subdir", "plain-subdir-of-a-junction"])
def test_codex_pin_promoter_refuses_a_pin_file_physically_below_the_evidence_dir(tmp_path, shape):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r9 (r8 pass A2, Promote-CodexPin.ps1:357): the marker is visible from the pin's
    # ANCESTORS, so an alias -> <evidence>\sub junction (whose own ancestors never include the evidence dir) put
    # the pin physically inside the evidence scratch and promotion exited 0. The pin's directory is now resolved
    # physically (every junction on the way followed) and refused, exit 2, before any probe runs.
    ev_dir = tmp_path / "evidence"; sub = ev_dir / "sub"; sub.mkdir(parents=True)
    alias = tmp_path / "alias"
    def junction(link, target):
        mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True, text=True)
        assert mk.returncode == 0, (mk.stdout, mk.stderr)
    junction(alias, sub)
    if shape == "junction-chain-to-subdir":
        outer = tmp_path / "outer"; junction(outer, alias); pin_dir = outer
    elif shape == "plain-subdir-of-a-junction":
        (sub / "deeper").mkdir(); pin_dir = alias / "deeper"
    else:
        pin_dir = alias
    pin_file = pin_dir / "codex-pin.json"; pin_file.write_text(_R4_OLD_PIN, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=pin_file, read_evidence=False)
    assert code == 2, log
    assert "inside -EvidenceDir" in log, log
    assert pin_file.read_text(encoding="utf-8") == _R4_OLD_PIN
    assert "[promote-codex-pin] install" not in log and "[promote-codex-pin] version" not in log, log
    assert not [p.name for p in ev_dir.iterdir() if p.name.startswith(".pin-guard-")], "the marker is removed"


def test_codex_pin_promoter_decides_a_differently_cased_pin_spelling_by_the_file_system_not_a_string_compare(tmp_path):
    # r9 (r9 re-pass A1, Promote-CodexPin.ps1:342): the lexical containment check compared OrdinalIgnoreCase, which
    # equates the distinct siblings evidence and Evidence of a case-sensitive directory. Only an exact-case prefix is
    # refused lexically now; a differently cased spelling reaches the file-system marker, which applies the file
    # system's own case rules (here, case-insensitive NTFS: the same directory, so still refused, but BY THE MARKER).
    # r15 (CI run 50538408477): r14 fix iteration 1 (8b989104e, r14 pass A3) moved that file-system decision before anything is created:
    # the pre-creation case rule reads the directory's own FileCaseSensitiveInfo flag, so the refusal is still the file system's, now
    # with its message. The exact-case text check (a string compare) must not be what refused it, and no probe may run.
    ev_dir = tmp_path / "evidence"; ev_dir.mkdir()
    pin_file = Path(str(ev_dir).upper()) / "codex-pin.json"
    pin_file.write_text(_R4_OLD_PIN, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=pin_file, read_evidence=False)
    assert code == 2, log
    assert "under this file system's case rules, inside -EvidenceDir" in log and "nothing created" in log, log
    assert "[promote-codex-pin] install" not in log and "[promote-codex-pin] version" not in log, log
    assert pin_file.read_text(encoding="utf-8") == _R4_OLD_PIN
    assert [p.name for p in ev_dir.iterdir()] == ["codex-pin.json"], "an argument refusal writes nothing beside the pin"


def test_codex_pin_promoter_accepts_a_pin_file_beside_the_evidence_dir_through_a_junction(tmp_path):
    # Control for the physical check: a junction to a directory that is NOT under the evidence dir still promotes.
    ev_dir = tmp_path / "evidence"; ev_dir.mkdir()
    real = tmp_path / "pin-home"; real.mkdir(); alias = tmp_path / "alias"
    mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(alias), str(real)], capture_output=True, text=True)
    assert mk.returncode == 0, (mk.stdout, mk.stderr)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=alias / "codex-pin.json")
    assert code == 0, log
    assert (real / "codex-pin.json").exists()


def test_codex_pin_promoter_claim_is_never_a_zero_byte_promotion_json_when_the_run_dies_mid_claim(tmp_path):
    # r9 (r8 pass A3, Promote-CodexPin.ps1:374): the claim opened promotion.json with CreateNew and wrote after
    # that, so a run killed between the open and the first write left a zero-byte public promotion.json and a
    # retry on the same evidence dir was refused (exit 16). The STARTED evidence is now published whole: written
    # to a temp name and moved without overwrite. The process is ended at the first statement of the claim.
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    text = PROMOTER.read_text(encoding="utf-8")
    needle = "$claimBytes = "
    assert text.count(needle) == 1, "the claim changed shape; update this seam"
    (copy_dir / PROMOTER.name).write_text(text.replace(needle, "[System.Environment]::Exit(77); " + needle), encoding="utf-8")
    shutil.copyfile(ROOT / "tools" / "coordination" / "resolve-codex-tier.py", copy_dir / "resolve-codex-tier.py")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy_dir / PROMOTER.name, read_evidence=False)
    assert code == 77, log
    claimed = tmp_path / "evidence" / "promotion.json"
    assert not claimed.exists() or claimed.stat().st_size > 0, "a killed claim left a zero-byte promotion.json"
    # the same evidence dir is usable again by the next run
    shutil.rmtree(tmp_path / "pin-root"); shutil.rmtree(tmp_path / "work")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny")
    assert code == 0, log
    assert ev["result"].startswith("PROMOTED"), ev["result"]


def test_codex_pin_promoter_claim_killed_after_the_temp_is_written_leaves_the_name_free(tmp_path):
    # r9 (r8 pass A3): the other window, after the temp holds the STARTED evidence and before the move that
    # publishes it. promotion.json does not exist yet, so the retry claims it.
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    text = PROMOTER.read_text(encoding="utf-8")
    needle = "[System.IO.File]::Move($claimTemp, $claimPath, $false)"
    assert text.count(needle) == 1, "the claim changed shape; update this seam"
    (copy_dir / PROMOTER.name).write_text(text.replace(needle, "[System.Environment]::Exit(77); " + needle), encoding="utf-8")
    shutil.copyfile(ROOT / "tools" / "coordination" / "resolve-codex-tier.py", copy_dir / "resolve-codex-tier.py")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy_dir / PROMOTER.name, read_evidence=False)
    assert code == 77, log
    assert not (tmp_path / "evidence" / "promotion.json").exists()
    shutil.rmtree(tmp_path / "pin-root"); shutil.rmtree(tmp_path / "work")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny")
    assert code == 0, log


def test_codex_pin_promoter_refuses_when_its_evidence_cannot_be_written(tmp_path):
    # r4 (r2b pass 3 A8): an evidence write failure only printed a line and the promotion still exited 0 with
    # a pin whose promotionEvidence named a file that was never written. The evidence is now written BEFORE
    # the pin is published; a failure is exit 16 and no pin is written. (A directory named promotion.json
    # makes every write of that file fail, like a file another process holds with FileShare.None.)
    ev_dir = tmp_path / "evidence"; (ev_dir / "promotion.json").mkdir(parents=True)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", read_evidence=False)
    assert code == 16, log
    assert "evidence write failed" in log, log
    assert not pin.exists(), "no pin may be published without its evidence"
    assert not list(tmp_path.glob("codex-pin.json.tmp*")), "the staged pin is removed"


_PIN_MOVE = "[System.IO.File]::Move($tmp, $PinFile, $true)"
# Opens promotion.json for read with read sharing only, as a reader of the evidence would, so every later
# write of that file fails until the promoter exits.
_HOLD_EVIDENCE = ("$script:heldEvidence = [System.IO.File]::Open((Join-Path $evidence.evidenceDir 'promotion.json'), "
                  "[System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read)")


def _promoter_copy_with(tmp_path, replacement):
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    text = PROMOTER.read_text(encoding="utf-8")
    assert text.count(_PIN_MOVE) == 1, "the pin publication changed shape; update this seam"
    (copy_dir / PROMOTER.name).write_text(text.replace(_PIN_MOVE, replacement), encoding="utf-8")
    shutil.copyfile(ROOT / "tools" / "coordination" / "resolve-codex-tier.py", copy_dir / "resolve-codex-tier.py")
    return copy_dir / PROMOTER.name


def test_codex_pin_promoter_evidence_never_says_promoted_for_a_pin_it_did_not_publish(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r5 (r4 pass A3, Promote-CodexPin.ps1:604/:229): the evidence was written as
    # PROMOTED / exitCode 0 BEFORE the move. When the move then failed and a reader held promotion.json, the
    # REFUSED rewrite failed silently, so durable PROMOTED evidence stood beside exit 16 and the old pin. The
    # pre-publication write now says PUBLISHING with no exit code, and a refusal whose rewrite fails says so.
    old_pin = tmp_path / "codex-pin.json"; old_pin.write_text('{"version":"old"}', encoding="utf-8")
    promoter = _promoter_copy_with(tmp_path, _HOLD_EVIDENCE + "; throw 'fixture: the pin destination is locked'")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=old_pin, promoter=promoter)
    assert code == 16, log
    assert pin.read_text(encoding="utf-8") == '{"version":"old"}', "the old pin is untouched"
    assert "PROMOTED" not in (ev["result"] or "") and ev["exitCode"] != 0, (ev["result"], ev["exitCode"])
    assert ev["result"].startswith("PUBLISHING") and ev["exitCode"] is None, (ev["result"], ev["exitCode"])
    assert "evidence rewrite failed" in log, log


def test_codex_pin_promoter_refuses_when_its_final_evidence_cannot_be_written(tmp_path):
    # r5 (r4 pass A3 fix plan): after a successful move the evidence is rewritten as PROMOTED / exitCode 0; when
    # that final rewrite fails the run is exit 16 naming the published pin, never a silent exit 0 whose
    # evidence still says PUBLISHING.
    promoter = _promoter_copy_with(tmp_path, _PIN_MOVE + "; " + _HOLD_EVIDENCE)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=promoter)
    assert code == 16, log
    assert pin.exists(), "the pin was published before the final rewrite"
    assert ev["result"].startswith("PUBLISHING") and ev["exitCode"] is None, (ev["result"], ev["exitCode"])
    assert "final evidence write failed" in log and str(pin) in log, log
    assert "the pin IS published at" in log, "r20: read again after the failed write, and still this run's pin"


def test_codex_pin_promoter_refuses_an_evidence_dir_that_already_holds_a_promotion(tmp_path):
    # r5 (r4 pass A1): two promotions sharing an evidence dir (the same UTC second, or one -EvidenceDir): the later
    # one's PUBLISHING write replaced the evidence a completed promotion's published pin names. promotion.json is
    # now claimed for one run (CreateNew): a dir that already holds one is refused, exit 16, that file untouched.
    ev_dir = tmp_path / "evidence"; ev_dir.mkdir()
    earlier = ev_dir / "promotion.json"; earlier.write_text('{"result":"PROMOTED by an earlier run"}', encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", read_evidence=False)
    assert code == 16, log
    assert "cannot claim" in log, log
    assert earlier.read_text(encoding="utf-8") == '{"result":"PROMOTED by an earlier run"}'
    assert not pin.exists()


def test_codex_pin_promoter_never_writes_evidence_through_a_link_to_the_pin(tmp_path):
    # r5 (r4 pass A2): evidence\promotion.json as an NTFS hard link to the live pin passed the containment checks
    # (the two directories differ), and the PUBLISHING write truncated the shared file, replacing the active pin
    # with a promotion receipt before the move. Such a name is refused at the claim; the pin is untouched.
    old_pin = tmp_path / "codex-pin.json"; old_pin.write_text('{"version":"old"}', encoding="utf-8")
    ev_dir = tmp_path / "evidence"; ev_dir.mkdir()
    os.link(old_pin, ev_dir / "promotion.json")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=old_pin, read_evidence=False)
    assert code == 16, log
    assert old_pin.read_text(encoding="utf-8") == '{"version":"old"}'


def test_codex_pin_promoter_refuses_a_sandbox_spelling_the_launcher_refuses(tmp_path):
    # r5 (r4 pass A10): ValidateSet compares by culture and ignores U+00AD, so 'elev<SHY>ated' bound, was probed
    # and stored in the pin, which Invoke-Lane then refuses ordinally. The promoter refuses it, exit 2, first.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", sandbox="elev­ated", read_evidence=False)
    assert code == 2, log
    assert "-WindowsSandbox must be exactly" in log, log
    assert not pin.exists()


def test_codex_pin_promoter_success_evidence_says_promoted_after_publication(tmp_path):
    # r5 control for the two tests above: an unobstructed promotion ends with PROMOTED / exitCode 0 on disk.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny")
    assert code == 0, log
    assert ev["result"].startswith("PROMOTED") and ev["exitCode"] == 0, (ev["result"], ev["exitCode"])
    assert pin.exists()


@pytest.mark.parametrize("exec_exit,cls", [("77", "EXEC_TIMED_OUT"), ("3", "EXEC_EXIT_NONZERO")])
def test_codex_pin_promoter_refuses_an_exec_probe_that_did_not_finish_cleanly(tmp_path, exec_exit, cls):
    # r4 (r2b pass 3 A9): the exec probe was classified from its transcript alone, so a CLI that printed a
    # genuine ' succeeded in 1ms:' status line and then hung until -ExecTimeoutSec (or exited non-zero) was
    # EXEC_OK and the pin was written. A probe must also end on its own with exit 0.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", {"MLV_FAKE_CODEX_EXEC_EXIT": exec_exit},
                                           extra_args=["-ExecTimeoutSec", "8"], timeout=180)
    assert code == 14, log
    ep = step["exec-probe:fake-model"]
    assert ep["outcome"] == "FAILED: " + cls, ep["outcome"]
    assert ep["execOkCount"] >= 1, "the transcript did carry an ok line; the refusal is for the timeout/exit"
    assert ep["timedOut"] is (exec_exit == "77"), ep
    assert not pin.exists()


@pytest.mark.parametrize("name,value", [("-ProbeTimeoutSec", "2147484"), ("-ExecTimeoutSec", "2147484"),
                                        ("-InstallTimeoutSec", "0"), ("-ExecTimeoutSec", "-5"), ("-ProbeTimeoutSec", "86401"),
                                        # r11 (r10 verdict, sol): an [int] parameter ROUNDED these into range before any check ran
                                        # ('0.6' -> 1, '86400.4' -> 86400); the timeouts are whole decimal seconds or exit 2.
                                        ("-ExecTimeoutSec", "0.6"), ("-ProbeTimeoutSec", "86400.4"), ("-InstallTimeoutSec", "1e2"),
                                        ("-ExecTimeoutSec", "0x10"), ("-ProbeTimeoutSec", "+5"), ("-InstallTimeoutSec", "5.0"),
                                        ("-ExecTimeoutSec", "123456789"), ("-ProbeTimeoutSec", "٣")])
def test_codex_pin_promoter_refuses_a_timeout_outside_one_second_to_one_day(tmp_path, name, value):
    # r4 (r2b pass 3 A10): a timeout's milliseconds overflowed Int32 (2147484 s), so the bounded wait threw
    # an untyped error, and 0 or a negative value silently became 1 s. Each timeout is 1..86400 s, else exit 2.
    if name == "-ProbeTimeoutSec":
        code, log, ev, step, pin, _ = _promote(tmp_path, "deny", probe_timeout=value, read_evidence=False)
    else:
        code, log, ev, step, pin, _ = _promote(tmp_path, "deny", extra_args=[name, value], read_evidence=False)
    assert code == 2, log
    assert name in log and "1..86400" in log, log
    assert not pin.exists() and not (tmp_path / "evidence").exists(), "refused before any step or evidence"


def test_codex_pin_promoter_refuses_an_mcp_server_name_with_a_trailing_lf(tmp_path):
    # r4 (`$` anchor class): the promoter's MCP name check ended in `$`, which also matches before a final LF,
    # so 'node_repl<LF>' passed and the exec probe ran with a -c key that could not disable that server.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", {"MLV_FAKE_CODEX_MCP_JSON": '[{"name":"node_repl\\n"}]'})
    assert code == 17, log
    assert step["mcp-list"]["outcome"].startswith("FAILED: unusable server name"), step["mcp-list"]
    assert not any(n.startswith("exec-probe:") for n in step) and not pin.exists()


@pytest.mark.parametrize("name_json", ['[{"name":"\\u212a"}]', '[{"name":"\\u0130"}]'])
def test_codex_pin_promoter_refuses_a_non_ascii_mcp_server_name(tmp_path, name_json):
    # r4 pass A6: -notmatch is case-insensitive, so [A-Za-z] matched U+212A and U+0130; the check is -cnotmatch.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", {"MLV_FAKE_CODEX_MCP_JSON": name_json})
    assert code == 17, log
    assert not any(n.startswith("exec-probe:") for n in step) and not pin.exists()


def test_codex_pin_promoter_refuses_a_non_ascii_version(tmp_path):
    # r4 pass A6 sibling Promote-CodexPin.ps1:258: the version check accepted a U+212A prerelease as plain semver.
    # (Its RED is the lane's version-kelvin row: on the old code this one would reach a real npm install.)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", version="0.168.0-K", read_evidence=False)
    assert code == 2 and "not plain semver" in log, log
    assert not pin.exists()


def test_codex_pin_promoter_refuses_an_unresolvable_pin_path_typed(tmp_path):
    # r4 pass A10: the r4 full-path resolution threw a raw provider error (exit 1) for a drive that does not
    # exist; it is a typed bad-argument refusal (exit 2) now, before anything is written.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file="QzMissing:\\pin.json", read_evidence=False)
    assert code == 2, log
    assert "-PinFile" in log and "cannot be resolved" in log, log


def test_codex_pin_promoter_launches_the_resolver_exactly_once(tmp_path):
    # r4 (r2b pass 3 A12): the one-read test above counts the RECORDED steps; this one counts real launches.
    # A wrapper resolver beside a promoter copy appends one line per process start, then runs the real one.
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    shutil.copyfile(PROMOTER, copy_dir / PROMOTER.name)
    real = ROOT / "tools" / "coordination" / "resolve-codex-tier.py"; launches = tmp_path / "launches.txt"
    (copy_dir / "resolve-codex-tier.py").write_text(
        "import runpy, sys\n"
        "with open(%r, 'a', encoding='ascii') as f:\n    f.write(' '.join(sys.argv[1:]) + '\\n')\n"
        "sys.argv[0] = %r\nrunpy.run_path(%r, run_name='__main__')\n" % (str(launches), str(real), str(real)), encoding="utf-8")
    cache = _models_cache_for_promoter(tmp_path, ("gpt-6-sol", "gpt-6.1-sol", "gpt-6-luna", "gpt-6-astra"))
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, promoter=copy_dir / PROMOTER.name,
                                           extra_args=["-ModelsCache", str(cache)])
    assert code == 0, log
    lines = launches.read_text(encoding="ascii").splitlines()
    assert lines == ["--tiers sol,luna,astra --cache=" + str(cache)], lines
    assert json.loads(pin.read_text(encoding="utf-8"))["probedModels"] == ["gpt-6.1-sol", "gpt-6-luna", "gpt-6-astra"]


def test_codex_lane_resolver_call_is_bounded_by_the_lane_deadline(fixture_tree):
    # r4 (r2b pass 3 A11): the lane ran the tier resolver with `& python ... 2>&1`, which has no deadline, so
    # a resolver stalled on a cache read (a UNC catalogue) held the lane far past -TimeoutSec. The call is now
    # bounded by what is left of the lane's own budget (and never more than 30 s). r20 (adversary pass 19 A1): here the
    # LANE's 20 s ends first, so the stall is the lane's typed timeout (124), no longer a failed tier resolution (127).
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol")
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text("import time\ntime.sleep(150)\n", encoding="utf-8")
    cmd[cmd.index("-TimeoutSec") + 1] = "20"
    started = time.monotonic()
    r = run_lane(cmd, env, timeout=140)
    elapsed = time.monotonic() - started
    assert r.returncode == 124, (r.stdout, r.stderr)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["timedOut"] is True and not q["failure"], (q["state"], q.get("failure"))
    assert "lane budget ran out during tier resolution" in r.stdout and "resolver timed out" in r.stdout, r.stdout[-1500:]
    assert q["resolvedModel"] == "unknown"
    assert elapsed < 90, elapsed


def test_codex_lane_resolver_result_must_drain_inside_the_resolver_deadline(fixture_tree):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r5 (r4 pass A1, Invoke-Lane.ps1:393): after the resolver exited in time, its
    # output drain got a FRESH 5 s, so a valid result whose pipe a grandchild held open past the resolver
    # deadline was still accepted. With the deadline cut to 6 s, the resolver prints a valid result, leaves a
    # grandchild holding its pipes until ~6.5 s, and exits at ~3 s: the result completes after the deadline and
    # is refused as a typed timeout.
    needle = "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 30000"
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=lambda text: text.replace(needle, "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 6000"))
    assert "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 6000" in (fixture_tree["root"] / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    stamp = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    result = json.dumps({"ok": True, "tier": "sol", "resolvedModel": "gpt-6.2-sol", "fetchedAt": stamp, "clientVersion": None})
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text(
        "import subprocess, sys, time\n"
        "subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(6.5)'], stdout=sys.stdout, stderr=sys.stderr, close_fds=False)\n"
        "sys.stdout.write(%r)\nsys.stdout.flush()\ntime.sleep(3)\n" % result, encoding="utf-8")
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and "codex-tier-resolution-failed" in (q["failure"] or ""), (q.get("failure"), r.stdout, r.stderr)
    assert "timed out" in q["failure"], q["failure"]
    assert q["resolvedModel"] == "unknown"


def test_codex_lane_resolver_opens_a_relative_cache_from_the_powershell_location(fixture_tree, tmp_path):
    # r5 pass 2 A4: `& python` ran in PowerShell's current location; the ProcessStartInfo route left
    # WorkingDirectory empty, so a relative MLV_CODEX_MODELS_CACHE was opened from the host process directory.
    operator = tmp_path / "operator"; operator.mkdir()
    write_codex_models_cache(operator / "models.json", ("gpt-6.2-sol", "gpt-6-luna", "gpt-6.2-astra"))
    needle = "        $tierResolution = Resolve-CodexModelTier"
    def mutation(text):
        assert text.count(needle) == 1
        return text.replace(needle, "        Set-Location -LiteralPath '%s'\n" % str(operator).replace("'", "''") + needle)
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    env["MLV_CODEX_MODELS_CACHE"] = "models.json"
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["resolvedModel"] == "gpt-6.2-sol", (q.get("failure"), r.stdout[-2000:], r.stderr[-2000:])


def test_codex_lane_resolver_timeout_stops_the_resolvers_whole_tree(fixture_tree):
    # r5 (r4 pass A19): when the resolver had exited and only its grandchild held the pipes, the drain timeout
    # threw with no tree kill (Kill(true) needs a live parent), so the grandchild outlived the lane. The resolver
    # now runs in its own kill-on-close job: the grandchild is gone when the lane fails, and the lane is not held.
    needle = "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 30000"
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=lambda text: text.replace(needle, "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 6000"))
    pid_file = fixture_tree["root"] / "grandchild.pid"
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text(
        "import subprocess, sys, time\n"
        "g = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'], stdout=sys.stdout, stderr=sys.stderr, close_fds=False)\n"
        "open(%r, 'w').write(str(g.pid))\n"
        "time.sleep(1)\n" % str(pid_file), encoding="utf-8")
    started = time.monotonic()
    r = run_lane(cmd, env, timeout=140)
    elapsed = time.monotonic() - started
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and "timed out" in (q["failure"] or ""), (q.get("failure"), r.stdout, r.stderr)
    pid = pid_file.read_text(encoding="ascii").strip()
    listed = subprocess.run(["tasklist", "/FI", "PID eq " + pid, "/NH"], capture_output=True, text=True).stdout
    assert (" " + pid + " ") not in listed, listed
    assert elapsed < 40, elapsed


_R10_A4_OLD_START = "        $resolverProc = [System.Diagnostics.Process]::Start($resolverPsi)\n"
_R10_A4_NEW_START = "        $resolverProc = [MlvSuspendedChild]::Start($PythonExe, [string[]]$resolverArgs, $resolverCwd, $resolverJob, $Clock, $DeadlineMs)\n"


def test_r10_a4_a_descendant_the_resolver_starts_at_once_is_inside_the_job_however_late_the_launcher_runs(fixture_tree):
    # r9 pass 4 A4, its input: the resolver descendant-cleanup fixture with the launcher descheduled right after the
    # resolver's start. Process.Start ran the resolver at once and AssignProcessToJobObject came one statement later,
    # so a descendant started in that window was never in the job and outlived the timeout's job kill. The delay is
    # injected right after the start statement, wherever it is (the old Process.Start, or the suspended start that
    # assigns before the resolver runs): the descendant must be gone when the lane fails.
    needle = "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 30000"
    def mutation(text):
        start = _R10_A4_OLD_START if _R10_A4_OLD_START in text else _R10_A4_NEW_START
        assert text.count(start) == 1, "the resolver start moved; update this fixture mutation"
        return text.replace(needle, "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 6000").replace(start, start + "        Start-Sleep -Milliseconds 1500\n")
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    pid_file = fixture_tree["root"] / "early-descendant.pid"
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text(
        "import ctypes, datetime, json, subprocess, sys, time\n"
        "g = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'], stdin=subprocess.DEVNULL,\n"
        "                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, close_fds=True)\n"
        "t = (ctypes.c_uint64 * 4)()\n"
        "ctypes.windll.kernel32.GetProcessTimes(ctypes.c_void_p(int(g._handle)), *[ctypes.byref(t, 8 * i) for i in range(4)])\n"
        "us, tick = divmod(t[0], 10)\n"
        "made = datetime.datetime(1601, 1, 1) + datetime.timedelta(microseconds=us)\n"
        "json.dump({'pid': g.pid, 'createdUtc': made.isoformat(timespec='microseconds') + str(tick) + 'Z'}, open(%r, 'w'))\n"
        "time.sleep(60)\n" % str(pid_file), encoding="utf-8")
    try:
        r = run_lane(cmd, env, timeout=140)
        q = json.loads(receipt.read_text(encoding="utf-8"))
        assert q["state"] == "failed" and "codex-tier-resolution-failed" in (q["failure"] or "") and "timed out" in q["failure"], (q.get("failure"), r.stdout[-1500:])
        pid = str(json.loads(pid_file.read_text(encoding="ascii"))["pid"])
        listed = subprocess.run(["tasklist", "/FI", "PID eq " + pid, "/NH"], capture_output=True, text=True).stdout
        assert (" " + pid + " ") not in listed, "a descendant the resolver started before its job assignment outlived the job kill: " + listed
    finally:
        _kill_fixture_pid(pid_file)


def test_r10_a4_control_a_failed_job_assignment_stops_the_resolver_before_it_ran_and_fails_typed(fixture_tree):
    # The hub ruling's second half: if the assignment fails, the resolver is killed and the lane fails typed. Created
    # suspended, the resolver never executed an instruction, so its first statement (a marker write) never happens.
    assign = "if (!AssignProcessToJobObject(job, pi.hProcess)) throw"
    def mutation(text):
        assert text.count(assign) == 1, "the suspended start's assignment moved; update this fixture mutation"
        return text.replace(assign, "if (job != IntPtr.Zero) throw")
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    marker = fixture_tree["root"] / "resolver-ran.txt"
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text("open(%r, 'w').write('ran')\n" % str(marker), encoding="utf-8")
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and "codex-tier-resolution-failed: interpreter invocation threw" in (q["failure"] or ""), (q.get("failure"), r.stdout[-1500:])
    assert "AssignProcessToJobObject" in q["failure"], q["failure"]
    time.sleep(1)
    assert not marker.exists(), "the resolver ran although it was never in its job"


def test_r10_a1_the_mcp_probe_starts_nothing_after_the_lane_deadline_however_late_it_is_called(fixture_tree):
    # r9 pass 4 A1, its input: the lane budget is read with a few hundred ms left, then the launcher is descheduled
    # before the probe call, and the mcp list answers [] at once. The old probe took a millisecond COUNT and started a
    # fresh stopwatch, so it started 'codex mcp list' after the lane deadline and accepted its answer. Here the lane
    # deadline is set ~0.4-1.4 s ahead just before the budget read, and the launcher sleeps 1.6 s before the call.
    root = fixture_tree["root"]
    budget = "        # r5 (r4 pass A6 sibling): no budget is manufactured from a spent lane; zero or less is the typed launch-budget timeout.\n"
    call = "        $mcpDisable = Get-CodexMcpDisableArgs "
    def mutation(text):
        assert text.count(budget) == 1 and text.count(call) == 1, "the probe's budget read or call moved; update this fixture mutation"
        text = text.replace(budget, "        $TimeoutSec = [int][math]::Ceiling(($sw.Elapsed.TotalMilliseconds + 400.0) / 1000.0)\n" + budget)
        return text.replace(call, "        Start-Sleep -Milliseconds 1600\n" + call)
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    r = run_lane(cmd, env)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert not (root / "mcp-args.json").exists(), "the mcp list probe started after the lane deadline"
    assert r.returncode == 124 and "codex-mcp-list-unreadable" not in (q["failure"] or ""), (r.returncode, q.get("failure"))


_R10_A1_SWEEP_HARNESS = r"""
param([string]$Src, [string]$Py, [string]$Dir, [string]$PointsJson)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$tokens = $null; $errs = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Src, [ref]$tokens, [ref]$errs)
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Get-CodexMcpDisableArgs' }, $true)
foreach ($name in @('CODEX_MCP_DISABLED_FEATURES', 'CODEX_MCP_LIST_STREAM_CAP_CHARS')) {
    $assign = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -ceq ('$' + $name) }, $true)
    . ([scriptblock]::Create($assign.Extent.Text))
}
. ([scriptblock]::Create($fn.Extent.Text))
$relative = $fn.Body.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -ceq 'TimeoutMs' }
$hasLane = [bool]($fn.Body.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -ceq 'LaneDeadlineMs' })
$script:ChildMs = 0; $script:Marker = ''
function Set-CodexLaunchStartInfo { param($Psi, $Launch, $Argv)
    $Psi.FileName = $Py
    [void]$Psi.ArgumentList.Add('-c')
    [void]$Psi.ArgumentList.Add("import sys, time`nm = open(r'$($script:Marker)', 'w'); m.write(repr(time.perf_counter()) + ' '); m.flush()`ntime.sleep($($script:ChildMs) / 1000.0)`nm.write(repr(time.perf_counter())); m.close()`nsys.stdout.write('[]')")
}
$freq = [double][System.Diagnostics.Stopwatch]::Frequency
$results = @()
$i = 0
foreach ($p in (ConvertFrom-Json $PointsJson)) {
    $i++
    $script:ChildMs = $p.childMs; $script:Marker = Join-Path $Dir "point-$i.txt"
    $clock = [System.Diagnostics.Stopwatch]::StartNew(); $t1 = [System.Diagnostics.Stopwatch]::GetTimestamp()
    # The lane's deadline: a point on its clock, read where the lane reads its budget.
    $base = $clock.Elapsed.TotalMilliseconds
    $deadlineMs = $base + [double]$p.deadlineMs
    # r11: the LANE's own deadline on the same clock; a point without laneMs has the probe's deadline BE the lane's (the lane budget binds).
    $laneDeadlineMs = if ($null -ne $p.PSObject.Properties['laneMs']) { $base + [double]$p.laneMs } else { $deadlineMs }
    $countMs = [int][math]::Max(1.0, [math]::Floor($deadlineMs - $clock.Elapsed.TotalMilliseconds))
    Start-Sleep -Milliseconds $p.descheduleMs
    $accepted = $false; $err = ''
    try {
        if ($relative) { [void](Get-CodexMcpDisableArgs -CodexLaunch 'stub' -WorkDir $Dir -TimeoutMs $countMs) }
        elseif ($hasLane) { [void](Get-CodexMcpDisableArgs -CodexLaunch 'stub' -WorkDir $Dir -Clock $clock -DeadlineMs $deadlineMs -LaneDeadlineMs $laneDeadlineMs) }
        else { [void](Get-CodexMcpDisableArgs -CodexLaunch 'stub' -WorkDir $Dir -Clock $clock -DeadlineMs $deadlineMs) }
        $accepted = $true
    } catch { $err = $_.Exception.Message }
    Start-Sleep -Milliseconds ([int]$p.childMs + 400)
    $marks = @(if (Test-Path -LiteralPath $script:Marker) { (Get-Content -LiteralPath $script:Marker -Raw).Trim() -split ' ' })
    $results += [ordered]@{ deschedule = $p.descheduleMs; child = $p.childMs; accepted = $accepted; error = $err
        deadlineSec = ($t1 + $deadlineMs * $freq / 1000.0) / $freq
        startedSec = if ($marks.Count -ge 1) { [double]$marks[0] } else { $null }
        answeredSec = if ($marks.Count -ge 2) { [double]$marks[1] } else { $null } }
}
$results | ConvertTo-Json -Depth 4 -Compress
"""


def test_r10_a1_timing_sweep_the_mcp_probe_never_starts_or_answers_past_the_lane_deadline(tmp_path):
    # TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1 for A1. The real Get-CodexMcpDisableArgs (parsed out of Invoke-Lane.ps1) runs
    # against a child that stamps QueryPerformanceCounter time (Python's perf_counter is QPC on Windows, the clock a
    # Stopwatch reads) when it starts and when it answers. Swept: the launcher's deschedule between the budget read and
    # the call, 0-1000 ms in 25 ms steps against a 300 ms deadline (41 points, child answers at once), and the child's
    # answer time 0-800 ms in 50 ms steps against a 400 ms deadline (17 points, no deschedule). The property at every
    # point: nothing starts once the deadline has passed (the typed launch-budget timeout), and a result is accepted
    # only when the child answered before the deadline.
    points = [{"descheduleMs": s, "childMs": 0, "deadlineMs": 300} for s in range(0, 1001, 25)]
    points += [{"descheduleMs": 0, "childMs": c, "deadlineMs": 400} for c in range(0, 801, 50)]
    harness = tmp_path / "sweep.ps1"; harness.write_text(_R10_A1_SWEEP_HARNESS, encoding="ascii")
    lane_src = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Src", str(lane_src), "-Py", sys.executable,
                           "-Dir", str(tmp_path), "-PointsJson", json.dumps(points)], capture_output=True, text=True, timeout=600)
    assert done.returncode == 0, (done.stdout[-2000:], done.stderr[-2000:])
    rows = json.loads(done.stdout)
    assert len(rows) == len(points) == 58
    bad = []
    for row, point in zip(rows, points):
        # A child's first instruction runs after its interpreter starts, so the START instant is judged from the parent's
        # side: once the deschedule alone has used up the deadline (Start-Sleep sleeps at least that long), nothing starts.
        if point["descheduleMs"] >= point["deadlineMs"] and (row["startedSec"] is not None or "launch-budget-exhausted" not in row["error"]):
            bad.append(("started-after-deadline", row))
        if row["accepted"] and not (row["answeredSec"] is not None and row["answeredSec"] < row["deadlineSec"]):
            bad.append(("accepted-after-deadline", row))
        # (A refused point below the bound may have started a child that had not yet run its first instruction, so a
        # missing start stamp there says nothing; only the points past the bound above are judged on the start.)
    assert not bad, bad[:5]
    # Both sides of the bound were exercised: some points answered in time and were accepted, some were refused.
    assert any(r["accepted"] for r in rows) and any(not r["accepted"] for r in rows), rows


def test_claude_lane_receipt_carries_a_null_codex_exe(fixture_tree):
    cmd, env, receipt = prepare(fixture_tree, "normal")
    r = run_lane(cmd, env)
    assert r.returncode == 0, (r.stdout, r.stderr)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert "codexExe" in q and q["codexExe"] is None
    assert "[codex-pin]" not in r.stdout


def test_startup_consumes_same_deadline_without_starting_provider(fixture_tree):
    def delay(text):
        return text.replace("$line=[Console]::In.ReadLine(); if([string]::IsNullOrWhiteSpace($line)){throw 'launch-frame-missing'}", "Start-Sleep -Seconds 8\n$line=[Console]::In.ReadLine(); if([string]::IsNullOrWhiteSpace($line)){throw 'launch-frame-missing'}")
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=delay)
    cmd[cmd.index("-TimeoutSec")+1]="1"
    r=run_lane(cmd,env)
    assert r.returncode==124,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["timedOut"]
    assert not (fixture_tree["root"]/"child.json").exists()
    # PR #105 round 2 (sol blocker): Invoke-Lane.ps1 now records containedHost.pid
    # the instant Process::Start returns, before any call that can throw -- so a
    # null ownerPid means no host exists (either the launch budget was already
    # gone, or Start itself threw). This fixture's delayed stdin read happens
    # AFTER a successful Start, so it must land in the "owner present" branch;
    # ownerPid==None here would itself be the round-2 regression.
    #
    # PR #105 round 3: a null ownerPid alone still can't tell "budget exhausted
    # before Start was ever called" (Invoke-Lane.ps1:470-472, legitimate) apart
    # from an ambiguous, unexplained absence. containment.ownerAbsentReason
    # (Invoke-Lane.ps1's catch block, ~661-676) now names WHY, so classify on
    # that instead of guessing from ownerPid alone.
    containment=q.get("containment")
    owner_pid=containment.get("ownerPid") if containment else None
    if containment is not None and owner_pid is not None:
        # Unchanged from round 2: a pid was recorded, so a host definitely exists
        # (or existed) and must be reaped.
        if containment["ownerCreatedUtc"] is None:
            # A pid with no createdUtc means Start succeeded but StartTime read threw;
            # there is no createdUtc to compare against, so the only provable check is
            # that the pid is not (or no longer) an alive process.
            assert identity(owner_pid) is None
        else:
            wait_absent({"pid":q["containment"]["ownerPid"],"createdUtc":q["containment"]["ownerCreatedUtc"]})
    else:
        # PR #105 round 4: ownerAbsentReason must be one of the closed-set no-host
        # tokens, never an arbitrary truthy string (round 3's "if reason: pass" let
        # a POST_START_UNRECORDED-shaped failure pose as a legitimate absence).
        assert_owner_absence_is_legitimate(containment, q)


def test_zero_timeout_exhausts_budget_before_spawn_and_names_the_reason(fixture_tree):
    # Reachability proof for the legitimate null-owner branch (PR #105 round 3,
    # task item 4): -TimeoutSec 0 means the budget is already spent by the time
    # execution reaches Invoke-Lane.ps1:470, so that line's throw fires BEFORE
    # Process::Start is ever called -- no mutation/mock needed, this is the real
    # code path. No host exists, so ownerPid must be null with ownerAbsentReason
    # naming why.
    cmd,env,receipt=prepare(fixture_tree,"normal")
    cmd[cmd.index("-TimeoutSec")+1]="0"
    r=run_lane(cmd,env)
    assert r.returncode==124,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["timedOut"]
    assert not (fixture_tree["root"]/"child.json").exists()
    containment=q["containment"]
    assert containment["ownerPid"] is None
    assert containment["ownerAbsentReason"]=="launch-budget-exhausted"


def test_start_threw_is_classified_as_no_host(fixture_tree):
    # Reachability proof for the other no-host token (PR #105 round 4): make
    # Process::Start itself throw for the claude engine. $hostStarted is never set
    # (it is assigned on the line immediately AFTER Start returns), so the catch
    # block must land in the "Start never returned" branch and pick the generic
    # start-threw token, not the budget token (this is not a TimeoutException) and
    # not POST_START_UNRECORDED (no host ever existed).
    def break_start(text):
        old = "$proc = [Diagnostics.Process]::Start($psi)"
        assert text.count(old) == 2
        # Replace ONLY the first occurrence -- the claude-engine branch (~line 517),
        # which runs before $hostStarted is set. The second occurrence is the
        # non-claude branch and must stay untouched.
        return text.replace(old, "throw 'fixture-start-threw'", 1)
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=break_start)
    r=run_lane(cmd,env)
    assert r.returncode==127,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"child.json").exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    containment=q["containment"]
    assert containment["ownerPid"] is None
    assert containment["ownerAbsentReason"]=="start-threw"
    assert containment["ownerAbsentDetail"]=="fixture-start-threw"
    assert_owner_absence_is_legitimate(containment, q)


def test_post_start_unrecorded_is_named_not_hidden(fixture_tree):
    # Reachability proof for the genuinely-ambiguous branch (PR #105 round 4, task
    # item 4): inject a throw between Process::Start returning (a host now EXISTS)
    # and $containedHost being built, using the same fixture-mutation mechanism
    # test_setup_origin_and_expired_budget_are_deterministic already uses to inject
    # text at a specific line. This is exactly the failure the cross-family review
    # found: without $hostStarted, this exception's message would pose as a
    # legitimate no-host reason. With it, the catch block must name it
    # POST_START_UNRECORDED instead -- and the test below must FAIL LOUD on that
    # receipt if a caller naively treated it as legitimate (proven by calling the
    # shared assertion helper and expecting it to raise).
    #
    # PR #105 round 5 (this packet): $hostPid is now captured on its own
    # non-throwing line BEFORE the $containedHost build that this fixture breaks,
    # so a post-start-unrecorded receipt must carry the REAL host pid, not null --
    # a null ownerPid here would itself be the round-5 regression, since the pid
    # is the only channel by which anyone later learns the orphan existed. The
    # mutation also drops a marker file with $hostPid's value (via the same
    # Write-Utf8NoBom helper the production code already uses) so the test can
    # assert the receipt's ownerPid equals the REAL pid, not merely "non-null".
    marker = fixture_tree["root"] / "host-pid.txt"
    def break_containedHost_build(text):
        old = "$containedHost = [ordered]@{ pid=$hostPid; createdUtc=$null }"
        assert text.count(old) == 1
        marker_literal = str(marker).replace("'", "''")
        return text.replace(old, "Write-Utf8NoBom '%s' ([string]$hostPid)\n    throw 'fixture-post-start-unrecorded'" % marker_literal)
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=break_containedHost_build)
    r=run_lane(cmd,env)
    assert r.returncode==127,(r.stdout,r.stderr)
    assert not (fixture_tree["root"]/"child.json").exists()
    q=json.loads(receipt.read_text(encoding="utf-8"))
    containment=q["containment"]
    real_pid = int(marker.read_text(encoding="utf-8-sig").strip())
    assert containment["ownerPid"] == real_pid
    assert containment["ownerAbsentReason"]==POST_START_UNRECORDED
    assert containment["ownerAbsentDetail"]=="fixture-post-start-unrecorded"
    assert containment["ownerAbsentReason"] not in NO_HOST_TOKENS
    # The whole point: this receipt must NOT be accepted as a legitimate absence,
    # even though a pid is now present.
    with pytest.raises(pytest.fail.Exception):
        assert_owner_absence_is_legitimate(containment, q)


def test_pre_assignment_kill_failure_is_recorded_not_swallowed(fixture_tree):
    # Falsifier for the OTHER half of this packet (PR #105 round 5, sol PR #105
    # blocker): at the pre-assignment site (Invoke-Lane.ps1 ~line 674-696), the
    # host is still OUTSIDE the job, so a swallowed Kill failure there leaves a
    # GENUINE orphan -- unlike the post-timeout kill at ~line 602, where the job
    # is kill-on-close and the tree is already terminated. Combine the same
    # post-start-unrecorded trigger (so the pre-assignment kill path is reached
    # at all: $jobAssigned is still false) with a forced Kill failure, and prove
    # the receipt records ownerKillAttempted/ownerKillOutcome instead of the bare
    # `catch { }` this repo used to have there silently discarding it.
    def break_kill(text):
        old_throw = "$containedHost = [ordered]@{ pid=$hostPid; createdUtc=$null }"
        assert text.count(old_throw) == 1
        text = text.replace(old_throw, "throw 'fixture-post-start-unrecorded'")
        # 1b4a82ab split the old single `Kill($true); [void]WaitForExit(5000)`
        # statement into two lines so WaitForExit's bool return could be
        # captured instead of discarded -- the anchor now spans both lines.
        # `$proc.Kill($true)` alone is NOT unique (the post-timeout kill at
        # ~line 626 also calls it), so the second line's exact indentation is
        # part of the anchor, same discipline as every other anchor here.
        old_kill = "$proc.Kill($true)\n                $exitedWithinWait = $proc.WaitForExit(5000)"
        assert text.count(old_kill) == 1
        return text.replace(old_kill, "throw 'fixture-kill-failed'")
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=break_kill)
    r=run_lane(cmd,env)
    assert r.returncode==127,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    containment=q["containment"]
    # The whole point: the failed kill is VISIBLE, never silent.
    assert containment["ownerKillAttempted"] is True
    assert containment["ownerKillOutcome"]=="kill-threw"
    assert containment["ownerKillDetail"]=="fixture-kill-failed"
    # Forcing the kill to throw means the real kill never ran -- this test, not
    # production code, is responsible for reaping the host it just orphaned.
    # ownerPid is guaranteed non-null by this same packet's other remedy.
    owner_pid = containment["ownerPid"]
    assert owner_pid is not None
    stop_exact({"pid": owner_pid, "createdUtc": containment.get("ownerCreatedUtc")})   # r12 F8-siblings: identity-checked, pinned


def test_pre_assignment_kill_wait_timeout_is_recorded_not_killed(fixture_tree):
    # Falsifier for PR #105 final (cross-family review of 0f8ba40a): WaitForExit(Int32)
    # RETURNS a bool -- true iff the process exited within the timeout -- and round 5
    # discarded that return with [void], recording 'killed' unconditionally. A host
    # that outlives the bounded wait -- exactly the orphan this whole change exists to
    # make visible -- was therefore reported as killed: manufactured evidence, worse
    # than the bare `catch { }` this whole packet replaced.
    #
    # PR #105 round 6 (falsifier hardening, 2026-09-09): the prior construction shrank
    # the real wait to WaitForExit(0), racing a real WaitForExit call against real OS
    # process teardown on the bet that 0ms wouldn't be enough time for the process to
    # actually exit. It was not reliable: reproduced 3 of 3 in isolation on this host
    # (36 processes, 27% CPU -- well below saturation) as an ASSERTION failure, not a
    # timeout, because WaitForExit(0) sometimes observed the process as already gone.
    # A falsifier for "false observations are classified correctly" that can itself
    # observe true is not a proof.
    #
    # Constructing a real process that genuinely SURVIVES Process.Kill(entireProcessTree:
    # true) plus a real bounded wait is not achievable on demand on this platform --
    # TerminateProcess cannot be caught, ignored, or reliably outlasted by the target,
    # so there is no cheap, reliable way to make a real teardown race land on the false
    # branch every time. Per this packet's own instructions, an unreliable variant is
    # worse than no variant (a 3-of-3-failing test teaches a reader to ignore red), so
    # instead of shrinking the wait, this test now mutates the runner's own source to
    # force the OBSERVED boolean itself to $false -- the same fixture-mutation
    # discipline every other test in this file already uses to reach its own branch
    # (see test_start_threw_is_classified_as_no_host,
    # test_post_start_unrecorded_is_named_not_hidden). The real Kill($true) call is
    # left untouched; only the captured WaitForExit result is forced.
    #
    # WHAT THIS PROVES: the CLASSIFICATION LOGIC -- that a false WaitForExit observation
    # is recorded as 'kill-wait-timeout' and is never silently upgraded to 'killed'.
    # WHAT THIS DOES NOT PROVE: that a real process can outlive a real Kill($true) plus
    # a real five-second WaitForExit on this platform. Whether a genuinely slow-to-die
    # host is always caught inside a realistic multi-second window is a timing property
    # of the OS, not a property of this code path, and is not exercised here.
    def force_wait_false(text):
        old = "$exitedWithinWait = $proc.WaitForExit(5000)"
        assert text.count(old) == 1
        return text.replace(old, "$exitedWithinWait = $false")
    cmd,env,receipt=prepare(fixture_tree,"normal",assignment_failure=True,mutation=force_wait_false)
    r=run_lane(cmd,env)
    assert r.returncode==127,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    containment=q["containment"]
    # The whole point: an observed-not-exited result must never be reported as killed.
    assert containment["ownerKillAttempted"] is True
    assert containment["ownerKillOutcome"]=="kill-wait-timeout", (
        f"expected the observed-timeout token, got {containment['ownerKillOutcome']!r} -- "
        "this is the exact false-evidence defect this test exists to catch"
    )
    # Kill() itself was real and unmodified (only the captured wait result is forced),
    # so the host is gone or about to be -- reap defensively like the sibling
    # kill-threw test does.
    owner_pid = containment["ownerPid"]
    assert owner_pid is not None
    stop_exact({"pid": owner_pid, "createdUtc": containment.get("ownerCreatedUtc")})   # r12 F8-siblings: identity-checked, pinned


def test_kill_outcome_token_set_matches_producer_constants():
    # Guard against the exact drift the cross-family review flagged: this file's
    # KILL_OUTCOME_TOKENS is a hand-copy of Invoke-Lane.ps1's $OWNER_KILL_OUTCOME_*
    # constants because this file cannot import a .ps1. Pin the full set against the
    # source directly so an added/renamed/removed token fails this test loudly
    # instead of only failing closed by accident via an exact-string assertion
    # elsewhere.
    text = CANDIDATE.read_text(encoding="utf-8")
    found = set(re.findall(r"\$OWNER_KILL_OUTCOME_\w+\s*=\s*'([^']+)'", text))
    assert found == KILL_OUTCOME_TOKENS, f"producer constants {found!r} != pinned set {KILL_OUTCOME_TOKENS!r}"


def test_owner_absence_helper_fails_loud_on_post_start_or_unrecognised_tokens():
    # Prove the test-side guardrail itself is reachable and fires (not just
    # written): both the named-ambiguous token and a wholly unrecognised string
    # must be rejected, never silently tolerated the way round 3's bare
    # "if reason: pass" tolerated any truthy string.
    for reason in (POST_START_UNRECORDED, "something-unrecognised", None):
        with pytest.raises(pytest.fail.Exception):
            assert_owner_absence_is_legitimate({"ownerPid": None, "ownerAbsentReason": reason}, {"case": reason})
    # And the closed set itself must still pass.
    for reason in NO_HOST_TOKENS:
        assert_owner_absence_is_legitimate({"ownerPid": None, "ownerAbsentReason": reason}, {"case": reason})


@pytest.mark.parametrize("elapsed_ms,expected_exit", [(0, 0), (4000, 124)])
def test_setup_origin_and_expired_budget_are_deterministic(fixture_tree, elapsed_ms, expected_exit):
    marker = fixture_tree["root"] / "start-attempt.txt"
    def clocks(text):
        text = text.replace("$startedUtc = (Get-Date).ToUniversalTime()",
            "$startedUtc = [datetime]::Parse('2000-01-01T00:00:00Z').ToUniversalTime()", 1)
        old = "$sw         = [System.Diagnostics.Stopwatch]::StartNew()"
        assert text.count(old) == 1
        text = text.replace(old, "$sw = [pscustomobject]@{Elapsed=[timespan]::FromMilliseconds(%d)}\n$sw | Add-Member ScriptMethod Stop {}" % elapsed_ms)
        old = "$proc = [Diagnostics.Process]::Start($psi)"
        assert text.count(old) == 2
        return text.replace(old, "Write-Utf8NoBom '%s' 'start'\n    %s" % (str(marker).replace("'", "''"), old))
    cmd, env, receipt = prepare(fixture_tree, "normal", mutation=clocks)
    cmd[cmd.index("-TimeoutSec") + 1] = "3"
    result = run_lane(cmd, env)
    assert result.returncode == expected_exit, (result.stdout, result.stderr)
    assert marker.exists() == (expected_exit == 0)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert datetime.fromisoformat(q["startedUtc"]) == datetime.fromisoformat("2000-01-01T00:00:00+00:00")
    assert datetime.fromisoformat(q["containment"]["deadlineUtc"]) == datetime.fromisoformat("2000-01-01T00:00:03+00:00")
    assert q["timedOut"] == (expected_exit == 124)
    if expected_exit == 124:
        assert not q["containment"]["jobAssigned"]
        assert q["containment"]["ownerPid"] is None
        # PR #105 round 3: this parametrization mocks $sw.Elapsed to already exceed
        # the budget, so Invoke-Lane.ps1:470-472 throws before $proc = ...Start()
        # (proven by marker.exists() is False above) -- the same code path
        # -TimeoutSec 0 reproduces for real in
        # test_zero_timeout_exhausts_budget_before_spawn_and_names_the_reason.
        assert q["containment"]["ownerAbsentReason"]=="launch-budget-exhausted"
        assert not (fixture_tree["root"] / "child.json").exists()


def _fail_final_receipt_write(text):
    old='Write-Utf8NoBomAtomic $rcptPath (($receipt | ConvertTo-Json -Depth 6))'
    assert text.count(old)==1
    return text.replace(old,"throw 'fixture-final-receipt-write-failed'")


# CI-FLAKE-LANE-CONTAINMENT-STARTUP-BUDGET-1: a fixed 3 s lane deadline also had to cover two nested pwsh cold
# starts, so a loaded host killed the tree before the grandchild wrote grand.json and the test timed out
# waiting for evidence that never existed (PR #303 run 37726495793). The deadline is now started by READINESS:
# the copy of the launcher waits (bounded) for the grandchild's own state file, then lets a 1.5 s deadline run
# out through the unchanged WaitForExit -> $timedOut -> job-close -> final-write path.
def _deadline_after_descendants_ready(text):
    # Anchored on the bounded-wait budget line that feeds `$proc.WaitForExit([int][math]::Min(2147483647.0, $remainingMs))`
    # (VISUAL-JUDGE-TERRA-LANE-1 r5 made it Max(0.0, ...) so the budget is a double). It must be found exactly once:
    # a drift here fails the fixture build loudly instead of silently running the real wall-clock budget.
    old='$remainingMs = [math]::Max(0.0, [math]::Floor(($TimeoutSec * 1000.0) - $sw.Elapsed.TotalMilliseconds))'
    assert text.count(old)==1, "bounded-wait budget anchor not found exactly once in Invoke-Lane.ps1"
    ready=("$readyWatch = [Diagnostics.Stopwatch]::StartNew(); "
           "while (-not (Test-Path -LiteralPath $env:MLV_FIXTURE_GRAND) -and $readyWatch.Elapsed.TotalSeconds -lt 15) { Start-Sleep -Milliseconds 20 }\n"
           "$remainingMs = 1500")
    return text.replace(old,ready)


def prepare_timeout_after_ready(tree, *extra_mutations):
    def mutate(text):
        for m in (_deadline_after_descendants_ready,)+extra_mutations: text=m(text)
        return text
    cmd,env,receipt=prepare(tree,"timeout",mutation=mutate)
    # The wall-clock budget is no longer what triggers the timeout, only the launcher's own pre-wait gates
    # (child start, prompt delivery) read it, so give those the same room every non-timeout fixture run has.
    cmd[cmd.index("-TimeoutSec")+1]="30"
    return cmd,env,receipt


def _final_receipt_io_failure_run(fixture_tree, grand_start_delay_ms=None):
    cmd,env,receipt=prepare_timeout_after_ready(fixture_tree,_fail_final_receipt_write)
    if grand_start_delay_ms is not None: env["MLV_FIXTURE_GRAND_START_DELAY_MS"]=str(grand_start_delay_ms)
    r=run_lane(cmd,env)
    assert r.returncode!=0 and 'fixture-final-receipt-write-failed' in r.stderr
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q['state']=='running' and not q['complete']
    wait_absent(wait_json(fixture_tree["root"]/"child.json",encoding="utf-8-sig"))
    wait_absent(wait_json(fixture_tree["root"]/"grand.json",encoding="utf-8-sig"))


def test_final_receipt_io_failure_cannot_keep_descendants_alive(fixture_tree):
    _final_receipt_io_failure_run(fixture_tree)


# CI-FLAKE-LANE-CONTAINMENT-STARTUP-BUDGET-1: the grandchild's start is delayed past the old fixed 3 s lane
# deadline, exactly what a loaded hosted runner's pwsh cold start does.
def test_final_receipt_io_failure_cannot_keep_descendants_alive_when_descendant_start_is_slow(fixture_tree):
    _final_receipt_io_failure_run(fixture_tree, grand_start_delay_ms=5000)


def ledger_rows(root):
    ledger=root/".claude-state"/"coordination"/"dual-lane"/"receipts"/"dispatch-reservations.jsonl"
    return [json.loads(line) for line in ledger.read_text(encoding="utf-8").splitlines() if line.strip()]


def test_direct_launch_writes_a_reserved_versioned_ledger_row_naming_its_receipt(fixture_tree):
    # TOOL-GUARD-COVERAGE-ARM-UNSATISFIABLE-1: a direct Invoke-Lane launch is a dispatch the
    # product-ratio guard must see, so it writes its own 'reserved' row.
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env.pop("MLV_DISPATCH_RESERVATION_ID",None)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    rows=ledger_rows(fixture_tree["root"])
    assert len(rows)==1
    row=rows[0]
    assert row["schemaVersion"]==2 and row["venue"]=="invoke-lane" and row["state"]=="reserved"
    assert Path(row["receiptPath"]).resolve()==receipt.resolve()
    assert row["recordedUtc"].endswith("Z") and row["allowEdits"] is False and row["lane"]=="sonnet"
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["dispatchLedger"]=={"state":"reserved","reservationId":row["reservationId"]}


def test_dispatcher_launch_writes_a_linked_row_not_a_second_reservation(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env["MLV_DISPATCH_RESERVATION_ID"]="11111111-2222-3333-4444-555555555555"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    rows=ledger_rows(fixture_tree["root"])
    assert [(x["state"],x["reservationId"]) for x in rows]==[("linked","11111111-2222-3333-4444-555555555555")]
    assert Path(rows[0]["receiptPath"]).resolve()==receipt.resolve()


def test_unwritable_ledger_refuses_the_launch_with_a_named_failure(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal")
    env.pop("MLV_DISPATCH_RESERVATION_ID",None)
    # A DIRECTORY where the ledger file should be makes every append fail.
    (fixture_tree["root"]/".claude-state"/"coordination"/"dual-lane"/"receipts"/"dispatch-reservations.jsonl").mkdir(parents=True)
    r=subprocess.run(cmd,env=env,text=True,capture_output=True,timeout=60)
    assert r.returncode!=0
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["failure"].startswith("dispatch-ledger-write-failed") and not q["complete"]
    assert not (fixture_tree["root"]/"child.json").exists(), "no provider may start without a ledger row"


def _git(root, *args):
    r=subprocess.run(["git","-C",str(root)]+list(args),capture_output=True,text=True,timeout=10)
    assert r.returncode==0,(args,r.stdout,r.stderr)
    return r.stdout


def _seed_git_repo(root):
    _git(root,"init","-q")
    _git(root,"config","user.email","fixture@example.com")
    _git(root,"config","user.name","fixture")
    (root/"tracked.txt").write_text("original\n",encoding="ascii")
    _git(root,"add","tracked.txt")
    _git(root,"commit","-q","-m","seed")


# Round 5 (sol minor 1 / fable minor 1), required cases: inject a git-capture failure at exactly
# the PRE-launch snapshot or exactly the POST-exit snapshot, and prove each is recorded as
# dirtyCheck=='unavailable' without ever flipping the receipt's state -- neither a false
# 'ended-incomplete' nor a silent claim of 'clean'. The injection keys on MLV_FIXTURE_CHILD's
# existence (written as literally the fixture child's first action, before any dirty-file
# simulation runs) rather than a call counter, because that marker is already exactly the
# pre-launch/post-exit boundary this script cares about: the PRE snapshot always runs before the
# child process exists, and the POST snapshot always runs after the child has already exited.
def _inject_git_capture_failure(text):
    marker = "function Invoke-GitCaptureUtf8([string]$WorkDir, [string[]]$GitArgs) {\n"
    assert text.count(marker) == 1, "Invoke-GitCaptureUtf8 signature not found or not unique"
    injected = marker + (
        "    if ($env:MLV_FIXTURE_GIT_FAIL_MODE -and $GitArgs.Count -gt 0 -and $GitArgs[0] -eq 'status') {\n"
        "        $childStarted = Test-Path -LiteralPath $env:MLV_FIXTURE_CHILD\n"
        "        if ((($env:MLV_FIXTURE_GIT_FAIL_MODE -eq 'pre') -and -not $childStarted) -or "
        "(($env:MLV_FIXTURE_GIT_FAIL_MODE -eq 'post') -and $childStarted)) {\n"
        "            return [ordered]@{ ok = $false; stdout = $null; exitCode = $null; error = 'fixture-injected-git-failure' }\n"
        "        }\n"
        "    }\n"
    )
    return text.replace(marker, injected)


def test_pre_launch_git_capture_failure_is_unavailable_and_never_flips_state(fixture_tree):
    # Producer brief round 5, required case 1 (fail-closed git capture): if the PRE-launch
    # tracked-dirt snapshot cannot be taken at all, the check must never fall back to treating
    # that as "nothing was dirty" -- it must record dirtyCheck=='unavailable' and leave the
    # receipt's state exactly as the envelope says (never a false ended-incomplete).
    root=fixture_tree["root"]
    _seed_git_repo(root)
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit",
                             mutation=_inject_git_capture_failure)
    env["MLV_FIXTURE_GIT_FAIL_MODE"]="pre"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["dirtyCheck"]=="unavailable"
    assert "pre-launch snapshot" in q["dirtyCheckReason"]
    assert q["workEvidence"]["reason"]!="dirty-worktree-no-commit"


def test_post_exit_git_capture_failure_is_unavailable_and_never_claims_clean(fixture_tree):
    # Producer brief round 5, required case 1: the lane DOES introduce uncommitted tracked dirt
    # (MLV_FIXTURE_DIRTY_TRACKED_PATH), so a working check would flip this to ended-incomplete --
    # but the POST-exit snapshot is the one that fails here, so there is no positive evidence
    # either way. The receipt must show dirtyCheck=='unavailable', never 'clean' (which would be
    # a false claim the tree was actually verified) and never force ended-incomplete (which would
    # be treating an unreachable git as if it were positive evidence of a dirty tree).
    root=fixture_tree["root"]
    _seed_git_repo(root)
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit",
                             mutation=_inject_git_capture_failure)
    env["MLV_FIXTURE_GIT_FAIL_MODE"]="post"
    env["MLV_FIXTURE_DIRTY_TRACKED_PATH"]=str(root/"tracked.txt")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["dirtyCheck"]=="unavailable"
    assert "post-exit snapshot" in q["dirtyCheckReason"]
    assert q["workEvidence"]["reason"]!="dirty-worktree-no-commit"


# Round 7 (sol minor): a failing pre- or post- `git rev-parse HEAD` must surface as the same
# 'unavailable' state as a status/hash-object capture failure, not as 'not-applicable' (which
# the old uncaptured-failure code path produced by reading a failed call and a legitimately
# inapplicable gate as the same falsy $BaseSha). Same marker-based pre/post injection as the
# status-capture failure tests above, keyed on GitArgs[0] -eq 'rev-parse' instead of 'status'.
def _inject_git_revparse_failure(text):
    marker = "function Invoke-GitCaptureUtf8([string]$WorkDir, [string[]]$GitArgs) {\n"
    assert text.count(marker) == 1, "Invoke-GitCaptureUtf8 signature not found or not unique"
    injected = marker + (
        "    if ($env:MLV_FIXTURE_GIT_FAIL_MODE -and $GitArgs.Count -gt 0 -and $GitArgs[0] -eq 'rev-parse') {\n"
        "        $childStarted = Test-Path -LiteralPath $env:MLV_FIXTURE_CHILD\n"
        "        if ((($env:MLV_FIXTURE_GIT_FAIL_MODE -eq 'pre') -and -not $childStarted) -or "
        "(($env:MLV_FIXTURE_GIT_FAIL_MODE -eq 'post') -and $childStarted)) {\n"
        "            return [ordered]@{ ok = $false; stdout = $null; exitCode = $null; error = 'fixture-injected-git-revparse-failure' }\n"
        "        }\n"
        "    }\n"
    )
    return text.replace(marker, injected)


def test_pre_launch_revparse_head_failure_is_unavailable_not_not_applicable(fixture_tree):
    root=fixture_tree["root"]
    _seed_git_repo(root)
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit",
                             mutation=_inject_git_revparse_failure)
    env["MLV_FIXTURE_GIT_FAIL_MODE"]="pre"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["dirtyCheck"]=="unavailable"
    assert "pre-launch rev-parse HEAD failed" in q["dirtyCheckReason"]
    assert q["baseSha"] is None


def test_post_exit_revparse_head_failure_is_unavailable_not_head_moved(fixture_tree):
    root=fixture_tree["root"]
    _seed_git_repo(root)
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit",
                             mutation=_inject_git_revparse_failure)
    env["MLV_FIXTURE_GIT_FAIL_MODE"]="post"
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["dirtyCheck"]=="unavailable"
    assert "post-exit rev-parse HEAD failed" in q["dirtyCheckReason"]
    assert q["baseSha"] is not None


def test_further_edit_of_pre_dirty_binary_tracked_file_is_ended_incomplete(fixture_tree):
    # Producer brief round 5, required case 2 (content identity): a binary tracked file that was
    # ALREADY dirty before the lane started, and that the lane edits AGAIN with DIFFERENT binary
    # bytes without staging or committing either edit, must still flip the receipt. `git diff
    # HEAD -- <path>` renders any binary difference as the fixed text "Binary files a/<path> and
    # b/<path> differ" -- identical no matter which bytes are actually on disk -- so a content
    # identity built on hashing that diff TEXT (the pre-round-5 mechanism) cannot distinguish the
    # pre-dirty bytes from the lane's further edit at all. `git hash-object` of the working-tree
    # bytes themselves can.
    root=fixture_tree["root"]
    _seed_git_repo(root)
    binary_name="tracked.bin"
    binary_path=root/binary_name
    binary_path.write_bytes(bytes([0x00,0x01,0x02,0x7F,0x80,0xFF]))
    _git(root,"add",binary_name)
    _git(root,"commit","-q","-m","seed binary tracked file")
    # Pre-dirty it, uncommitted, before the lane ever starts -- different bytes than the seed.
    binary_path.write_bytes(bytes([0x00,0xAA,0xBB,0xCC,0xDD,0xFF]))
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    env["MLV_FIXTURE_FURTHER_EDIT_BINARY_TRACKED_PATH"]=str(binary_path)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="ended-incomplete"
    assert q["complete"] is False
    assert q["workEvidence"]["reason"]=="dirty-worktree-no-commit"
    assert q["dirtyCheck"]=="dirty"


# LANE-NO-BACKGROUND-END-TURN-1 round 2 (sol major 1 / fable minor 3): the check is now
# gated to -AllowEdits Claude lanes, and it fires only on tracked dirt the LANE ITSELF
# introduces during its run -- compared against a snapshot taken before the child ever
# starts -- never on dirt that merely pre-exists the worktree. The fixture's fake child
# writes to MLV_FIXTURE_DIRTY_TRACKED_PATH mid-run, without committing, simulating exactly
# the "I'll resume when the background job completes" shape this check exists to catch:
# HEAD never moves and the edit is never committed.
def test_dirty_tracked_worktree_introduced_by_editing_lane_is_ended_incomplete(fixture_tree):
    root=fixture_tree["root"]
    _seed_git_repo(root)
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    env["MLV_FIXTURE_DIRTY_TRACKED_PATH"]=str(root/"tracked.txt")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="ended-incomplete"
    assert q["complete"] is False
    assert q["workEvidence"]["reason"]=="dirty-worktree-no-commit"


def test_further_edit_of_already_dirty_tracked_file_is_ended_incomplete(fixture_tree):
    # Producer brief round 3, required case (sol minor / fable minor 2): a path that was
    # ALREADY dirty before the lane started, and that the lane edits AGAIN without staging or
    # committing either edit, must still flip the receipt -- even though the porcelain status
    # line for that path (' M tracked.txt') never changes text across either edit. Only a
    # per-path content-identity comparison (not a status-line comparison) can see this.
    root=fixture_tree["root"]
    _seed_git_repo(root)
    (root/"tracked.txt").write_text("dirty-before-the-lane-ever-ran\n",encoding="ascii")
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    env["MLV_FIXTURE_FURTHER_EDIT_TRACKED_PATH"]=str(root/"tracked.txt")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="ended-incomplete"
    assert q["complete"] is False
    assert q["workEvidence"]["reason"]=="dirty-worktree-no-commit"


def test_further_edit_of_already_dirty_tracked_path_with_space_and_non_ascii_name_is_ended_incomplete(fixture_tree):
    # Producer brief round 4, required case (sol + fable minor): round 3's parser read
    # `git status --porcelain` (no -z) and stripped one leading/trailing '"' per path -- git's
    # default quoting wraps a path in '"' and C-style-octal-escapes non-ASCII bytes whenever it
    # quotes at all, so Trim('"') alone cannot restore a path containing BOTH a space and a
    # non-ASCII character (a space alone needs no quoting; a non-ASCII byte alone gets quoted
    # AND escaped). `-z` disables quoting entirely, so the real path must round-trip exactly.
    # Exercises the exact "pre-dirty, then further edited" shape as the round-3 ASCII test
    # above, on a path this repo's real fleet-runs tree can plausibly contain.
    root=fixture_tree["root"]
    _seed_git_repo(root)
    tracked_name = "trac ked éè.txt"  # embedded space + non-ASCII (accented) characters
    tracked_path = root / tracked_name
    tracked_path.write_text("seed\n", encoding="utf-8")
    _git(root, "add", tracked_name)
    _git(root, "commit", "-q", "-m", "seed space/non-ASCII tracked file")
    # Pre-dirty it, uncommitted, before the lane ever starts.
    tracked_path.write_text("dirty-before-the-lane-ever-ran\n", encoding="utf-8")
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    env["MLV_FIXTURE_FURTHER_EDIT_TRACKED_PATH"]=str(tracked_path)
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="ended-incomplete"
    assert q["complete"] is False
    assert q["workEvidence"]["reason"]=="dirty-worktree-no-commit"


def test_untracked_only_dirt_does_not_trigger_dirty_no_commit(fixture_tree):
    root=fixture_tree["root"]
    _seed_git_repo(root)
    (root/"scratch.log").write_text("untracked scratch output\n",encoding="ascii")
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["workEvidence"]["reason"]!="dirty-worktree-no-commit"


def test_clean_git_worktree_is_still_marked_complete(fixture_tree):
    # The check must not misfire on the common healthy case: a git worktree with nothing
    # dirty at all, exercised through an editing lane so the gated code path actually runs.
    root=fixture_tree["root"]
    _seed_git_repo(root)
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["workEvidence"]["reason"]!="dirty-worktree-no-commit"
    assert q["failure"] is None


def _fsmonitor_daemon_watching(path):
    r=subprocess.run(["git","-C",str(path),"fsmonitor--daemon","status"],capture_output=True,text=True,timeout=30)
    return "is watching" in (r.stdout+r.stderr)


# LANE-FSMONITOR-PIN-AND-RETIRE-HARDENING-1 r2 (sol r1 blocker): the lane-end daemon stop used to sit BEFORE the receipt's own git calls, so the
# post-exit `rev-parse HEAD` / tracked-dirt `git status` started the daemon again and nothing stopped it. Shape: a linked worktree inheriting
# core.fsmonitor=true, extensions.worktreeConfig OFF (so the launch-time disable is skipped), an editing Claude lane without -RetireWorktree, HEAD unchanged.
def test_unchanged_head_editing_lane_leaves_no_fsmonitor_daemon_after_all_receipt_probes(fixture_tree):
    root=fixture_tree["root"]
    board=root/"board"; board.mkdir()
    _seed_git_repo(board)
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    hook=board/"tools"/"hooks"/"mlv-never-authorized.py"; hook.parent.mkdir(parents=True)
    hook.write_bytes((root/"tools"/"hooks"/"mlv-never-authorized.py").read_bytes())
    _git(board,"add","tools/hooks/mlv-never-authorized.py")
    _git(board,"commit","-q","-m","hook")
    wt=root/"lane-wt"
    _git(board,"-c","core.fsmonitor=false","worktree","add","-q","-b","lane",str(wt))
    _git(board,"config","core.fsmonitor","true")
    (root/"lane-fsmonitor.ps1").write_bytes((ROOT/"tools"/"coordination"/"lane-fsmonitor.ps1").read_bytes())
    cmd[cmd.index("-WorkDir")+1]=str(wt)
    try:
        r=subprocess.run(cmd,env=env,text=True,capture_output=True,timeout=90)
        assert r.returncode==0,(r.stdout,r.stderr)
        q=json.loads(receipt.read_text(encoding="utf-8"))
        assert q["state"]=="complete" and q["dirtyCheck"]=="clean", "the post-exit probes did not run: %s %s"%(q["state"],q["dirtyCheck"])
        assert not _fsmonitor_daemon_watching(wt), "a fsmonitor daemon is running in the lane worktree after the receipt's own git probes"
        assert q["fsmonitorStop"]["action"] in ("stopped","none"),q["fsmonitorStop"]
    finally:
        for p in (wt,board):
            subprocess.run(["git","-C",str(p),"fsmonitor--daemon","stop"],capture_output=True,timeout=30)


def test_pre_existing_tracked_dirt_unchanged_by_editing_lane_stays_complete(fixture_tree):
    # Producer brief round 2, required case: dirt that existed BEFORE the lane ever ran, and
    # that the lane's own run leaves byte-for-byte unchanged, must never flip a receipt -- only
    # dirt the lane itself introduces counts. The fixture's fake child touches nothing here (no
    # MLV_FIXTURE_DIRTY_TRACKED_PATH), so the pre-existing modification survives unchanged.
    root=fixture_tree["root"]
    _seed_git_repo(root)
    (root/"tracked.txt").write_text("dirty-before-the-lane-ever-ran\n",encoding="ascii")
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["workEvidence"]["reason"]!="dirty-worktree-no-commit"


def test_committed_work_with_leftover_tracked_dirt_stays_complete(fixture_tree):
    # Producer brief round 2, required case: pins the HEAD guard. The fixture's fake child
    # commits its edit (moving HEAD away from BaseSha) and then leaves a further,
    # still-uncommitted edit on top -- a regression that dropped the `headAfter -eq $BaseSha`
    # condition would misclassify this as dirty-worktree-no-commit (fable minor 4 / sol minor 3:
    # no prior test pinned this suppression direction).
    root=fixture_tree["root"]
    _seed_git_repo(root)
    cmd,env,receipt=prepare(fixture_tree,"normal",editing=True,allowed_tools="Read,Write,Edit")
    env["MLV_FIXTURE_COMMIT_TRACKED_PATH"]=str(root/"tracked.txt")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["workEvidence"]["reason"]!="dirty-worktree-no-commit"


def test_codex_lane_with_dirty_tracked_worktree_is_never_ended_incomplete_by_this_rule(fixture_tree):
    # Producer brief round 2, required case: the override is a Claude-only, -AllowEdits-only
    # concept ($InitialTrackedDirt is captured only when engine=='claude' and $AllowEdits) -- a
    # codex lane must never be forced into ended-incomplete by it, no matter how dirty the
    # tracked worktree is.
    root=fixture_tree["root"]
    _seed_git_repo(root)
    (root/"tracked.txt").write_text("dirty-tracked-file\n",encoding="ascii")
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["workEvidence"]["reason"]!="dirty-worktree-no-commit"


def test_read_only_claude_lane_with_dirty_tracked_worktree_is_never_ended_incomplete_by_this_rule(fixture_tree):
    # Producer brief round 2, required case: a read-only Claude lane can never move HEAD by
    # construction, so without the -AllowEdits gate this degenerated into "was the surrounding
    # checkout dirty" -- a fact outside a review lane's control (sol major 1 / fable minor 3:
    # the round-1 positive test for this check actually used a read-only lane).
    root=fixture_tree["root"]
    _seed_git_repo(root)
    (root/"tracked.txt").write_text("dirty-but-uncommitted\n",encoding="ascii")
    cmd,env,receipt=prepare(fixture_tree,"normal")
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q["workEvidence"]["reason"]!="dirty-worktree-no-commit"


# LANE-LAUNCH-NO-CHILD-TYPED-1: a claude lane whose child is never created (the contained host does not
# produce the child control file inside the 10 s control window) used to be receipted as
# state=ended-incomplete, timedOut=true, failure=null -- indistinguishable from a round that ran and
# stopped (5 receipts in 3 days, 11-48 s into a 2400-7200 s budget). It is now failure=launch-no-child.
def _no_child_launch_mutation(text):
    # The host's pwsh cold start stands in for the loaded machine; the 10 s control window is shortened
    # so the real code path (contained-child-start-timeout) is reached inside a test budget.
    old = "$line=[Console]::In.ReadLine(); if([string]::IsNullOrWhiteSpace($line)){throw 'launch-frame-missing'}"
    assert text.count(old) == 1
    text = text.replace(old, "Start-Sleep -Seconds 6\n" + old)
    return _shorten_child_start_window(text, 1500.0)


# LANE-CONTAINED-CHILD-START-DEADLINE-1: the window is the named $CONTAINED_CHILD_START_WINDOW_MS (it was a fixed 10 s literal).
def _shorten_child_start_window(text, ms):
    old = "$CONTAINED_CHILD_START_WINDOW_MS = 45000.0"
    assert text.count(old) == 1, "the child-start window constant has moved; update this fixture mutation"
    return text.replace(old, "$CONTAINED_CHILD_START_WINDOW_MS = %s" % ms)


def _host_delays_launch_frame(seconds):
    # The host's slowness stands in for a loaded machine: it reads the launch frame (and so writes child.json) `seconds` late.
    def mutation(text):
        old = "$line=[Console]::In.ReadLine(); if([string]::IsNullOrWhiteSpace($line)){throw 'launch-frame-missing'}"
        assert text.count(old) == 1
        return text.replace(old, "Start-Sleep -Seconds %d\n" % seconds + old)
    return mutation


def test_child_start_window_is_a_named_bounded_value_of_at_least_45_seconds():
    text = CANDIDATE.read_text(encoding="utf-8")
    m = re.search(r"^\$CONTAINED_CHILD_START_WINDOW_MS = (\d+(?:\.\d+)?)\s*$", text, re.M)
    assert m, "the named child-start window is gone"
    assert float(m.group(1)) >= 45000.0
    # still bounded by the lane's own budget at the call site (never an unbounded wait)
    assert "[math]::Min($sw.Elapsed.TotalMilliseconds + $CONTAINED_CHILD_START_WINDOW_MS, $TimeoutSec * 1000.0)" in text
    assert text.count("contained-child-start-timeout") >= 1


def test_host_that_writes_child_json_12_seconds_late_still_launches(fixture_tree):
    # PR 726 r2/r2b: a loaded host wrote the child control file after the old fixed 10 s window and the launch was booked
    # launch-no-child with promptDelivered=false although the host was only slow.
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=_host_delays_launch_frame(12))
    r=run_lane(cmd,env)
    assert r.returncode==0,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="complete" and q["complete"] is True
    assert q.get("failure") is None and "launchNoChild" not in q
    assert q["containment"]["promptDelivered"] is True and q["containment"]["childPid"] is not None


def test_host_that_never_writes_child_json_still_fails_by_the_window_with_the_same_cause(fixture_tree):
    # The wait stays bounded: a host that never produces the child is reaped at the window and booked with the unchanged cause.
    def mutation(text):
        return _shorten_child_start_window(_host_delays_launch_frame(25)(text), 3000.0)
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=mutation)
    r=run_lane(cmd,env)
    assert r.returncode==127,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["failure"]=="launch-no-child" and q["timedOut"] is False and q["durationSec"]<20
    assert q["launchNoChild"]["cause"]=="contained-child-start-timeout"
    assert q["containment"]["promptDelivered"] is False and q["containment"]["childPid"] is None
    assert not (fixture_tree["root"]/"child.json").exists()


def test_child_never_created_is_typed_launch_no_child_not_a_timeout(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=_no_child_launch_mutation)
    r=subprocess.run(cmd,env=env,text=True,capture_output=True,timeout=40)
    assert r.returncode==127,(r.stdout,r.stderr)   # launch failure, not 124 (timed out)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["timeoutSec"]==30 and q["durationSec"]<30, "the lane's own deadline must NOT have passed"
    assert q["failure"]=="launch-no-child"
    assert q["state"]=="failed" and q["complete"] is False
    assert q["timedOut"] is False and q["processEnded"] is False
    c=q["containment"]
    assert c["childPid"] is None and c["promptDelivered"] is False and c["jobAssigned"] is True
    assert not (fixture_tree["root"]/"child.json").exists()
    cap=q["launchNoChild"]
    assert cap["hostPid"]==c["ownerPid"]
    assert cap["hostExitedBeforeRunnerAction"] is False   # the host was alive and silent, then reaped by the runner
    assert cap["captureError"] is None and "hostStderrHead" in cap and "hostExitCode" in cap
    wait_absent({"pid":c["ownerPid"],"createdUtc":c["ownerCreatedUtc"]})


def test_ran_and_timed_out_lane_keeps_ended_incomplete_unchanged(fixture_tree):
    # CONTROL for the test above: a lane whose child DID run and then hit its deadline is still
    # ended-incomplete / timedOut / exit 124 with failure null and no launchNoChild block.
    cmd,env,receipt=prepare_timeout_after_ready(fixture_tree)
    r=run_lane(cmd,env)
    assert r.returncode==124,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="ended-incomplete" and q["timedOut"] is True and q["failure"] is None
    assert q["containment"]["childPid"] is not None
    assert "launchNoChild" not in q


def test_exhausted_budget_before_child_stays_a_timeout_not_launch_no_child(fixture_tree):
    # CONTROL: the lane's OWN deadline really passed (-TimeoutSec 0): that is a timeout and must not be retyped.
    cmd,env,receipt=prepare(fixture_tree,"normal")
    cmd[cmd.index("-TimeoutSec")+1]="0"
    r=run_lane(cmd,env)
    assert r.returncode==124,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["timedOut"] is True and q["failure"] is None and "launchNoChild" not in q


# LANE-LAUNCH-NO-CHILD-TYPED-1 r2 (catalogue row C-01, sol r1 BLOCKER): the OTHER no-child path. A contained
# host that EXITS before creating the child (live: PLAYBACK-LJ92-DECODE-THROUGHPUT-1 r3, 2.2 s in, exit 1,
# stderr never captured) was receipted as failure='contained-host-exited-before-child: 1', untyped.
def _host_startup_failure_mutation(text):
    # Real host failure: the host reads the launch frame, then dies while starting the child, exactly as
    # a missing/unstartable claude executable would (ErrorActionPreference=Stop -> stderr + exit 1).
    old = "$child=[Diagnostics.Process]::Start($p);"
    assert text.count(old) == 1
    return text.replace(old, "throw 'fixture-startup-failure: claude executable could not start';" + old)


def test_host_exiting_before_child_is_typed_launch_no_child_with_exit_and_stderr(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=_host_startup_failure_mutation)
    r=subprocess.run(cmd,env=env,text=True,capture_output=True,timeout=40)
    assert r.returncode==127,(r.stdout,r.stderr)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["failure"]=="launch-no-child",q["failure"]
    assert q["state"]=="failed" and q["complete"] is False and q["timedOut"] is False
    c=q["containment"]
    assert c["childPid"] is None and c["promptDelivered"] is False
    assert not (fixture_tree["root"]/"child.json").exists()
    cap=q["launchNoChild"]
    assert cap["hostPid"]==c["ownerPid"] and cap["captureError"] is None
    assert cap["hostExitedBeforeRunnerAction"] is True and cap["hostExitCode"]==1
    assert "fixture-startup-failure" in cap["hostStderrHead"]
    # nothing is lost: the pre-r2 failure text survives as the cause
    assert cap["cause"]=="contained-host-exited-before-child: 1"
    assert cap["causeType"]=="RuntimeException"


# LANE-LAUNCH-NO-CHILD-TYPED-1 r3 (catalogue row C-02, sol r2 BLOCKER): the deadline exclusion must hold on EVERY
# no-child path, not only TimeoutException. Absent control file + an exited host (code 1) + elapsed >= TimeoutSec:
# the host-exit branch used to be evaluated before the deadline and the RuntimeException bypassed the elapsed guard.
def _host_exit_after_deadline_mutation(text):
    text = _host_startup_failure_mutation(text)
    # The runner is held (deterministically, no race) past the lane's own deadline while the host dies, so the
    # loop sees HasExited=true, control file absent, elapsed >= TimeoutSec -- the exact state sol reproduced.
    old = "        if ($proc.HasExited) { throw \"contained-host-exited-before-child: $($proc.ExitCode)\" }"
    assert text.count(old) == 1
    return text.replace(old, "        Start-Sleep -Seconds 6\n" + old)


def test_host_exit_after_the_lane_deadline_stays_a_timeout_not_launch_no_child(fixture_tree):
    cmd,env,receipt=prepare(fixture_tree,"normal",mutation=_host_exit_after_deadline_mutation)
    cmd[cmd.index("-TimeoutSec")+1]="5"
    r=subprocess.run(cmd,env=env,text=True,capture_output=True,timeout=60)
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["durationSec"]>=5, "precondition: the lane's own deadline must have passed"
    assert q["failure"]!="launch-no-child",q["failure"]
    assert "launchNoChild" not in q
    assert q["timedOut"] is True
    assert r.returncode==124,(r.returncode,r.stdout,r.stderr)
    assert q["containment"]["childPid"] is None and q["containment"]["promptDelivered"] is False


def test_lane_run_timeout_fails_naming_the_command_and_the_budget():
    # CI-FLAKE-LANE-CONTAINMENT-READ-ONLY-ARGV-TIMEOUT-1: a stalled launch must still FAIL, loudly, and say which
    # command and which budget -- not surface as a bare TimeoutExpired, and not be skipped or retried.
    with pytest.raises(AssertionError) as caught:
        run_lane([sys.executable, "-c", "import time; time.sleep(30)"], dict(os.environ), timeout=1)
    message = str(caught.value)
    assert "1 s budget" in message and "LANE_RUN_TIMEOUT_SEC" in message and "time.sleep(30)" in message
    assert isinstance(caught.value.__cause__, subprocess.TimeoutExpired)


def test_lane_runs_share_one_named_budget_that_outlasts_a_cold_first_launch():
    # The hosted failures were a 20 s bound hit by the first pwsh launch of the file. Guard the budget (it must stay
    # above that bound and above the 30 s the fixture gives the lane itself) and the call shape (a prepare()-built
    # lane run with a bare 10-30 s literal is the regression).
    assert LANE_RUN_TIMEOUT_SEC >= 60
    source = Path(__file__).read_text(encoding="utf-8")
    bare = re.findall(r"subprocess\.run\(\s*(?:cmd|_with_prompt_file\([^)]*\)),\s*env=env[^)]*timeout=(?:10|15|20|30)\b", source)
    assert bare == [], bare


# ====================================================================================================================
# LANE-MODEL-CURRENCY-SOL-6-2-1 r11: the r10 verdict of sol on PR #998 (review-pr998-sol-r10). One section, F1..F8 + H2.
# ====================================================================================================================
PROMOTER_SOURCE = ROOT / "tools" / "coordination" / "Promote-CodexPin.ps1"


def _mklink_junction(link, target):
    made = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True, text=True)
    assert made.returncode == 0, (made.stdout, made.stderr)


def test_r11_f1_a_pin_file_that_is_a_junction_to_the_evidence_dir_is_refused_not_moved_into_it(tmp_path):
    # r10 verdict INV-4, its input: -PinFile C:\...\alias where alias is a directory junction to -EvidenceDir. The physical parent walk
    # started at the PARENT of alias, found nothing, and the final Move-Item treated the leaf as a container: the staged pin went INTO the
    # evidence dir and the run reported success while -PinFile was still a directory. The pin is a FILE: an existing directory is exit 2.
    ev_dir = tmp_path / "evidence"; ev_dir.mkdir(); alias = tmp_path / "alias"
    _mklink_junction(alias, ev_dir)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=alias, read_evidence=False)
    assert code == 2, log
    assert "is an existing directory" in log, log
    assert list(ev_dir.iterdir()) == [], "nothing may be written into the evidence dir by a refused promotion"


def test_r11_f1_a_pin_file_that_names_an_existing_plain_directory_is_refused(tmp_path):
    folder = tmp_path / "adir"; folder.mkdir()
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=folder, read_evidence=False)
    assert code == 2 and "is an existing directory" in log, log
    assert list(folder.iterdir()) == []


def _free_drive_letter():
    for letter in "ZYXWVUTSRQPONMLKJIHGFED":
        if not os.path.exists(letter + ":\\"):
            return letter
    return None


@pytest.mark.parametrize("shape", ["inside-evidence", "outside-evidence"])
def test_r11_f1_a_pin_on_a_subst_drive_is_judged_by_where_that_drive_really_is(tmp_path, shape):
    # r10 verdict INV-4, its input: R: maps to <evidence>\sub and -PinFile is R:\codex-pin.json. A SUBST drive is not a link: the walk
    # stopped at 'R:\' and never saw the evidence ancestor, so the pin sat physically inside the evidence scratch. The operating system's own
    # final path for the pin's directory (GetFinalPathNameByHandle) resolves it. The outside shape is the control: it still promotes.
    letter = _free_drive_letter()
    if letter is None:
        pytest.skip("no free drive letter for SUBST on this host")
    ev_dir = tmp_path / "evidence"; sub = ev_dir / "sub"; sub.mkdir(parents=True)
    other = tmp_path / "pin-home"; other.mkdir()
    target = sub if shape == "inside-evidence" else other
    made = subprocess.run(["subst", f"{letter}:", str(target)], capture_output=True, text=True)
    if made.returncode != 0:
        pytest.skip(f"subst is unavailable here: {made.stdout} {made.stderr}")
    try:
        code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=Path(f"{letter}:\\codex-pin.json"), read_evidence=(shape == "outside-evidence"))
    finally:
        subprocess.run(["subst", f"{letter}:", "/d"], capture_output=True)
    if shape == "inside-evidence":
        assert code == 2 and "inside -EvidenceDir" in log, log
        assert not (sub / "codex-pin.json").exists()
        assert "[promote-codex-pin] install" not in log and "[promote-codex-pin] version" not in log, log
    else:
        assert code == 0, log
        assert (other / "codex-pin.json").exists()


@pytest.mark.parametrize("leaf", ["NUL.json", "nul", "Aux.txt", "com1.json", "LPT9", "CON", "prn.x.y", "conin$", "COM\u00b2.json",
                                  "pin.json.", "pin.json "])
def test_r11_f2_a_models_cache_naming_a_dos_device_or_a_stripped_spelling_is_refused_before_any_side_effect(tmp_path, leaf):
    # r10 verdict INV-4, its input: -ModelsCache C:\...\NUL.json. A device name passed every lexical check and reached the resolver; Win32 also
    # strips a trailing dot or space. exit 2 before anything is written.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", extra_args=["-ModelsCache", str(tmp_path) + "\\" + leaf], read_evidence=False)
    assert code == 2 and "-ModelsCache" in log, log
    assert ("reserved DOS device name" in log) or ("ends with a dot or a space" in log), log
    assert not pin.exists() and not (tmp_path / "evidence").exists()


@pytest.mark.parametrize("leaf", ["console.json", "nulls.json", "com10.json", "lpt.json", "aux1", "my.nul.json", ".nul"])
def test_r11_f2_control_names_that_only_resemble_a_device_still_pass_the_path_gate(tmp_path, leaf):
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", extra_args=["-ModelsCache", str(tmp_path) + "\\" + leaf])
    assert code == 0, log


def test_r11_f2_a_pin_file_that_is_a_dos_device_is_refused(tmp_path):
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=tmp_path / "NUL.json", read_evidence=False)
    assert code == 2 and "-PinFile" in log and "reserved DOS device name" in log, log


_R11_REMAINING_HARNESS = r"""
param([string]$Src, [string]$PairsJson)
$ErrorActionPreference = 'Stop'; Set-StrictMode -Version Latest
$tokens = $null; $errs = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Src, [ref]$tokens, [ref]$errs)
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Get-RemainingMs' }, $true)
if ($null -eq $fn) { throw 'Get-RemainingMs is not defined in the promoter' }
. ([scriptblock]::Create($fn.Extent.Text))
$inv = [cultureinfo]::InvariantCulture
$out = foreach ($pair in (ConvertFrom-Json $PairsJson)) { Get-RemainingMs ([double]::Parse($pair[0], $inv)) ([double]::Parse($pair[1], $inv)) }
ConvertTo-Json -Compress -InputObject @($out)
"""


def test_r11_f3_promoter_remaining_wait_is_the_exact_floor_of_what_is_left_on_both_sides_of_the_bound(tmp_path):
    # TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1 (promoter) + a differential test against an exact oracle (fractions.Fraction).
    # r10 verdict INV-2: the waits subtracted the TRUNCATED ElapsedMilliseconds, so 999.8 ms into a 1000 ms budget granted a 1 ms wait with
    # 0.2 ms left (and the cleanup drain used the same arithmetic). Get-RemainingMs is the floor of the exact remainder, clamped to 0..Int32.
    # Swept: every wait budget the promoter uses (1 s, 0.5 s as a cleanup-style 10 s budget scaled down, one day, 1 ms) against elapsed
    # values from 3 ms before the bound to 3 ms after it in 0.05 ms steps, plus 200 seeded random pairs.
    import random
    from fractions import Fraction
    from math import floor
    limits = [1000.0, 10000.0, 86400000.0, 1.0, 250.0]
    pairs = []
    for limit in limits:
        for step in range(-60, 61):
            pairs.append((limit, limit - step * 0.05))
    rng = random.Random(1129)
    for _ in range(200):
        limit = float(rng.choice([1, 30, 1000, 10000, 600000, 86400000]))
        pairs.append((limit, limit - rng.uniform(-5.0, 5.0)))
    harness = tmp_path / "remaining.ps1"; harness.write_text(_R11_REMAINING_HARNESS, encoding="ascii")
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Src", str(PROMOTER_SOURCE), "-PairsJson",
                           json.dumps([[repr(a), repr(b)] for a, b in pairs])], capture_output=True, text=True, timeout=300)
    assert done.returncode == 0, (done.stdout[-1500:], done.stderr[-1500:])
    got = json.loads(done.stdout)
    assert len(got) == len(pairs)
    old_disagrees = 0
    bad = []
    for (limit, elapsed), value in zip(pairs, got):
        exact = Fraction(limit) - Fraction(elapsed)
        expected = 0 if exact < 0 else min(2147483647, floor(exact))
        if value != expected:
            bad.append((limit, elapsed, value, expected))
        # the r10 arithmetic: max(0, limit - truncated elapsed ms)
        old = max(0, int(limit) - (int(elapsed) if elapsed >= 0 else -int(-elapsed)))
        if old != expected:
            old_disagrees += 1
    assert not bad, bad[:5]
    assert old_disagrees > 50, "the swept inputs must discriminate the r10 arithmetic (999.8 ms into 1000 ms)"
    assert 0 in got and any(v > 0 for v in got), "both sides of the bound were exercised"


def test_r11_f3_the_promoter_derives_every_wait_from_the_exact_remainder_never_from_truncated_elapsed_milliseconds():
    code_lines = [l for l in PROMOTER_SOURCE.read_text(encoding="utf-8").splitlines() if not l.lstrip().startswith("#")]
    assert [l for l in code_lines if "ElapsedMilliseconds" in l] == []
    assert len([l for l in code_lines if "Get-RemainingMs " in l]) >= 4


def test_r11_f6_a_transcript_with_a_successful_and_a_rejected_exec_is_refused_and_never_published(tmp_path):
    # r10 verdict INV-7, its input: exit 0 with one ' succeeded in 5ms:' and one 'Failed to create unified exec process'. The producer
    # published 'EXEC_OK ok=1 rejected=1' and the hosted provenance guard (rejected=0 only) then rejected its own pin.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", {"MLV_FAKE_CODEX_REJECT_TOO": "1"})
    assert code == 14, log
    probe = step["exec-probe:fake-model"]
    assert probe["outcome"] == "FAILED: EXEC_MIXED", probe["outcome"]
    assert probe["execOkCount"] >= 1 and probe["execRejectedCount"] >= 1, probe
    assert not pin.exists()


def test_r11_f6_every_exec_record_the_promoter_publishes_satisfies_the_hosted_provenance_guard(tmp_path):
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny")
    assert code == 0, log
    record = json.loads(pin.read_text(encoding="utf-8"))["gate"]["execProbe"]
    assert re.fullmatch(_EXEC_PROBE_RECORD + "fake-model", record), record


@pytest.mark.parametrize("name_json", ['[{"name":7}]', '[{"name":true}]', '[{"name":["node_repl"]}]', '[{"name":null}]', '[{"name":{"a":1}}]'])
def test_r11_f7_the_promoter_refuses_an_mcp_server_name_that_is_not_a_json_string(tmp_path, name_json):
    # r10 verdict INV-6: [string]7, [string]$true and [string]@('node_repl') cast into names the pattern accepted.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", {"MLV_FAKE_CODEX_MCP_JSON": name_json})
    assert code == 17, log
    assert step["mcp-list"]["outcome"].startswith("FAILED: unusable server name"), step["mcp-list"]
    assert not any(n.startswith("exec-probe:") for n in step) and not pin.exists()


def test_r11_f7_a_scalar_probed_models_is_not_a_one_model_list(fixture_tree):
    # r10 verdict INV-6: a pin with "probedModels": "gpt-6-sol" (a string, not an array) kept the matching executable pinned.
    pin = {"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": "gpt-6-sol"}
    cmd, env, receipt, pinned = _pin_case(fixture_tree, pin=pin)
    env["MLV_FIXTURE_CODEX_VERSION"] = "1.2.3"
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert q["codexExe"]["pinState"] == "PIN_MODEL_UNPROBED" and q["codexExe"]["probedModels"] == [], q["codexExe"]
    assert not (fixture_tree["root"] / "via.txt").exists(), "the pinned exe must not run a model the pin never listed"


def test_r11_f3_a_resolver_whose_job_assignment_ends_past_its_deadline_is_never_resumed(fixture_tree):
    # r10 verdict INV-2, its input: the assignment completes after the resolver's deadline. The launcher checked the clock BEFORE the start and
    # the resume happened inside it, so the resolver ran past its deadline. The deadline now travels into MlvSuspendedChild.Start and is read
    # between the assignment and the resume; a child still suspended at it is terminated and never runs (the marker is never written).
    assign = 'if (!AssignProcessToJobObject(job, pi.hProcess)) throw new Win32Exception(Marshal.GetLastWin32Error(), "AssignProcessToJobObject");'
    needle = "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 30000"
    def mutation(text):
        assert text.count(assign) == 1 and text.count(needle) == 1, "the suspended start moved; update this fixture mutation"
        return text.replace(needle, "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 1000").replace(assign, assign + "\n      System.Threading.Thread.Sleep(1600);")
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    marker = fixture_tree["root"] / "resolver-ran.txt"
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text("open(%r, 'w').write('ran')\n" % str(marker), encoding="utf-8")
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and "codex-tier-resolution-failed" in (q["failure"] or "") and "timed out" in q["failure"], (q.get("failure"), r.stdout[-1500:])
    # The typed reason names WHERE the deadline was caught: before the resume. (The r10 launcher resumed the child and only then found the
    # wait budget spent, so its failure read 'resolver timed out after ...' and the resolver had already been released to run.)
    assert "before the suspended child was resumed" in q["failure"], q["failure"]
    time.sleep(2)
    assert not marker.exists(), "the resolver ran although its deadline had passed before it was resumed"


def test_r11_a3_a_resolver_is_not_even_created_when_the_deadline_passes_during_pipe_setup(fixture_tree):
    # Adversary A3 (pass on 93688add), its input: the launcher is descheduled during the pipe setup, after the start was entered with time
    # left. The deadline is read again immediately before CreateProcess; nothing is created once it has passed.
    check = 'if (clock.Elapsed.TotalMilliseconds >= deadlineMs) throw new TimeoutException("the deadline passed before the child was created");'
    needle = "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 30000"
    def mutation(text):
        assert text.count(check) == 1 and text.count(needle) == 1, "the pre-create check moved; update this fixture mutation"
        return text.replace(needle, "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 1000").replace(check, "System.Threading.Thread.Sleep(1600);\n      " + check)
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    marker = fixture_tree["root"] / "resolver-ran.txt"
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text("open(%r, 'w').write('ran')\n" % str(marker), encoding="utf-8")
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and "before the child was created" in (q["failure"] or ""), (q.get("failure"), r.stdout[-1500:])
    time.sleep(1.5)
    assert not marker.exists()


def test_r11_a2_the_resolver_deadline_is_read_on_the_lane_clock_with_no_second_sample(fixture_tree):
    # Adversary A2, its input (a launcher descheduled between the two samples that the old timestamp conversion took): the start receives the
    # lane's own Stopwatch and DeadlineMs, so there is no conversion left to go stale. Pinned structurally on the launcher text.
    text = CANDIDATE.read_text(encoding="utf-8")
    assert "[MlvSuspendedChild]::Start($PythonExe, [string[]]$resolverArgs, $resolverCwd, $resolverJob, $Clock, $DeadlineMs)" in text
    assert "resolverDeadlineTs" not in text and "deadlineTimestamp" not in text


def test_r11_a5_a_stream_over_the_cap_observed_after_the_lane_deadline_is_the_lane_timeout(fixture_tree):
    # Adversary A5, its input: with the lane deadline binding, the child's output crossed the cap while the launcher was descheduled past the
    # deadline. The cap refusal used to win the race against the expiry check. The cap is mutated to 1 character and the launcher is delayed
    # past a 2 s lane deadline after the probe started: the answer is the lane's timeout (124), never 'exceeded the ... character cap'.
    cap = "$CODEX_MCP_LIST_STREAM_CAP_CHARS = 1048576"
    started = "        $listProc.StandardInput.Close()\n"
    def mutation(text):
        assert text.count(cap) == 1 and text.count(started) == 1, "the MCP probe moved; update this fixture mutation"
        return text.replace(cap, "$CODEX_MCP_LIST_STREAM_CAP_CHARS = 1").replace(started, started + "        Start-Sleep -Milliseconds 2600\n")
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    cmd[cmd.index("-TimeoutSec") + 1] = "2"
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode == 124 and "character cap" not in (q["failure"] or "") and "codex-mcp-list-unreadable" not in (q["failure"] or ""), (r.returncode, q.get("failure"))


def test_r11_a4_the_initial_pin_version_probe_is_bounded_by_the_lane_budget_not_by_its_own_fifteen_seconds(fixture_tree):
    # Adversary A4, its input: -TimeoutSec 1 and a pinned shim whose --version answers late. The check runs before the lane's stopwatch exists, so
    # the probe got its own 15 s and a late answer pinned the CLI. It is now bounded by min(15 s, -TimeoutSec): the late answer is no answer.
    anchor = "        if ($vProc.ExitCode -ne 0) { return $null }\n"
    def mutation(text):
        assert text.count(anchor) == 1, "the version probe moved; update this fixture mutation"
        return text.replace(anchor, anchor + "        Start-Sleep -Milliseconds 1600\n")
    cmd, env, receipt, pinned = _pin_case(fixture_tree, extra_mutation=mutation)
    cmd[cmd.index("-TimeoutSec") + 1] = "1"
    env["MLV_FIXTURE_CODEX_VERSION"] = "1.2.3"
    subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=120)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["codexExe"]["pinState"] != "PINNED", q["codexExe"]


def test_r11_a1_a_pin_file_that_is_an_ancestor_of_the_evidence_dir_is_refused_before_anything_is_created(tmp_path):
    # Adversary A1, its input: -PinFile C:\fixture\pins (absent) with -EvidenceDir C:\fixture\pins\evidence. The pin passed every check, the
    # evidence dir then created the directory the pin names, and the staged pin was moved INTO it under its temporary name: exit 0.
    pins = tmp_path / "pins"
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=pins, evidence_arg=str(pins / "evidence"), read_evidence=False)
    assert code == 2 and "ancestor" in log, log
    assert not pins.exists(), "nothing may be created by a refused promotion"


def test_r11_a1_the_pin_publication_never_moves_a_file_into_a_directory_named_by_the_pin(tmp_path):
    # The backstop for a spelling the text compare cannot see: the publication is File.Move with overwrite, which throws for a directory
    # destination (Move-Item moved INTO it). Here the destination is made a directory between the staging and the move.
    pins = tmp_path / "pins-dir"
    promoter = _promoter_copy_with(tmp_path, "New-Item -ItemType Directory -Force -Path $PinFile | Out-Null; " + _PIN_MOVE)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=pins, promoter=promoter)
    assert code == 16 and "pin write failed" in log, log
    assert not list(pins.iterdir()), "the staged pin must not have been moved into the directory"


_R11_CLEANUP_HARNESS = r'''param([string]$Promoter, [string]$Py, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
$remainingFn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Get-RemainingMs' }, $true)
. ([scriptblock]::Create($remainingFn.Extent.Text))
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Invoke-Bounded' }, $true)
$stmt = '$cleanup = [System.Diagnostics.Stopwatch]::StartNew()'
$text = $fn.Extent.Text.Replace($stmt, $stmt + '; Start-Sleep -Milliseconds 1300')
if ($text -ceq $fn.Extent.Text) { throw 'the cleanup stopwatch statement moved' }
. ([scriptblock]::Create($text))
$CLEANUP_BUDGET_SEC = 1
function Add-Step { }
function Stop-Promotion([int]$Code, [string]$Why) { throw "Stop-Promotion $Code $Why" }
$threw = $null; $run = $null
try { $run = Invoke-Bounded -Step 'late-cleanup' -Exe $Py -ArgList @('-c', 'import time; time.sleep(30)') -Cwd (Split-Path -Parent $Out) -TimeoutSec 1 } catch { $threw = $_.Exception.Message }
[System.IO.File]::WriteAllText($Out, ([ordered]@{ threw = $threw; ran = ($null -ne $run) } | ConvertTo-Json -Compress))
'''


def test_r11_a7_an_exit_observed_after_the_cleanup_budget_is_expiry_not_success(tmp_path):
    # Adversary A7, its input: the promoter is suspended between the cleanup stopwatch's start and the exit wait, so the exit is observed after
    # the 1 s budget (scaled down from 10 s). The wait is the remainder, and an exit observed at or after the budget is exit-wait-expired.
    harness = tmp_path / "cleanup.ps1"; harness.write_text(_R11_CLEANUP_HARNESS, encoding="ascii")
    out = tmp_path / "cleanup.json"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER_SOURCE), "-Py", sys.executable,
                           "-Out", str(out)], capture_output=True, text=True, timeout=120)
    assert done.returncode == 0, (done.stdout, done.stderr)
    row = json.loads(out.read_text(encoding="utf-8"))
    assert row["threw"] is not None and "Stop-Promotion 20" in row["threw"] and "exit-wait-expired" in row["threw"], row


def test_r11_f3_a_resolver_result_accepted_only_after_the_deadline_is_refused(fixture_tree):
    # r10 verdict INV-2, its input: valid resolver JSON drains in time but parsing ends after the deadline. The sleep is injected after the
    # drain check and before the result checks; the clock is read once more as the last step before the result is returned.
    needle = "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 30000"
    anchor = "    if (-not (Test-CodexFetchedAtStamp $stjText['fetchedAt'])) {\n"
    def mutation(text):
        assert text.count(needle) == 1 and text.count(anchor) == 1, "the resolver result checks moved; update this fixture mutation"
        return text.replace(needle, "$CODEX_TIER_RESOLVER_TIMEOUT_MS = 5000").replace(anchor, "    Start-Sleep -Milliseconds 5500\n" + anchor)
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and "codex-tier-resolution-failed" in (q["failure"] or "") and "after the deadline" in q["failure"], (q.get("failure"), r.stdout[-1500:])


def test_r11_f3_a_version_banner_decoded_after_the_probe_deadline_is_no_answer(fixture_tree):
    # r10 verdict INV-2, its input: a valid 'codex-cli <v>' banner, decoded after the version probe's deadline. The probe's budget is 3 s here
    # and the injected delay (after the last deadline check, before the banner is read) is 3.5 s, so the pin must NOT read as PINNED.
    old = "[math]::Min(15000.0, $TimeoutSec * 1000.0)"
    anchor = "        if ($vProc.ExitCode -ne 0) { return $null }\n"
    def mutation(text):
        assert text.count(old) == 1 and text.count(anchor) == 1, "the version probe moved; update this fixture mutation"
        return text.replace(old, "[math]::Min(3000.0, $TimeoutSec * 1000.0)").replace(anchor, anchor + "        Start-Sleep -Milliseconds 3500\n")
    cmd, env, receipt, pinned = _pin_case(fixture_tree, extra_mutation=mutation)
    env["MLV_FIXTURE_CODEX_VERSION"] = "1.2.3"
    r = subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=120)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["codexExe"]["pinState"] == "PIN_VERSION_MISMATCH", (q["codexExe"], r.stdout[-1200:])
    assert not (fixture_tree["root"] / "via.txt").exists(), "a version answered after its deadline must not pin the lane"


def test_r11_f4_the_mcp_probe_names_the_budget_that_expired_across_both_clocks_and_both_orders(tmp_path):
    # TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1 for the MCP expiry class, driven through the REAL Get-CodexMcpDisableArgs (parsed out of
    # Invoke-Lane.ps1) with a child that answers after childMs. r10 verdict INV-1: expiry was classified from process and pipe state, so a
    # 900 s lane whose probe ran past its own 60 s cap read as the LANE's timeout, and a 2 s lane with the probe still running read as an
    # unreadable listing. Now: lane deadline <= probe deadline -> launch-budget-exhausted (lane timeout); probe cap earlier -> the probe's own
    # refusal. Swept: the child's answer time 0-800 ms and the launcher's deschedule 0-800 ms (100 ms steps) against a 400 ms probe deadline,
    # for a lane deadline equal to it (the lane binds) and 600 ms later (the probe cap binds): 36 points, both classes, both sides of the bound.
    points = []
    for lane_ms in (400, 1000):
        points += [{"descheduleMs": 0, "childMs": c, "deadlineMs": 400, "laneMs": lane_ms} for c in range(0, 801, 100)]
        points += [{"descheduleMs": s, "childMs": 0, "deadlineMs": 400, "laneMs": lane_ms} for s in range(0, 801, 100)]
    harness = tmp_path / "sweep.ps1"; harness.write_text(_R10_A1_SWEEP_HARNESS, encoding="ascii")
    lane_src = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Src", str(lane_src), "-Py", sys.executable,
                           "-Dir", str(tmp_path), "-PointsJson", json.dumps(points)], capture_output=True, text=True, timeout=600)
    assert done.returncode == 0, (done.stdout[-2000:], done.stderr[-2000:])
    rows = json.loads(done.stdout)
    assert len(rows) == len(points) == 36
    bad = []
    for row, point in zip(rows, points):
        if row["accepted"]:
            if not (row["answeredSec"] is not None and row["answeredSec"] < row["deadlineSec"]):
                bad.append(("accepted-after-deadline", row))
            continue
        lane_binds = point["laneMs"] <= point["deadlineMs"]
        if lane_binds and "launch-budget-exhausted" not in row["error"]:
            bad.append(("lane budget expired but the answer is not the lane timeout", row))
        if not lane_binds and not ("codex-mcp-list-unreadable" in row["error"] and "probe budget" in row["error"] and "launch-budget-exhausted" not in row["error"]):
            bad.append(("probe cap expired on a lane with time left but the answer is not the probe's own refusal", row))
    assert not bad, bad[:5]
    refused = [(p["laneMs"] <= p["deadlineMs"]) for r_, p in zip(rows, points) if not r_["accepted"]]
    assert True in refused and False in refused, "both classes of expiry were exercised"
    assert any(r_["accepted"] for r_ in rows), "the in-budget side of the bound was exercised"


_R11_HANDLE_HARNESS = r"""
param([string]$Src, [string]$Dir, [int]$Stage, [string]$Mode)
$ErrorActionPreference = 'Stop'; Set-StrictMode -Version Latest
$text = Get-Content -LiteralPath $Src -Raw
foreach ($m in [regex]::Matches($text, "(?s)Add-Type -TypeDefinition @'\r?\n(.*?)\r?\n'@")) {
    foreach ($cls in @('MlvLaneJob', 'MlvSuspendedChild')) {
        if ($m.Groups[1].Value.Contains("class $cls") -and -not ("$cls" -as [type])) { Add-Type -TypeDefinition $m.Groups[1].Value }
    }
}
$job = [MlvLaneJob]::CreateKillOnClose()
$marker = Join-Path $Dir 'child-ran.txt'
$cmdExe = Join-Path $env:SystemRoot 'System32\cmd.exe'
$clock = [System.Diagnostics.Stopwatch]::StartNew()
# r11 (adversary A2): the deadline is a millisecond point on the CALLER'S OWN stopwatch, read between creation and resume on that same clock.
$deadline = if ($Mode -eq 'past') { -1.0 } elseif ($Mode -eq 'create') { 0.0 } else { 3600000.0 }
[MlvSuspendedChild]::CloseLog = [System.Collections.Generic.List[long]]::new()
[MlvSuspendedChild]::FailAtStage = $Stage
$threw = $null; $kind = $null; $child = $null
try { $child = [MlvSuspendedChild]::Start($cmdExe, [string[]]@('/c', 'echo x>child-ran.txt'), $Dir, $job, $clock, $deadline) }
catch { $threw = $_.Exception.GetBaseException().Message; $kind = $_.Exception.GetBaseException().GetType().Name }
if ($null -ne $child) { [void]$child.WaitForExit(15000); $child.Dispose() }
[MlvSuspendedChild]::FailAtStage = 0
for ($i = 0; $i -lt 3; $i++) { [GC]::Collect(); [GC]::WaitForPendingFinalizers() }
Start-Sleep -Milliseconds 500
[ordered]@{ threw = $threw; kind = $kind; closed = @([MlvSuspendedChild]::CloseLog); ran = (Test-Path -LiteralPath $marker) } | ConvertTo-Json -Compress
"""


@pytest.mark.parametrize("stage", [1, 2, 3])
def test_r11_f5_a_partial_suspended_child_initialisation_closes_each_native_handle_exactly_once(tmp_path, stage):
    # r10 verdict INV-3, its input: the first stream constructor throws after child.process received pi.hProcess. The factory's finally closed
    # pi.hProcess and the partial object's finalizer closed the same raw value again. Here the n-th adoption step throws (n = 1: the stdin writer,
    # 2: stdout, 3: stderr); every native close the class makes is logged, and after the finalizers have run none may repeat.
    harness = tmp_path / "handles.ps1"; harness.write_text(_R11_HANDLE_HARNESS, encoding="ascii")
    work = tmp_path / "w"; work.mkdir()
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Src", str(ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"),
                           "-Dir", str(work), "-Stage", str(stage), "-Mode", "far"], capture_output=True, text=True, timeout=180)
    assert done.returncode == 0, (done.stdout[-1500:], done.stderr[-1500:])
    row = json.loads(done.stdout)
    assert row["kind"] == "IOException" and "injected failure at adoption stage" in row["threw"], row
    assert len(row["closed"]) == len(set(row["closed"])), ("a native handle was closed twice", row)
    assert len(row["closed"]) >= 2, row


def test_r11_f5_control_with_no_fault_the_child_runs_and_closes_its_process_handle_once(tmp_path):
    harness = tmp_path / "handles.ps1"; harness.write_text(_R11_HANDLE_HARNESS, encoding="ascii")
    work = tmp_path / "w"; work.mkdir()
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Src", str(ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"),
                           "-Dir", str(work), "-Stage", "0", "-Mode", "far"], capture_output=True, text=True, timeout=180)
    assert done.returncode == 0, (done.stdout[-1500:], done.stderr[-1500:])
    row = json.loads(done.stdout)
    assert row["threw"] is None and row["ran"] is True, row
    assert len(row["closed"]) == len(set(row["closed"])), row


def test_r11_f3_a_child_still_suspended_at_its_deadline_is_terminated_and_never_runs(tmp_path):
    harness = tmp_path / "handles.ps1"; harness.write_text(_R11_HANDLE_HARNESS, encoding="ascii")
    work = tmp_path / "w"; work.mkdir()
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Src", str(ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"),
                           "-Dir", str(work), "-Stage", "0", "-Mode", "past"], capture_output=True, text=True, timeout=180)
    assert done.returncode == 0, (done.stdout[-1500:], done.stderr[-1500:])
    row = json.loads(done.stdout)
    assert row["kind"] == "TimeoutException" and row["ran"] is False, row
    assert "before the child was created" in row["threw"], row   # adversary A3: not even created once the deadline has passed
    assert len(row["closed"]) == len(set(row["closed"])), row


def test_r11_f8_fixture_cleanup_kills_only_its_own_process_never_a_reused_pid(tmp_path):
    # r10 verdict INV-8, its input: the pid file names a process that exited and whose number Windows then gave to an unrelated process. The
    # old cleanup sent taskkill /F to that number unconditionally. r19: the record carries the creation time of the process it names.
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        reused = tmp_path / "reused.pid"   # it names a process created long before this one: the number was reused
        reused.write_text(json.dumps({"pid": child.pid, "createdUtc": "2026-01-01T00:00:00.0000000Z"}), encoding="ascii")
        assert _kill_fixture_pid(reused) is False
        time.sleep(0.5)
        assert child.poll() is None, "an unrelated process (a reused pid) was killed"
        own = tmp_path / "own.pid"; own.write_text(json.dumps({"pid": child.pid, "createdUtc": identity(child.pid)}), encoding="ascii")
        assert _kill_fixture_pid(own) is True
        assert child.wait(timeout=20) is not None
        # a pid that no longer exists, a missing file and an unreadable value are never killed blind
        assert _kill_fixture_pid(own) is False
        assert _kill_fixture_pid(tmp_path / "absent.pid") is False
        junk = tmp_path / "junk.pid"; junk.write_text("not a pid", encoding="ascii")
        with pytest.warns(UserWarning, match="NOT TERMINATED: no recorded creation time"):
            assert _kill_fixture_pid(junk) is False
    finally:
        if child.poll() is None:
            child.kill()
    # no fixture in this file ends a process by a bare numeric pid read from a file any more
    import ast
    tree = ast.parse(Path(__file__).read_text(encoding="utf-8"))
    callers = set()
    for function in [n for n in ast.walk(tree) if isinstance(n, ast.FunctionDef)]:
        for node in ast.walk(function):
            if isinstance(node, ast.List) and any(isinstance(e, ast.Constant) and e.value == "taskkill" for e in node.elts):
                callers.add(function.name)
    assert callers == {"_end_pinned_process"}, f"a fixture ends a process by a bare numeric pid outside the identity-checked helper: {callers}"


def _fixture_kill_sites():
    """Every function in this file that ends a process by NUMBER: a taskkill argv list, or a Stop-Process -Id f-string."""
    import ast
    tree = ast.parse(Path(__file__).read_text(encoding="utf-8"))
    sites = set()
    for function in [n for n in ast.walk(tree) if isinstance(n, ast.FunctionDef)]:
        for node in ast.walk(function):
            if isinstance(node, ast.List) and any(isinstance(e, ast.Constant) and e.value == "taskkill" for e in node.elts):
                sites.add(function.name)
            if isinstance(node, ast.JoinedStr) and any(isinstance(e, ast.Constant) and isinstance(e.value, str) and "Stop-Process" in e.value for e in node.values):
                sites.add(function.name)
    return sites


def test_r12_f8_siblings_every_fixture_kill_reads_identity_and_kills_on_one_pinned_handle(tmp_path):
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r12, F8-siblings (r11 OPEN, tests/coordination/test_lane_containment.py:180): r11 fixed one site of
    # the class "identity read in one step, kill by number in a later step". Its siblings were stop_exact (identity() in one cold pwsh,
    # Stop-Process -Id in a SECOND cold pwsh, about a second apart), _stop_pid (no identity at all), the two owner-pid cleanups of the
    # kill-threw / kill-wait-timeout tests (no identity at all), and r11's own _kill_fixture_pid (its creation-time read closed its handle
    # before taskkill ran). A pid freed and reused between the two steps is killed. Windows never reuses a pid while a handle to its
    # process is open, so the one route now opens ONE handle, reads the creation time on it, and ends the process while it is still open.
    assert _fixture_kill_sites() == {"_end_pinned_process"}, \
        f"a fixture ends a process by number outside the one pinned-handle helper: {sorted(_fixture_kill_sites())}"
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        created = identity(child.pid)
        assert created and created.endswith("Z"), created
        last = int(created[-2])
        one_tick_off = created[:-2] + str((last + 1) % 10) + "Z"
        assert stop_exact({"pid": child.pid, "createdUtc": one_tick_off}) is False
        for unrecorded in (None, "", "not a time", created.replace("Z", "+05:00")):
            with pytest.warns(UserWarning, match="NOT TERMINATED: no recorded creation time"):
                assert stop_exact({"pid": child.pid, "createdUtc": unrecorded}) is False
        time.sleep(0.5)
        assert child.poll() is None, "a process whose creation time does not match (or cannot be read) was killed"
        # the accept test runs on the creation time read through the pinned handle; a refusal ends nothing
        seen = []
        assert _end_pinned_process(child.pid, lambda ns: seen.append(ns) or False) is False
        assert len(seen) == 1 and seen[0] == _created_ns_from_utc_text(created), (seen, created)
        assert child.poll() is None
        stop_exact({"pid": child.pid, "createdUtc": created})
        assert child.wait(timeout=20) is not None
        # (the next line is the only kill left; any process with another creation time would be refused by the same accept test)
        # the number is free again once Popen reaped it: only a process with THAT creation time could be accepted, and none is left
        assert _end_pinned_process(child.pid, lambda ns: ns == _created_ns_from_utc_text(created)) is False, "an exited process is never reported as killed"
    finally:
        if child.poll() is None:
            child.kill()


def test_r12_f8_siblings_utc_text_parser_matches_dotnet_round_trip_text_exactly():
    # Differential against the exact oracle: .NET itself formats each FILETIME as identity() and the receipts do ('o' of a UTC DateTime),
    # and the parse must give back exactly (filetime - epoch) * 100 ns, every 100 ns tick included. Seeded random points over 1970-2100 plus
    # the edges (whole seconds, one tick, the last tick of a second, the epoch itself).
    import random
    rng = random.Random(20261216)
    epoch = 116444736000000000
    top = epoch + 130 * 365 * 86400 * 10_000_000
    points = [epoch, epoch + 1, epoch + 9_999_999, epoch + 10_000_000, top] + [rng.randrange(epoch, top) for _ in range(300)]
    points += [p - p % 10_000_000 for p in points[5:25]]
    script = "@(" + ",".join(str(p) for p in points) + ") | ForEach-Object { [DateTime]::FromFileTimeUtc([int64]$_).ToString('o') }"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=PWSH_PROBE_TIMEOUT_SEC * 2)
    assert done.returncode == 0, done.stderr[-1500:]
    texts = done.stdout.split()
    assert len(texts) == len(points), (len(texts), len(points))
    for filetime, text in zip(points, texts):
        assert _created_ns_from_utc_text(text) == (filetime - epoch) * 100, (filetime, text)
    # what the parser refuses (never read as some other time): offsets, local times, junk, empty, non-strings
    for bad in ("2026-12-16T12:00:00.1234567+00:00", "2026-12-16T12:00:00.1234567", "2026-12-16T12:00:00.12345678Z", "x", "", None, 5):
        assert _created_ns_from_utc_text(bad) is None, bad


# ---------------------------------------------------------------------------------------------------------------------------------------
# LANE-MODEL-CURRENCY-SOL-6-2-1 r13: the four introduced majors the r12 adversary pass left OPEN (adversary-3e6552f5.json A1-A4).

_R13_ANCESTOR_HARNESS = r"""
param([string]$Promoter, [string]$Cases, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Test-PinTextAncestor' }, $true)
if ($null -ne $fn) { . ([scriptblock]::Create($fn.Extent.Text)) }
$loop = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.ForEachStatementAst] -and $n.Variable.VariablePath.UserPath -ceq 'created' }, $true)
if ($null -eq $loop) { throw 'the -PinFile ancestor loop moved' }
$if = $loop.Body.Find({ param($n) $n -is [System.Management.Automation.Language.IfStatementAst] }, $true)
$cond = [scriptblock]::Create($if.Clauses[0].Item1.Extent.Text)
$rows = @(foreach ($case in (Get-Content -LiteralPath $Cases -Raw | ConvertFrom-Json)) {
    $created = @('-EvidenceDir', [string]$case.created); $PinFile = [string]$case.pin
    [bool](. $cond)
})
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress))
"""


def _r13_exact_case_ancestor(created, pin):
    # The oracle: -PinFile is the created directory or a path-segment ancestor of it, compared EXACTLY (case included). A differently
    # cased spelling is the file system's question (Test-PinBecameDirectory), never a string compare's.
    return created == pin or created.startswith(pin.rstrip("\\/") + "\\")


def test_r13_a1_the_text_ancestor_refusal_is_exact_case_against_an_oracle(tmp_path):
    # Adversary A1 (r12 pass, Promote-CodexPin.ps1:428): the compare was OrdinalIgnoreCase, so on a case-sensitive C:\cs the distinct
    # sibling -PinFile C:\cs\Pin was refused as an ancestor of -PinRoot C:\cs\pin\install. The refusal condition is parsed out of the
    # promoter and evaluated on the adversary's input plus 400 seeded paths whose segments differ in case, against the exact oracle.
    import random
    rng = random.Random(20261218)
    segs = ["pin", "Pin", "PIN", "pins", "cs", "Cs", "evidence", "Evidence", "install", "a", "A"]
    cases = [("C:\\cs\\pin\\install", "C:\\cs\\Pin"), ("C:\\evidence\\r12", "C:\\cs\\Pin"), ("C:\\cs\\pin\\install", "C:\\cs\\pin"),
             ("C:\\cs\\Pin", "C:\\cs\\Pin"), ("C:\\cs\\pin", "C:\\cs\\Pin"), ("C:\\cs\\Pins\\x", "C:\\cs\\Pin")]
    for _ in range(400):
        pin = "C:\\" + "\\".join(rng.choice(segs) for _ in range(rng.randint(1, 3)))
        base = pin if rng.random() < 0.5 else "".join(c.swapcase() if rng.random() < 0.3 else c for c in pin)
        tail = "\\".join(rng.choice(segs) for _ in range(rng.randint(0, 2)))
        cases.append((base + ("\\" + tail if tail else ""), pin))
    case_only = [c for c in cases if not _r13_exact_case_ancestor(*c) and _r13_exact_case_ancestor(c[0].lower(), c[1].lower())]
    assert len(case_only) > 50, len(case_only)  # the class the old compare got wrong is well represented
    harness = tmp_path / "ancestor.ps1"; harness.write_text(_R13_ANCESTOR_HARNESS, encoding="ascii")
    cases_file = tmp_path / "cases.json"; cases_file.write_text(json.dumps([{"created": c, "pin": p} for c, p in cases]), encoding="utf-8")
    out = tmp_path / "ancestor.json"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER_SOURCE),
                           "-Cases", str(cases_file), "-Out", str(out)], capture_output=True, text=True, timeout=120)
    assert done.returncode == 0, (done.stdout, done.stderr)
    rows = json.loads(out.read_text(encoding="utf-8"))
    assert len(rows) == len(cases)
    wrong = [(c, p, got) for (c, p), got in zip(cases, rows) if got != _r13_exact_case_ancestor(c, p)]
    assert not wrong, wrong[:10]


def test_r13_a1_a_differently_cased_ancestor_spelling_is_refused_by_the_file_system_before_any_probe(tmp_path):
    # The physical half of A1 on case-INSENSITIVE NTFS (this host cannot make a case-sensitive directory): -PinFile PINS names the same
    # directory as pins, so creating pins\evidence turns the pin into a directory. The file system refuses it, exit 2, before any probe.
    # r14 (r13 pass A3, its input): and before ANYTHING is created. The r13 refusal came after New-Item had made pins\evidence; the
    # file system's case rule is now read before the directory exists, so an argument refusal leaves the disk as it found it.
    pins = tmp_path / "PINS"
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=pins, evidence_arg=str(tmp_path / "pins" / "evidence"), read_evidence=False)
    assert code == 2 and "under this file system's case rules" in log, log
    assert "[promote-codex-pin] install" not in log and "[promote-codex-pin] PROMOTED" not in log, log
    assert not pins.exists() and not (tmp_path / "pins").exists(), "an argument refusal creates nothing (r13 pass A3)"


_R13_CLEANUP_SWEEP_HARNESS = r"""
param([string]$Promoter, [string]$Points, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
$remainingFn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Get-RemainingMs' }, $true)
. ([scriptblock]::Create($remainingFn.Extent.Text))
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Invoke-Bounded' }, $true)
$text = $fn.Extent.Text
$clock = '$cleanup = [System.Diagnostics.Stopwatch]::StartNew()'
$exitWait = '$exited = $p.WaitForExit((Get-RemainingMs $budgetMs $cleanup.Elapsed.TotalMilliseconds))'
$drain = 'try { $drained = [System.Threading.Tasks.Task]::WaitAll([System.Threading.Tasks.Task[]]@($o, $e), $leftMs) } catch { $drained = $true }'
foreach ($needle in @($clock, $exitWait, $drain)) {
    if ([regex]::Matches($text, [regex]::Escape($needle)).Count -ne 1) { throw "the cleanup statement moved: $needle" }
}
# The fake cleanup clock reads 0 ms until the exit wait returns, T1 from then (the instant the exit is observed) and T2 once the
# drain's WaitAll has returned (the instant the drain is observed): a promoter descheduled for any span between them.
$text = $text.Replace($clock, '$cleanup = $global:FakeCleanupClock').Replace($exitWait, $exitWait + '; $global:FakeMs = $global:T1').Replace($drain, $drain + '; $global:FakeMs = $global:T2')
. ([scriptblock]::Create($text))
$global:FakeCleanupClock = [pscustomobject]@{}
$global:FakeCleanupClock | Add-Member -MemberType ScriptProperty -Name Elapsed -Value { [TimeSpan]::FromTicks([int64]([double]$global:FakeMs * 10000.0)) }
$CLEANUP_BUDGET_SEC = 10
function Add-Step { }
function Stop-Promotion([int]$Code, [string]$Why) { throw "Stop-Promotion $Code $Why" }
$rows = @(foreach ($pt in (Get-Content -LiteralPath $Points -Raw | ConvertFrom-Json)) {
    $global:FakeMs = 0.0; $global:T1 = [double]$pt.t1; $global:T2 = [double]$pt.t2
    $threw = $null
    try { [void](Invoke-Bounded -Step 'sweep' -Exe $env:ComSpec -ArgList @('/d', '/c', 'exit 0') -Cwd (Split-Path -Parent $Out) -TimeoutSec 30) }
    catch { $threw = $_.Exception.Message }
    [ordered]@{ t1 = $pt.t1; t2 = $pt.t2; threw = $threw }
})
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress))
"""


def test_r13_a2_timing_sweep_a_cleanup_observed_at_or_after_its_budget_is_exit_20(tmp_path):
    # TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1 for adversary A2 (r12 pass, Promote-CodexPin.ps1:242): the drain's WaitAll on tasks already
    # complete returned true with no time left, and nothing read the clock after it, so a promoter descheduled past the 10 s cleanup budget
    # between the exit check and the drain returned success. The real Invoke-Bounded runs on a fake cleanup clock; swept: the instant the
    # exit is observed (T1) and the instant the drain is observed (T2 >= T1), each over 0-12500 ms with points on both sides of the 10000 ms
    # budget (9975, 9999, 9999.5, 10000, 10000.5, 10025). The property: T1 at or past the budget is exit-wait-expired, else T2 at or past
    # it is stream-drain-expired (both Stop-Promotion 20), else the run returns.
    vals = [0.0, 2500.0, 5000.0, 7500.0, 9000.0, 9975.0, 9999.0, 9999.5, 10000.0, 10000.5, 10025.0, 12500.0]
    points = [{"t1": a, "t2": b} for a in vals for b in vals if b >= a]
    harness = tmp_path / "sweep.ps1"; harness.write_text(_R13_CLEANUP_SWEEP_HARNESS, encoding="ascii")
    pts = tmp_path / "points.json"; pts.write_text(json.dumps(points), encoding="utf-8")
    out = tmp_path / "sweep.json"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER_SOURCE),
                           "-Points", str(pts), "-Out", str(out)], capture_output=True, text=True, timeout=300)
    assert done.returncode == 0, (done.stdout, done.stderr)
    rows = json.loads(out.read_text(encoding="utf-8"))
    assert len(rows) == len(points) == 78
    wrong = []
    for row in rows:
        want = "exit-wait-expired" if row["t1"] >= 10000.0 else "stream-drain-expired" if row["t2"] >= 10000.0 else None
        ok = row["threw"] is None if want is None else (row["threw"] or "").startswith("Stop-Promotion 20 ") and want in row["threw"]
        if not ok:
            wrong.append((row["t1"], row["t2"], want, row["threw"]))
    assert not wrong, wrong[:10]


@pytest.mark.parametrize("output,exit_code", [('[{"name":"node_repl"}]', "1"), ('[{"name":"a.b"}]', "0")], ids=["exit-nonzero", "unsafe-name"])
def test_r13_a3_an_unreadable_listing_observed_after_the_lane_deadline_is_the_lane_timeout(fixture_tree, output, exit_code):
    # Adversary A3 (r12 pass, Invoke-Lane.ps1:685), its input: both EOFs and the exit are seen inside the lane's budget, then the launcher is
    # descheduled past the lane deadline before the post-processing. The listing's failure (a non-zero exit, an unusable name) was raised
    # outside the deadline precedence and the lane ended 127 for a lane whose time had run out. It is the lane's timeout, 124.
    seam = "        $listErrText = $pipes[1].Text.ToString()\n"
    def mutation(text):
        assert text.count(seam) == 1, "the MCP probe moved; update this fixture mutation"
        return text.replace(seam, seam + "        Start-Sleep -Milliseconds ([int][math]::Max(0.0, [math]::Ceiling($DeadlineMs - $Clock.Elapsed.TotalMilliseconds)) + 300)\n")
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    cmd[cmd.index("-TimeoutSec") + 1] = "8"
    listing = fixture_tree["root"] / "mcp-list.json"; listing.write_text(output, encoding="utf-8")
    env["MLV_FIXTURE_MCP_LIST_OUTPUT"] = str(listing); env["MLV_FIXTURE_MCP_LIST_EXIT"] = exit_code
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert (fixture_tree["root"] / "mcp-args.json").exists(), "the probe must have run (the seam is after its loop)"
    assert r.returncode == 124 and "codex-mcp-list-unreadable" not in (q["failure"] or ""), (r.returncode, q.get("failure"))
    assert not (fixture_tree["root"] / "args.json").exists(), "the codex exec lane must never start"


_R13_MCP_POST_SWEEP_HARNESS = r"""
param([string]$Src, [string]$Py, [string]$Dir, [string]$PointsJson)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Src, [ref]$null, [ref]$null)
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Get-CodexMcpDisableArgs' }, $true)
foreach ($name in @('CODEX_MCP_DISABLED_FEATURES', 'CODEX_MCP_LIST_STREAM_CAP_CHARS')) {
    $assign = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -ceq ('$' + $name) }, $true)
    . ([scriptblock]::Create($assign.Extent.Text))
}
$text = $fn.Extent.Text
$clockParam = '[Parameter(Mandatory = $true)][System.Diagnostics.Stopwatch]$Clock'
$seam = '$listErrText = $pipes[1].Text.ToString()'
foreach ($needle in @($clockParam, $seam)) {
    if ([regex]::Matches($text, [regex]::Escape($needle)).Count -ne 1) { throw "the MCP probe moved: $needle" }
}
# The fake lane clock reads 0 ms while the probe runs and its loop sees the exit and both EOFs; the seam then moves it to the point's T,
# the instant the launcher resumes after being descheduled, before the post-processing (exit code, parse, root shape, names).
$text = $text.Replace($clockParam, '[Parameter(Mandatory = $true)]$Clock').Replace($seam, $seam + '; $global:FakeMs = $global:T')
. ([scriptblock]::Create($text))
$clock = [pscustomobject]@{}
$clock | Add-Member -MemberType ScriptProperty -Name Elapsed -Value { [TimeSpan]::FromTicks([int64]([double]$global:FakeMs * 10000.0)) }
$script:Listing = ''; $script:ListExit = 0
function Set-CodexLaunchStartInfo { param($Psi, $Launch, $Argv)
    $Psi.FileName = $Py
    [void]$Psi.ArgumentList.Add('-c')
    [void]$Psi.ArgumentList.Add("import sys`nsys.stdout.write(open(r'$($script:Listing)', encoding='utf-8').read())`nsys.stdout.flush()`nsys.exit($($script:ListExit))")
}
$results = @()
$i = 0
foreach ($p in (ConvertFrom-Json $PointsJson)) {
    $i++
    $script:Listing = Join-Path $Dir "listing-$i.json"
    [System.IO.File]::WriteAllText($script:Listing, [string]$p.listing)
    $script:ListExit = [int]$p.exit
    $global:FakeMs = 0.0; $global:T = [double]$p.t
    $kind = 'accepted'; $err = ''
    try { [void](Get-CodexMcpDisableArgs -CodexLaunch 'stub' -WorkDir $Dir -Clock $clock -DeadlineMs ([double]$p.deadlineMs) -LaneDeadlineMs ([double]$p.laneMs)) }
    catch { $err = $_.Exception.Message; $kind = if ($_.Exception -is [TimeoutException]) { 'timeout' } else { 'error' } }
    $results += [ordered]@{ i = $i; kind = $kind; error = $err }
}
$results | ConvertTo-Json -Depth 4 -Compress
"""


def test_r13_a3_timing_sweep_every_mcp_post_processing_failure_past_the_deadline_is_the_expired_budget(tmp_path):
    # TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1 for adversary A3 and its siblings (:690 unparseable, :693 not an array, :706 unusable name). The
    # real Get-CodexMcpDisableArgs runs on a fake lane clock; swept: the instant the launcher resumes before the post-processing, T over
    # 0-7500 ms with points on both sides of a 5000 ms deadline (4975, 4999, 4999.5, 5000, 5000.5, 5025), for each listing shape, with the
    # lane's budget binding (lane deadline = 5000) and with the probe's own cap binding (lane deadline 900000). The property: T at or past
    # the deadline is the lane's typed timeout or the probe-budget refusal (whichever budget binds), never the shape's own error; before
    # it, the shape's own error (or the accepted list).
    shapes = [("exit-nonzero", '[{"name":"node_repl"}]', 1, "exited 1"), ("unparseable", "not json", 0, "unparseable"),
              ("not-an-array", '{"name":"node_repl"}', 0, "did not return a JSON array"), ("unsafe-name", '[{"name":"a.b"}]', 0, "without a usable name"),
              # r14 (r13 pass A7): the duplicate-member refusal is post-processing too, so it sits under the same deadline precedence.
              ("duplicate-name", '[{"name":"build_tools","name":"node_repl"}]', 0, "names a member twice"),
              ("valid", '[{"name":"node_repl"}]', 0, None)]
    ts = [0.0, 2500.0, 4975.0, 4999.0, 4999.5, 5000.0, 5000.5, 5025.0, 7500.0]
    points = [{"shape": s, "listing": listing, "exit": code, "want": want, "t": t, "deadlineMs": 5000.0, "laneMs": lane}
              for s, listing, code, want in shapes for t in ts for lane in (5000.0, 900000.0)]
    harness = tmp_path / "sweep.ps1"; harness.write_text(_R13_MCP_POST_SWEEP_HARNESS, encoding="ascii")
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Src", str(CANDIDATE), "-Py", sys.executable,
                           "-Dir", str(tmp_path), "-PointsJson", json.dumps(points)], capture_output=True, text=True, timeout=600)
    assert done.returncode == 0, (done.stdout[-1500:], done.stderr[-1500:])
    rows = json.loads(done.stdout)
    assert len(rows) == len(points) == 108
    wrong = []
    for p, row in zip(points, rows):
        if p["t"] >= p["deadlineMs"]:
            ok = row["kind"] == "timeout" if p["laneMs"] <= p["deadlineMs"] else (row["kind"] == "error" and "did not complete within" in row["error"])
        elif p["want"] is None:
            ok = row["kind"] == "accepted"
        else:
            ok = row["kind"] == "error" and p["want"] in row["error"] and row["error"].startswith("codex-mcp-list-unreadable:")
        if not ok:
            wrong.append((p["shape"], p["t"], p["laneMs"], row["kind"], row["error"][:160]))
    assert not wrong, wrong[:10]


def test_r13_a4_a_pin_path_link_retargeted_into_the_evidence_dir_after_the_checks_is_never_exit_0(tmp_path):
    # Adversary A4 (r12 pass, Promote-CodexPin.ps1:908), its input: -PinFile alias\promotion.json with alias a junction to pin-home, which
    # passes every containment check; the alias is then retargeted to the evidence dir (here at the claim, after the marker is removed).
    # The staged pin, the publication and the evidence writes all landed on ONE file and the last evidence write replaced the pin: exit 0
    # with no pin at -PinFile. The pin is now read back after the publication and after the final evidence write: exit 16.
    real = tmp_path / "pin-home"; real.mkdir(); alias = tmp_path / "alias"
    mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(alias), str(real)], capture_output=True, text=True)
    assert mk.returncode == 0, (mk.stdout, mk.stderr)
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    text = PROMOTER.read_text(encoding="utf-8")
    needle = "$claimPath = Join-Path $EvidenceDir 'promotion.json'"
    assert text.count(needle) == 1, "the claim moved; update this seam"
    retarget = ("[System.IO.Directory]::Delete([System.IO.Path]::GetDirectoryName($PinFile)); "
                "New-Item -ItemType Junction -Path ([System.IO.Path]::GetDirectoryName($PinFile)) -Target $EvidenceDir | Out-Null\n")
    (copy_dir / PROMOTER.name).write_text(text.replace(needle, retarget + needle), encoding="utf-8")
    shutil.copyfile(ROOT / "tools" / "coordination" / "resolve-codex-tier.py", copy_dir / "resolve-codex-tier.py")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=alias / "promotion.json", promoter=copy_dir / PROMOTER.name,
                                           read_evidence=False)
    assert os.path.realpath(alias) == os.path.realpath(tmp_path / "evidence"), "the seam did not retarget the alias"
    assert code == 16 and "does not hold the published pin" in log, log
    assert "[promote-codex-pin] PROMOTED" not in log, log
    assert json.loads((tmp_path / "evidence" / "promotion.json").read_text(encoding="utf-8"))["exitCode"] == 16


# ---------------------------------------------------------------------------------------------------------------------------------------
# LANE-MODEL-CURRENCY-SOL-6-2-1 r14: the introduced majors of the r13 adversary pass (adversary-2263a197.json) fixed this round: A1, A3,
# A6, A7 (A2, A4, A5 are dispositioned in the PR body).


def test_r14_a1_a_pin_path_link_retargeted_into_the_evidence_dir_with_a_distinct_leaf_is_never_exit_0(tmp_path):
    # Adversary A1 (r13 pass, Promote-CodexPin.ps1:947), its input: -PinFile alias\codex-pin.json, alias a junction to pin-home that passes
    # the marker check, retargeted to the evidence dir after it (here at the claim). The pin was published at evidence\codex-pin.json, both
    # readbacks matched (the evidence writes touch promotion.json, another leaf) and the run exited 0 with the pin inside the evidence dir.
    real = tmp_path / "pin-home"; real.mkdir(); alias = tmp_path / "alias"
    mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(alias), str(real)], capture_output=True, text=True)
    assert mk.returncode == 0, (mk.stdout, mk.stderr)
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    text = PROMOTER.read_text(encoding="utf-8")
    needle = "$claimPath = Join-Path $EvidenceDir 'promotion.json'"
    assert text.count(needle) == 1, "the claim moved; update this seam"
    retarget = ("[System.IO.Directory]::Delete([System.IO.Path]::GetDirectoryName($PinFile)); "
                "New-Item -ItemType Junction -Path ([System.IO.Path]::GetDirectoryName($PinFile)) -Target $EvidenceDir | Out-Null\n")
    (copy_dir / PROMOTER.name).write_text(text.replace(needle, retarget + needle), encoding="utf-8")
    shutil.copyfile(ROOT / "tools" / "coordination" / "resolve-codex-tier.py", copy_dir / "resolve-codex-tier.py")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=alias / "codex-pin.json", promoter=copy_dir / PROMOTER.name,
                                           read_evidence=False)
    assert os.path.realpath(alias) == os.path.realpath(tmp_path / "evidence"), "the seam did not retarget the alias"
    assert code == 16 and "is now inside -EvidenceDir" in log, log
    assert "[promote-codex-pin] PROMOTED" not in log, log
    receipt = json.loads((tmp_path / "evidence" / "promotion.json").read_text(encoding="utf-8"))
    assert receipt["exitCode"] == 16 and receipt["result"].startswith("REFUSED:"), receipt["result"]


def test_r14_a1_control_an_untouched_junction_pin_path_still_promotes(tmp_path):
    # The control for the check above: the same junction, never retargeted, is outside the evidence dir and promotes (exit 0).
    real = tmp_path / "pin-home"; real.mkdir(); alias = tmp_path / "alias"
    mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(alias), str(real)], capture_output=True, text=True)
    assert mk.returncode == 0, (mk.stdout, mk.stderr)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", pin_file=alias / "codex-pin.json")
    assert code == 0, log
    assert (real / "codex-pin.json").is_file() and ev["exitCode"] == 0


def test_r14_a3_install_sibling_a_differently_cased_pin_root_ancestor_is_refused_before_the_evidence_claim(tmp_path):
    # Adversary A3 install sibling (r13 pass, Promote-CodexPin.ps1:584/:587), its input: -PinFile C:\case\PINS, -PinRoot C:\case\pins\install
    # and a separate -EvidenceDir. r13 claimed the evidence, created the install prefix and wrote a REFUSED receipt before its exit 2.
    work = tmp_path / "work"; work.mkdir(); ev = tmp_path / "evidence"
    cmd = [PWSH, "-NoProfile", "-NonInteractive", "-File", str(PROMOTER), "-Version", PIN_VERSION,
           "-PinRoot", str(tmp_path / "pins" / "install"), "-PinFile", str(tmp_path / "PINS"), "-WorkDir", str(work),
           "-EvidenceDir", str(ev), "-WindowsSandbox", "elevated"]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    assert r.returncode == 2 and "under this file system's case rules" in r.stdout, (r.stdout, r.stderr)
    assert not ev.exists(), "no evidence claim before an argument refusal"
    assert not (tmp_path / "pins").exists(), "no install prefix before an argument refusal"


_R14_FOLDED_HARNESS = r"""
param([string]$Promoter, [string]$Cases, [string]$Out, [string]$Sensitive)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
foreach ($name in @('Test-PinFoldedAncestor', 'Test-DirectoryCaseSensitive', 'Test-PinFoldedAncestorOnDisk')) {
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq $name }, $true)
    if ($null -eq $fn) { throw "missing $name" }
    . ([scriptblock]::Create($fn.Extent.Text))
}
# -Sensitive all: every directory answers case-SENSITIVE (this host cannot make one); otherwise the real flag is read (case-insensitive NTFS).
if ($Sensitive -ceq 'all') { function Test-DirectoryCaseSensitive([string]$Dir) { return $true } }
$rows = @(foreach ($case in (Get-Content -LiteralPath $Cases -Raw | ConvertFrom-Json)) { [bool](Test-PinFoldedAncestorOnDisk ([string]$case.created) ([string]$case.pin)) })
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress))
"""


def test_r14_a3_the_pre_creation_case_rule_matches_an_oracle_on_both_kinds_of_directory(tmp_path):
    # FIX-ROUND-CLASS-SWEEP-1 item 4 (an exactness defect): the pre-creation check is evaluated on 400 seeded path pairs under this test's
    # own directory against two oracles. Case-insensitive directories (this host's NTFS, the real flag read): refused exactly when the pin
    # is the created directory or its ancestor IGNORING case. Every directory case-sensitive (the flag stubbed): refused never, because the
    # exact-case spellings were already refused by the text check before it and a differing segment then names a distinct entry.
    import random
    rng = random.Random(20261219)
    segs = ["pin", "Pin", "PIN", "pins", "cs", "Cs", "evidence", "Evidence", "install", "a", "A"]
    base_dir = str(tmp_path)
    cases = [(base_dir + "\\pins\\evidence", base_dir + "\\PINS"), (base_dir + "\\pins\\install", base_dir + "\\PINS"),
             (base_dir + "\\pins\\evidence", base_dir + "\\pins"), (base_dir + "\\cs\\pin", base_dir + "\\cs\\Pins")]
    for _ in range(400):
        pin = base_dir + "\\" + "\\".join(rng.choice(segs) for _ in range(rng.randint(1, 3)))
        rel = pin[len(base_dir):]
        swapped = base_dir + ("".join(c.swapcase() if rng.random() < 0.3 else c for c in rel) if rng.random() < 0.6 else rel)
        tail = "\\".join(rng.choice(segs) for _ in range(rng.randint(0, 2)))
        cases.append((swapped + ("\\" + tail if tail else ""), pin))
    folded = [_r13_exact_case_ancestor(c.lower(), p.lower()) for c, p in cases]
    exact = [_r13_exact_case_ancestor(c, p) for c, p in cases]
    assert sum(1 for f, e in zip(folded, exact) if f and not e) > 50, "the case-only class is well represented"
    harness = tmp_path / "folded.ps1"; harness.write_text(_R14_FOLDED_HARNESS, encoding="ascii")
    cases_file = tmp_path / "cases.json"; cases_file.write_text(json.dumps([{"created": c, "pin": p} for c, p in cases]), encoding="utf-8")
    for sensitive, want in (("none", folded), ("all", [f and e for f, e in zip(folded, exact)])):
        out = tmp_path / f"folded-{sensitive}.json"
        done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER_SOURCE),
                               "-Cases", str(cases_file), "-Out", str(out), "-Sensitive", sensitive], capture_output=True, text=True, timeout=300)
        assert done.returncode == 0, (done.stdout, done.stderr)
        rows = json.loads(out.read_text(encoding="utf-8"))
        wrong = [(c, p, got, w) for (c, p), got, w in zip(cases, rows, want) if got != w]
        assert not wrong, (sensitive, wrong[:10])


@pytest.mark.parametrize("probed", [[None, 7, {}, "gpt-6-sol"], ["gpt-6-sol", None], ["gpt-6-sol", ""], ["gpt-6-sol", ["gpt-6-sol"]],
                                    ["gpt-6-sol", True]], ids=["adversary-input", "null", "empty-string", "nested-array", "boolean"])
def test_r14_a6_a_probed_models_list_with_a_malformed_member_proves_no_model(fixture_tree, probed):
    # Adversary A6 (r13 pass, Invoke-Lane.ps1:862), its input: probedModels [null,7,{},"gpt-6.2-sol"] passed the array check and the filter
    # dropped the malformed members and kept the string, so the pin stayed PINNED for that model. A list with any malformed member proves nothing.
    pin = {"schema": "mlv-app/codex-pin/v1", "version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": probed}
    cmd, env, receipt, pinned = _pin_case(fixture_tree, pin=pin)
    env["MLV_FIXTURE_CODEX_VERSION"] = "1.2.3"
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert q["codexExe"]["pinState"] == "PIN_MODEL_UNPROBED" and q["codexExe"]["probedModels"] == [], q["codexExe"]
    assert not (fixture_tree["root"] / "via.txt").exists(), "the pinned exe must not run a model a malformed list named"


@pytest.mark.parametrize("output", ['[{"name":"build_tools","name":"node_repl"}]', '[{"name":"node_repl"},{"name":"build_tools","name":"build_tools"}]'],
                         ids=["adversary-input", "same-value-twice"])
def test_r14_a7_the_lane_refuses_an_mcp_listing_that_names_a_member_twice(fixture_tree, output):
    # Adversary A7 (r13 pass, Invoke-Lane.ps1:693), its input: ConvertFrom-Json kept the LAST "name", so only node_repl was disabled and
    # build_tools stayed live. An inventory that names a member twice is ambiguous: refused before launch.
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol")
    listing = fixture_tree["root"] / "mcp-list.json"; listing.write_text(output, encoding="utf-8")
    env["MLV_FIXTURE_MCP_LIST_OUTPUT"] = str(listing); env["MLV_FIXTURE_MCP_LIST_EXIT"] = "0"
    r = run_lane(cmd, env)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode != 0 and q["state"] == "failed", (r.stdout, r.stderr)
    assert "codex-mcp-list-unreadable" in (q["failure"] or "") and "names a member twice" in q["failure"], q["failure"]
    assert not (fixture_tree["root"] / "args.json").exists(), "the codex exec lane must never start"


def test_r14_a7_the_promoter_refuses_an_mcp_listing_that_names_a_member_twice(tmp_path):
    # Adversary A7, the promoter sibling (Promote-CodexPin.ps1:816-826): the same listing left build_tools enabled in every exec probe.
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", {"MLV_FAKE_CODEX_MCP_JSON": '[{"name":"build_tools","name":"node_repl"}]'})
    assert code == 17, log
    assert "names a member twice" in step["mcp-list"]["outcome"], step["mcp-list"]
    assert not any(n.startswith("exec-probe:") for n in step) and not pin.exists()


def test_r14_a7_sibling_a_pin_that_names_a_member_twice_is_invalid(fixture_tree):
    # The A7 class in the pin reader (Invoke-Lane.ps1:842): {"version":"0.0.1","version":"<pin>"} was read as its last member and pinned.
    pin = ('{"schema":"mlv-app/codex-pin/v1","version":"0.0.1","version":"%s","windowsSandbox":"elevated","probedModels":["gpt-6-sol"]}'
           % PIN_VERSION)
    cmd, env, receipt, pinned = _pin_case(fixture_tree, pin=pin)
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert q["codexExe"]["pinState"] == "PIN_INVALID", q["codexExe"]
    assert not (fixture_tree["root"] / "via.txt").exists(), "an ambiguous pin must not run the pinned exe"


# r14 fix iteration 1: the r14 adversary pass on 5846d965 (adversary-5846d965.json A1-A3).


def test_r14_iter1_a1_the_pin_file_is_read_once_and_both_parses_judge_that_one_text():
    # r14 pass A1 (Invoke-Lane.ps1:853), its input: the first read carried {"version":"0.167.1","version":"0.168.0",...} and supplied the
    # values, a second read of the rewritten file passed the duplicate check, and the lane stamped PINNED. Resolve-CodexExe now reads the
    # pin file exactly once; the ConvertFrom-Json parse and the duplicate walk both take that one text.
    text = CANDIDATE.read_text(encoding="utf-8")
    start = text.index("function Resolve-CodexExe {")
    body = text[start:text.index("\nfunction ", start + 10)]
    code = "\n".join(l for l in body.splitlines() if not l.lstrip().startswith("#"))
    reads = re.findall(r"Get-Content\s+-LiteralPath\s+\$PinFile|ReadAll(?:Text|Bytes|Lines)\(\s*\$PinFile|\[System\.IO\.File\]::Open\w*\(\s*\$PinFile", code)
    assert len(reads) == 1, reads
    assert "ConvertFrom-Json -InputObject $pinText" in code and "JsonDocument]::Parse($pinText)" in code


def test_r14_iter1_a2_no_duplicate_check_depends_on_an_api_dotnet_9_lacks():
    # r14 pass A2 (Invoke-Lane.ps1:700/:852, Promote-CodexPin.ps1:878): JsonDocumentOptions.AllowDuplicateProperties exists only from .NET 10.
    # PowerShell 7.5 ships .NET 9, where setting it throws, so a valid listing or pin was refused (and the promoter's [] became exit 17).
    # The duplicate checks walk the document instead; the behaviour rows (test_r14_a7_*) keep proving that duplicates are refused.
    for path in (CANDIDATE, PROMOTER_SOURCE):
        code = [l for l in path.read_text(encoding="utf-8").splitlines() if not l.lstrip().startswith("#")]
        hits = [l.strip() for l in code if "AllowDuplicateProperties" in l]
        assert hits == [], (path.name, hits)


def test_r14_iter1_a3_a_pin_inside_the_evidence_dir_under_another_case_is_refused_before_anything_is_created(tmp_path):
    # r14 pass A3 (Promote-CodexPin.ps1:503), its input: -PinFile <x>\EVIDENCE\codex-pin.json with -EvidenceDir <x>\evidence (absent) on
    # case-insensitive NTFS. The exact-case inside check missed it and the marker check refused it only after New-Item created the evidence dir.
    work = tmp_path / "work"; work.mkdir(); ev = tmp_path / "evidence"
    cmd = [PWSH, "-NoProfile", "-NonInteractive", "-File", str(PROMOTER), "-Version", PIN_VERSION,
           "-PinRoot", str(tmp_path / "install"), "-PinFile", str(tmp_path / "EVIDENCE" / "codex-pin.json"), "-WorkDir", str(work),
           "-EvidenceDir", str(ev), "-WindowsSandbox", "elevated"]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    assert r.returncode == 2 and "inside -EvidenceDir" in r.stdout and "nothing created" in r.stdout, (r.stdout, r.stderr)
    assert not ev.exists() and not (tmp_path / "install").exists(), "an argument refusal creates nothing"


# r14 fix iteration 2: the r14 adversary pass on 9a8e9613 (adversary-9a8e9613.json A1, A6).


@pytest.mark.parametrize("spelling", ["exact", "case"])
def test_r14_iter2_a1_a_pin_file_naming_the_install_prefix_is_refused_before_anything_is_created(tmp_path, spelling):
    # r14 pass 11 A1 (Promote-CodexPin.ps1:649), its input: -PinRoot <x>\install -PinFile <x>\install\<version> (absent). The preflight
    # omitted the generated prefix; the promoter claimed the evidence, created the prefix and only then exited 2.
    work = tmp_path / "work"; work.mkdir(); ev = tmp_path / "evidence"
    pin = tmp_path / "install" / PIN_VERSION if spelling == "exact" else tmp_path / "INSTALL" / PIN_VERSION
    cmd = [PWSH, "-NoProfile", "-NonInteractive", "-File", str(PROMOTER), "-Version", PIN_VERSION,
           "-PinRoot", str(tmp_path / "install"), "-PinFile", str(pin), "-WorkDir", str(work),
           "-EvidenceDir", str(ev), "-WindowsSandbox", "elevated"]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    assert r.returncode == 2 and "the install prefix" in r.stdout and "nothing created" in r.stdout, (r.stdout, r.stderr)
    assert not ev.exists() and not (tmp_path / "install").exists(), "an argument refusal creates nothing"


def test_r14_iter2_a6_the_promoter_applies_the_launchers_mcp_stream_cap():
    # r14 pass 11 A6 (Promote-CodexPin.ps1:876), its input: a 1048577-character listing the promoter accepted and the launcher refuses
    # (its $CODEX_MCP_LIST_STREAM_CAP_CHARS). The promoter now refuses past the same cap; this keeps the two numbers equal and the check
    # inside the mcp-list try (a refusal there is the typed exit 17).
    lane = re.search(r"^\$CODEX_MCP_LIST_STREAM_CAP_CHARS = (\d+)\s*$", CANDIDATE.read_text(encoding="utf-8"), re.M)
    text = PROMOTER_SOURCE.read_text(encoding="utf-8")
    promoter = re.search(r"^\s*\$MCP_LIST_STREAM_CAP_CHARS = (\d+)\s*$", text, re.M)
    assert lane and promoter and lane.group(1) == promoter.group(1), (lane and lane.group(1), promoter and promoter.group(1))
    # r17 (sol r15 INV-2): the cap is applied WHILE the streams are read (Invoke-Bounded -StreamCapChars, which stops reading and ends the child
    # when a stream crosses it), so the old after-the-fact `.Length -gt` text is replaced by the capped call and a check of its result. The
    # behaviour rows are test_r17_b2_*; this keeps the cap inside the mcp-list step and the two numbers equal.
    # r20: the end is searched from the cap on; since r19 Invoke-Bounded holds an earlier exit 17 of its own.
    start = text.index("$MCP_LIST_STREAM_CAP_CHARS = ")
    block = text[start:text.index("Stop-Promotion 17", start)]
    assert "Invoke-Bounded -Step 'mcp-list'" in block and "-StreamCapChars $MCP_LIST_STREAM_CAP_CHARS" in block
    assert "$lr.capExceeded" in block


# r15: the r15 adversary pass on 62608b11 (adversary-62608b11.json A1, A2).


def _r15_promote_args(work, pin_root, pin_file, evidence):
    return [PWSH, "-NoProfile", "-NonInteractive", "-File", str(PROMOTER), "-Version", PIN_VERSION, "-PinRoot", pin_root,
            "-PinFile", pin_file, "-WorkDir", str(work), "-EvidenceDir", evidence, "-WindowsSandbox", "elevated"]


@pytest.mark.parametrize("root_spelling", ["back", "forward"])
def test_r15_a1_a_pin_file_naming_the_install_prefix_under_a_drive_root_pin_root_is_refused_before_anything_is_created(tmp_path, root_spelling):
    # r15 pass A1 (Promote-CodexPin.ps1:500), its input with C:\ played by a SUBST drive root: -PinRoot X:\ -PinFile X:\<version> (absent).
    # The trimmed root 'X:' made the preflight check the drive-RELATIVE X:<version>, so it passed, the evidence was claimed, the install
    # created X:\<version> (the pin path, now a directory) and only then exited 2.
    letter = _free_drive_letter()
    if letter is None:
        pytest.skip("no free drive letter for SUBST on this host")
    drive = tmp_path / "drive"; drive.mkdir(); work = tmp_path / "work"; work.mkdir()
    made = subprocess.run(["subst", f"{letter}:", str(drive)], capture_output=True, text=True)
    if made.returncode != 0:
        pytest.skip(f"subst is unavailable here: {made.stdout} {made.stderr}")
    root = f"{letter}:\\" if root_spelling == "back" else f"{letter}:/"
    try:
        r = subprocess.run(_r15_promote_args(work, root, f"{letter}:\\{PIN_VERSION}", f"{letter}:\\r15-evidence"),
                           capture_output=True, text=True, timeout=120)
    finally:
        subprocess.run(["subst", f"{letter}:", "/d"], capture_output=True)
    assert r.returncode == 2 and "the install prefix" in r.stdout and "nothing created" in r.stdout, (r.stdout, r.stderr)
    assert list(drive.iterdir()) == [], "an argument refusal creates nothing (no evidence dir, no install prefix)"


def test_r15_a1_control_a_pin_file_beside_the_install_prefix_under_a_drive_root_is_not_refused_by_the_preflight(tmp_path):
    # The control for A1: -PinFile X:\codex-pin.json is neither the install prefix nor its ancestor, so the pre-creation checks pass it.
    # r17 (sol r15 INV-4): the control is OFFLINE and POSITIVE. The install prefix already holds the fake codex (the version check passes, so the
    # install step is SKIPPED and no package manager is ever started: a decoy npm.cmd first on PATH leaves a marker if one is), and the run must
    # go all the way to PROMOTED, exit 0, with the pin written. An unrelated early failure (exit 10 for a missing npm, 16, 1) no longer passes.
    letter = _free_drive_letter()
    if letter is None:
        pytest.skip("no free drive letter for SUBST on this host")
    drive = tmp_path / "drive"; drive.mkdir(); work = tmp_path / "work"; work.mkdir()
    bin_dir = drive / PIN_VERSION / "node_modules" / ".bin"; bin_dir.mkdir(parents=True)
    _install_fake_codex(tmp_path, bin_dir)
    decoy = tmp_path / "decoy-bin"; decoy.mkdir(); marker = tmp_path / "npm-ran.txt"
    (decoy / "npm.cmd").write_text(f'@echo off\r\necho ran> "{marker}"\r\nexit /b 0\r\n', encoding="ascii")
    env = dict(os.environ); env["PATH"] = str(decoy) + os.pathsep + env.get("PATH", "")
    env.update(MLV_FAKE_CODEX_VERSION=PIN_VERSION, MLV_FAKE_CODEX_WRITE="deny", MLV_FAKE_CODEX_ORPHAN_PID=str(tmp_path / "orphan.pid"))
    made = subprocess.run(["subst", f"{letter}:", str(drive)], capture_output=True, text=True)
    if made.returncode != 0:
        pytest.skip(f"subst is unavailable here: {made.stdout} {made.stderr}")
    try:
        r = subprocess.run(_r15_promote_args(work, f"{letter}:\\", f"{letter}:\\codex-pin.json", f"{letter}:\\r15-evidence") + ["-Model", "fake-model"],
                           env=env, capture_output=True, text=True, timeout=180)
    finally:
        subprocess.run(["subst", f"{letter}:", "/d"], capture_output=True)
    assert r.returncode == 0 and "PROMOTED codex" in r.stdout, (r.returncode, r.stdout, r.stderr)
    assert "the install prefix" not in r.stdout and "under this file system's case rules" not in r.stdout, (r.stdout, r.stderr)
    assert not marker.exists(), "the control must never reach a package manager"
    steps = {s["name"]: s for s in json.loads((drive / "r15-evidence" / "promotion.json").read_text(encoding="utf-8"))["steps"]}
    assert steps["install"]["outcome"].startswith("SKIPPED"), steps["install"]
    assert (drive / "codex-pin.json").is_file(), "the control publishes its pin"


def test_r15_a2_a_pin_root_on_a_drive_that_does_not_exist_is_a_typed_refusal(tmp_path):
    # r15 pass A2 (Promote-CodexPin.ps1:430), its input: -PinRoot Z:\pin with no Z: drive. The guarded resolution loop left -PinRoot out,
    # so its first resolution threw outside any catch: exit 1 and a raw provider error instead of the typed exit 2.
    letter = _free_drive_letter()
    if letter is None:
        pytest.skip("no free drive letter on this host")
    work = tmp_path / "work"; work.mkdir(); ev = tmp_path / "evidence"
    r = subprocess.run(_r15_promote_args(work, f"{letter}:\\pin", str(tmp_path / "r15-pin.json"), str(ev)),
                       capture_output=True, text=True, timeout=120)
    assert r.returncode == 2, (r.returncode, r.stdout, r.stderr)
    assert f"-PinRoot '{letter}:\\pin' cannot be resolved" in r.stdout, (r.stdout, r.stderr)
    assert not ev.exists() and not (tmp_path / "r15-pin.json").exists(), "an argument refusal creates nothing"


_R15_JOIN_HARNESS = r"""
param([string]$Promoter, [string]$Cases, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Join-UnderDirectory' }, $true)
if ($null -eq $fn) { throw 'missing Join-UnderDirectory' }
. ([scriptblock]::Create($fn.Extent.Text))
# The promoter's own spelling of $pinRootFull (the full path with its trailing separators trimmed), then the join it makes the prefix with.
$rows = @(foreach ($case in (Get-Content -LiteralPath $Cases -Raw | ConvertFrom-Json)) {
    $full = [System.IO.Path]::GetFullPath([string]$case.root).TrimEnd('\', '/')
    Join-UnderDirectory $full ([string]$case.leaf)
})
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress))
"""


def test_r15_a1_the_install_prefix_join_matches_an_ntpath_oracle_on_generated_roots(tmp_path):
    # FIX-ROUND-CLASS-SWEEP-1 item 4 (a path-normalization exactness defect): the prefix the preflight checks is computed for 300 generated
    # -PinRoot spellings (drive roots and directories, back and forward slashes, doubled and trailing separators) and compared with
    # ntpath.join(ntpath.normpath(root), version), the path the install creates. The old Combine('X:', v) gave 'X:v' on every drive root.
    import ntpath
    import random
    rng = random.Random(20261221)
    drive = str(tmp_path)[0].upper()
    segs = ["pin", "codex-pin", "a", "B", "x1"]
    cases = [{"root": drive + ":\\", "leaf": PIN_VERSION}, {"root": drive + ":/", "leaf": PIN_VERSION},
             {"root": drive + ":\\\\", "leaf": PIN_VERSION}, {"root": str(tmp_path) + "\\", "leaf": PIN_VERSION}]
    for _ in range(300):
        parts = [rng.choice(segs) for _ in range(rng.randint(0, 3))]
        root = drive + ":" + rng.choice(["\\", "/"])
        for p in parts:
            root += p + rng.choice(["\\", "/", "\\\\", "//"])
        if rng.random() < 0.5:
            root = root.rstrip("\\/") or root
            if root.endswith(":"):
                root += "\\"
        cases.append({"root": root, "leaf": rng.choice([PIN_VERSION, "0.168.0", "1.2.3-rc.1"])})
    assert sum(1 for c in cases if ntpath.normpath(c["root"]) == drive + ":\\") > 20, "drive roots are well represented"
    harness = tmp_path / "join.ps1"; harness.write_text(_R15_JOIN_HARNESS, encoding="ascii")
    cases_file = tmp_path / "cases.json"; cases_file.write_text(json.dumps(cases), encoding="utf-8")
    out = tmp_path / "join.json"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER_SOURCE),
                           "-Cases", str(cases_file), "-Out", str(out)], capture_output=True, text=True, timeout=120)
    assert done.returncode == 0, (done.stdout, done.stderr)
    rows = json.loads(out.read_text(encoding="utf-8"))
    wrong = [(c, got) for c, got in zip(cases, rows) if got != ntpath.join(ntpath.normpath(c["root"]), c["leaf"])]
    assert not wrong, wrong[:10]


# ---------------------------------------------------------------------------------------------------------------------------------------
# r17: the sol r15 verdict on 6a5bfcc9 (review-pr998-sol-r15-20261221T2118Z), blockers B1-B7 and the hardening item.
# ---------------------------------------------------------------------------------------------------------------------------------------

# B1 (INV-1): the initial version probes and the launch share ONE lane deadline.
_R17_BUDGET_HARNESS = r"""
param([string]$Launcher, [string]$Cases, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Launcher, [ref]$null, [ref]$null)
foreach ($wanted in @('Test-OrdinalMember', 'Resolve-CodexExe', 'Get-VersionProbeBudgetMs')) {
    $wantedName = $wanted
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq $wantedName }, $true)
    if ($null -ne $fn) { . ([scriptblock]::Create($fn.Extent.Text)) }
}
foreach ($wanted in @('CODEX_PIN_EXE_RELATIVE', 'CODEX_PIN_VERSION_PATTERN', 'CODEX_PIN_WINDOWS_SANDBOXES')) {
    $wantedName = $wanted
    $as = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and
        $n.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and $n.Left.VariablePath.UserPath -ceq $wantedName }, $true)
    if ($null -eq $as) { throw "missing $wanted" }
    . ([scriptblock]::Create($as.Extent.Text))
}
# The fake clock: whole ticks, advanced only by the stubbed probe. Get-LaneTimestamp is the launcher's own seam for the clock.
$freq = [double][System.Diagnostics.Stopwatch]::Frequency
$script:fakeTicks = [int64]0
function Get-LaneTimestamp { return $script:fakeTicks }
function Step-FakeClock([double]$Ms) { $script:fakeTicks += [int64]($Ms * $freq / 1000.0) }
# The stubbed probe: answers (after `duration` ms) only if it does so strictly before ITS deadline, else it runs to the deadline and answers nothing.
function Get-CodexCliVersion {
    param([Parameter(Mandatory = $true)][string]$CodexExe, [int]$TimeoutMs = 15000)
    if ($TimeoutMs -le 0) { return $null }
    $private = [string]::Equals($CodexExe, $script:privateExe, [System.StringComparison]::Ordinal)
    $duration = if ($private) { $script:privateMs } else { $script:globalMs }
    if ($duration -lt $TimeoutMs) { Step-FakeClock $duration; return $(if ($private) { '0.0.1' } else { '9.9.9' }) }
    Step-FakeClock $TimeoutMs
    return $null
}
$pinRoot = Join-Path ([System.IO.Path]::GetTempPath()) ('r17-budget-' + [guid]::NewGuid().ToString('N'))
$exeDir = Join-Path $pinRoot '0.168.0\node_modules\.bin'
New-Item -ItemType Directory -Force -Path $exeDir | Out-Null
Set-Content -LiteralPath (Join-Path $exeDir 'codex.cmd') -Value '@echo off' -Encoding ascii
$pinFile = Join-Path $pinRoot 'codex-pin.json'
Set-Content -LiteralPath $pinFile -Value '{"version":"0.168.0","windowsSandbox":"elevated","probedModels":["m"]}' -Encoding ascii
$script:privateExe = [System.IO.Path]::Combine($pinRoot, '0.168.0', $CODEX_PIN_EXE_RELATIVE)
$globalExe = 'C:\r17-global\codex.cmd'
try {
    $rows = @(foreach ($case in (Get-Content -LiteralPath $Cases -Raw | ConvertFrom-Json)) {
        $script:fakeTicks = [int64]0
        $script:privateMs = [double]$case.privateMs; $script:globalMs = [double]$case.globalMs
        # What the launcher does at the lane's start: the shim deadline is the lane's whole budget, counted from the fake origin 0.
        $script:CodexShimDeadline = [int64]([double]$case.timeoutSec * 1000.0 * $freq / 1000.0)
        $cap = [int][math]::Max(1.0, [math]::Min(15000.0, [double]$case.timeoutSec * 1000.0))
        $r = Resolve-CodexExe -ConfiguredExe $globalExe -RealExe $globalExe -ReadLane $true -PinFile $pinFile -PinRoot $pinRoot -VersionTimeoutMs $cap
        [pscustomobject]@{ timeoutSec = $case.timeoutSec; privateMs = $case.privateMs; globalMs = $case.globalMs
            spentMs = [math]::Round($script:fakeTicks * 1000.0 / $freq); pinState = $r.pinState; version = $r.version }
    })
} finally { Remove-Item -LiteralPath $pinRoot -Recurse -Force -ErrorAction SilentlyContinue }
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress -Depth 4))
"""


def _r17_budget_sweep_cases():
    cases = []
    for timeout_sec in (1, 2, 3, 5):
        budget = timeout_sec * 1000
        values = sorted(set(range(0, 3001, 250)) | {budget - 1, budget, budget + 1})
        cases += [{"timeoutSec": timeout_sec, "privateMs": p, "globalMs": g} for p in values for g in values]
    return cases


def _r17_budget_oracle(case):
    """The exact oracle: two probes in sequence, each allowed min(its own cap, what is left of the ONE lane budget), each answering only
    strictly before its allowance. Returns (total ms spent, global probe answered)."""
    budget = case["timeoutSec"] * 1000
    cap = min(15000, max(1, budget))
    first = min(cap, budget)
    spent1 = case["privateMs"] if case["privateMs"] < first else first
    second = min(cap, budget - spent1)
    if second <= 0:
        return spent1, False
    answered = case["globalMs"] < second
    return spent1 + (case["globalMs"] if answered else second), answered


def _r17_run_budget_sweep(tmp_path, launcher):
    """Run the two initial version probes of `launcher` (the launcher's own Resolve-CodexExe, its probe stubbed against a fake clock) over the
    whole sweep. Returns (cases, rows)."""
    cases = _r17_budget_sweep_cases()
    harness = tmp_path / "budget.ps1"; harness.write_text(_R17_BUDGET_HARNESS, encoding="ascii")
    cases_file = tmp_path / "budget-cases.json"; cases_file.write_text(json.dumps(cases), encoding="utf-8")
    out = tmp_path / "budget-rows.json"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Launcher", str(launcher),
                           "-Cases", str(cases_file), "-Out", str(out)], capture_output=True, text=True, timeout=300)
    assert done.returncode == 0, (done.stdout, done.stderr)
    return cases, json.loads(out.read_text(encoding="utf-8"))


def _r17_budget_violations(cases, rows):
    assert len(rows) == len(cases)
    bad = []
    for case, row in zip(cases, rows):
        total, answered = _r17_budget_oracle(case)
        lane_budget = case["timeoutSec"] * 1000
        if row["spentMs"] > lane_budget or row["spentMs"] != total or (row["version"] is not None) != answered:
            bad.append((case, row["spentMs"], total, row["version"]))
    return bad


def test_r17_b1_the_initial_version_probes_share_the_lane_deadline_across_a_fake_clock_sweep(tmp_path):
    # TIMING_SWEEP: inputs = -TimeoutSec {1,2,3,5} x private-probe duration x global-probe duration, each 0..3000 ms in 250 ms steps plus the
    # budget -1, 0, +1 ms; fake clock, no real sleeps. Sol r15 INV-1's input is (2, 1400, 1400): each probe got its own fresh 2 s, 2.8 s in all.
    # Property: the time the two probes spend never exceeds the lane's -TimeoutSec, and equals the exact oracle above, point for point.
    cases, rows = _r17_run_budget_sweep(tmp_path, CANDIDATE)
    assert len(cases) >= 600
    bad = _r17_budget_violations(cases, rows)
    assert not bad, (len(bad), bad[:5])
    assert any(c["timeoutSec"] == 2 and c["privateMs"] == 1500 and c["globalMs"] == 1500 for c in cases), "the finding's input is a sweep point"


def test_r17_b1_the_lane_origin_and_deadline_start_before_the_codex_exe_is_resolved():
    # The sweep above drives Resolve-CodexExe with the deadline set by hand; this pins the launcher's own ordering: the lane's origin, its stopwatch
    # and its shim deadline are taken BEFORE the first probe, and both probes take their budget from that one deadline.
    text = CANDIDATE.read_text(encoding="utf-8")
    origin = ["$startedUtc = (Get-Date).ToUniversalTime()", "$sw         = [System.Diagnostics.Stopwatch]::StartNew()",
              "$script:CodexShimDeadline = [int64]($TimeoutSec * [double][System.Diagnostics.Stopwatch]::Frequency)"]
    resolve = text.index("$CodexExeStamp = Resolve-CodexExe")
    for line in origin:
        assert text.count(line) == 1, line
        assert text.index(line) < resolve, line
    body = text[text.index("function Resolve-CodexExe"):text.index("function Test-PinModelUnprobed")]
    code = [l for l in body.splitlines() if not l.lstrip().startswith("#")]
    probes = [l for l in code if "Get-CodexCliVersion" in l]
    assert len(probes) == 2 and all("Get-VersionProbeBudgetMs -CapMs $VersionTimeoutMs" in l for l in probes), probes


# B2 (INV-2): the promoter's MCP stream cap is applied while the stream is read.
@pytest.mark.parametrize("stream", ["stdout", "stderr", "exit-holding-pipes"])
def test_r17_b2_the_promoter_refuses_an_endless_mcp_listing_as_soon_as_a_stream_crosses_the_cap(tmp_path, stream):
    # r17 adversary A2: "exit-holding-pipes" is a listing whose CLI crosses the cap on stdout and exits at once while a descendant keeps the pipes
    # open: the cap has to bind in the wait that follows the exit too, not only while the CLI is still running.
    # Sol r15 INV-2's input: 1048577 characters on one stream, the CLI left running. The launcher refuses on the first read past its cap; the
    # promoter used to collect until exit, EOF or its 60 s timeout and only then compare the length.
    code, log, ev, step, pin, elapsed = _promote(tmp_path, "deny", {"MLV_FAKE_CODEX_MCP_FLOOD": stream}, timeout=180, read_evidence=False)
    assert code == 17, log
    assert "character cap" in log and "1048576" in log, log
    assert not pin.exists(), "no pin is written for an inventory the launcher cannot read"
    assert elapsed < 45, f"refused after {elapsed:.0f} s: the cap must bind when crossed, not when the 60 s mcp-list timeout fires"


# B3 (INV-3): a failed readback after a successful publication says so.
_R17_HOLD_PIN = "$script:heldPin = [System.IO.File]::Open($PinFile, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::None)"


def _r17_promoter_copy_replacing(tmp_path, old, new):
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    text = PROMOTER.read_text(encoding="utf-8")
    assert text.count(old) == 1, ("the promoter changed shape; update this seam", old)
    (copy_dir / PROMOTER.name).write_text(text.replace(old, new), encoding="utf-8")
    shutil.copyfile(ROOT / "tools" / "coordination" / "resolve-codex-tier.py", copy_dir / "resolve-codex-tier.py")
    return copy_dir / PROMOTER.name


@pytest.mark.parametrize("site", ["after-the-move", "after-the-pending-evidence-write"])
def test_r17_b3_a_pin_that_cannot_be_read_back_is_reported_as_published_not_retargeted(tmp_path, site):
    # Sol r15 INV-3's input: File.Move succeeded, then the readback throws a sharing violation. The pin WAS published at -PinFile; the refusal
    # used to say "a link on it was retargeted". It now names the read failure and the publication state. A second reader holds the pin open
    # with FileShare.None (right after the move, then before the later readback). r18: there is no readback after the PROMOTED write any more
    # (test_r18_a2_*), so that third site is gone.
    if site == "after-the-move":
        promoter = _r17_promoter_copy_replacing(tmp_path, _PIN_MOVE, _PIN_MOVE + "; " + _R17_HOLD_PIN)
    else:
        promoter = _r17_promoter_copy_replacing(tmp_path, "Assert-PinPublished 'after the final evidence write'", _R17_HOLD_PIN + "; Assert-PinPublished 'after the final evidence write'")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=promoter)
    assert code == 16, log
    assert "retargeted" not in log, log
    assert "WAS published" in log and "NOT verified" in log, log
    assert "being used by another process" in log, log


def test_r17_a3_a_pin_that_was_moved_away_after_the_publication_is_not_reported_as_published_at_that_path(tmp_path):
    # Adversary A3 on c56df76e, its input: File.Move succeeded, then another process moved the pin to another name before the readback. The
    # readback is FileNotFound; the refusal said the pin IS published at the old name, where it is absent.
    promoter = _r17_promoter_copy_replacing(tmp_path, _PIN_MOVE, _PIN_MOVE + "; [System.IO.File]::Move($PinFile, $PinFile + '.moved-away')")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=promoter)
    assert code == 16, log
    assert "retargeted" not in log and "IS published" not in log and "WAS published" not in log, log
    assert "no longer holds a file" in log and "NOT at that path" in log, log


def test_r17_a4_the_durable_receipt_never_says_promoted_while_a_final_check_can_still_refuse(tmp_path):
    # Adversary A4 on c56df76e, its input: the evidence says PROMOTED / exit 0, then a later readback refuses (exit 16) and the refusal rewrite fails
    # because a reader holds promotion.json: the receipt kept PROMOTED / 0 beside exit 16. PROMOTED is now written only after the readbacks and the
    # containment re-check, so the receipt a refusal cannot rewrite says PUBLISHED (final checks pending), with no exit code.
    hold_evidence = _HOLD_EVIDENCE
    promoter = _r17_promoter_copy_replacing(
        tmp_path, "Assert-PinPublished 'after the final evidence write'",
        hold_evidence + "; " + _R17_HOLD_PIN + "; Assert-PinPublished 'after the final evidence write'")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=promoter)
    assert code == 16, log
    assert "evidence rewrite failed" in log, log
    assert ev["exitCode"] != 0 and "PROMOTED" not in (ev["result"] or ""), (ev["result"], ev["exitCode"])
    assert ev["result"].startswith("PUBLISHED") and ev["exitCode"] is None, (ev["result"], ev["exitCode"])


def test_r17_b3_a_guard_that_cannot_be_written_is_reported_as_unprovable_not_as_inside_the_evidence_dir(tmp_path):
    # Sibling of INV-3 (fable r15 hardening 4): Test-PinInsideEvidenceNow answered "inside" when its guard file could not be written, and the
    # refusal then said the pin's directory was inside -EvidenceDir. The guard is pointed at a directory that does not exist.
    old = "$nowGuard = Join-Path $EvidenceDir ('.pin-guard-' + [guid]::NewGuid().ToString('N'))"
    promoter = _r17_promoter_copy_replacing(tmp_path, old, "$nowGuard = Join-Path $EvidenceDir 'no-such-subdirectory\\guard'")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=promoter)
    assert code == 16, log
    assert "now inside -EvidenceDir" not in log and "retargeted" not in log, log
    assert "WAS published" in log and "could not be proved" in log, log


# B6 (INV-5): each path argument is resolved once.
_R17_LOOKUP_ONCE = """
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Management.Automation;
public static class MlvLookupOnce {
  static readonly HashSet<string> seen = new HashSet<string>(StringComparer.Ordinal);
  public static string Of(PathIntrinsics paths, string argument) {
    if (!seen.Add(argument)) throw new InvalidOperationException("LOOKUP-TWICE " + argument);
    return paths.GetUnresolvedProviderPathFromPSPath(argument);
  }
}
'@
"""


def test_r17_b6_each_path_argument_is_resolved_exactly_once(tmp_path):
    # Sol r15 INV-5's input: a mapped or removable drive that resolves in the guarded loop and is gone at the second lookup. That drive cannot be
    # produced on demand, so the seam counts: every lookup goes through a class that throws on the SECOND lookup of one argument. The old code looked
    # -PinFile, -EvidenceDir and -PinRoot up again after the loop (exit 1, a raw error, outside the guard); one lookup each leaves nothing to fail.
    text = PROMOTER.read_text(encoding="utf-8")
    lookup = "$ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath("
    assert text.count(lookup) >= 1
    anchor = "$CLEANUP_BUDGET_SEC = 10\n"
    assert text.count(anchor) == 1
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    changed = text.replace(lookup, "[MlvLookupOnce]::Of($ExecutionContext.SessionState.Path, ").replace(anchor, anchor + _R17_LOOKUP_ONCE)
    (copy_dir / PROMOTER.name).write_text(changed, encoding="utf-8")
    shutil.copyfile(ROOT / "tools" / "coordination" / "resolve-codex-tier.py", copy_dir / "resolve-codex-tier.py")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy_dir / PROMOTER.name, read_evidence=False)
    assert "LOOKUP-TWICE" not in log, log
    assert code == 0 and "PROMOTED codex" in log, log


@pytest.mark.parametrize("argument", ["-PinFile", "-EvidenceDir"])
def test_r17_b6_a_pin_file_or_evidence_dir_on_a_drive_that_does_not_exist_is_a_typed_refusal(tmp_path, argument):
    # The siblings of test_r15_a2 (which covers -PinRoot): the same guarded loop has to refuse each of the other two arguments, exit 2, naming it.
    letter = _free_drive_letter()
    if letter is None:
        pytest.skip("no free drive letter on this host")
    work = tmp_path / "work"; work.mkdir()
    pin_file = f"{letter}:\\r17-pin.json" if argument == "-PinFile" else str(tmp_path / "r17-pin.json")
    evidence = f"{letter}:\\r17-evidence" if argument == "-EvidenceDir" else str(tmp_path / "evidence")
    r = subprocess.run(_r15_promote_args(work, str(tmp_path / "install"), pin_file, evidence), capture_output=True, text=True, timeout=120)
    assert r.returncode == 2, (r.returncode, r.stdout, r.stderr)
    assert f"{argument} '{letter}:\\" in r.stdout and "cannot be resolved" in r.stdout, (r.stdout, r.stderr)
    assert not (tmp_path / "install").exists() and not (tmp_path / "evidence").exists() and not (tmp_path / "r17-pin.json").exists()


# B5 (INV-5): the install prefix is compared with -PinFile by where each really is.
@pytest.mark.parametrize("alias_side", ["pin-root-is-the-alias", "pin-file-is-the-alias"])
def test_r17_b5_an_install_prefix_reached_through_a_drive_alias_is_refused_before_anything_is_created(tmp_path, alias_side):
    # Sol r15 INV-5's input: -PinRoot spelled through a drive alias (SUBST) and -PinFile spelled physically as the same <root>\<version>
    # directory (and the mirror image). The name comparison missed it; the evidence dir and the version directory were created before the refusal.
    letter = _free_drive_letter()
    if letter is None:
        pytest.skip("no free drive letter for SUBST on this host")
    install = tmp_path / "install"; install.mkdir(); work = tmp_path / "work"; work.mkdir(); ev = tmp_path / "evidence"
    made = subprocess.run(["subst", f"{letter}:", str(install)], capture_output=True, text=True)
    if made.returncode != 0:
        pytest.skip(f"subst is unavailable here: {made.stdout} {made.stderr}")
    if alias_side == "pin-root-is-the-alias":
        pin_root, pin_file = f"{letter}:\\", str(install / PIN_VERSION)
    else:
        pin_root, pin_file = str(install), f"{letter}:\\{PIN_VERSION}"
    try:
        r = subprocess.run(_r15_promote_args(work, pin_root, pin_file, str(ev)), capture_output=True, text=True, timeout=120)
    finally:
        subprocess.run(["subst", f"{letter}:", "/d"], capture_output=True)
    assert r.returncode == 2 and "nothing created" in r.stdout, (r.returncode, r.stdout, r.stderr)
    assert not ev.exists(), "an argument refusal creates no evidence dir"
    assert list(install.iterdir()) == [], "an argument refusal creates no install prefix"


def _r17_make_junction(link, target):
    made = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True, text=True)
    if made.returncode != 0:
        pytest.skip(f"a junction cannot be made here: {made.stdout} {made.stderr}")


def test_r17_a5_a_pin_inside_the_evidence_dir_through_a_junction_is_refused_before_anything_is_created(tmp_path):
    # Adversary A5 on c56df76e, its input: -EvidenceDir <shared>\out (absent) and -PinFile <alias>\out\pin.json, <alias> a junction to <shared>. The
    # lexical spellings differ; by final path the pin is INSIDE the evidence dir. The final-path preflight only tested the pin as an ancestor of the
    # created directories, so New-Item created <shared>\out and the marker check refused afterwards.
    shared = tmp_path / "shared"; shared.mkdir(); alias = tmp_path / "alias"; _r17_make_junction(alias, shared)
    work = tmp_path / "work"; work.mkdir()
    r = subprocess.run(_r15_promote_args(work, str(tmp_path / "install"), str(alias / "out" / "pin.json"), str(shared / "out")),
                       capture_output=True, text=True, timeout=120)
    assert r.returncode == 2 and "nothing created" in r.stdout and "-EvidenceDir" in r.stdout, (r.returncode, r.stdout, r.stderr)
    assert not (shared / "out").exists() and not (tmp_path / "install").exists(), "an argument refusal creates nothing"


def test_r17_a6_a_drive_root_argument_keeps_its_separator_before_the_final_path_lookup():
    # Adversary A6 (advisory, in scope): the argument is trimmed to 'C:' and a lookup of 'C:' is drive-RELATIVE (the process's current directory on that
    # drive), so the preflight judged the wrong directory. The helper that asks the operating system gets the root with its separator.
    text = PROMOTER_SOURCE.read_text(encoding="utf-8")
    start = text.index("$pinFinal = [System.IO.Path]::Combine((Get-FinalDirectoryPath")
    block = text[start:text.index("nothing created\"; exit 2", start)]
    assert "Get-FinalDirectoryPath $finalTarget[1]" not in block, "a trimmed drive root must not reach the final-path lookup as 'C:'"
    assert "Join-UnderDirectory $finalTarget[1] ''" in block or "-match '^[A-Za-z]:$'" in block, block


# r18 (adversary pass 16 on 9bcc51a6): the narrow round. A1 (which replaces the structural r17 A1 row), A2, A3.
_R18_ORIGIN_HARNESS = r"""
param([string]$Launcher, [string]$Cases, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Launcher, [ref]$null, [ref]$null)
# The fake clock: both ways the launcher can read or start a clock are pointed at $script:now (whole stopwatch ticks).
$freq = [double][System.Diagnostics.Stopwatch]::Frequency
$script:now = [int64]0
function Get-FakeTimestamp { return $script:now }
function New-FakeStopwatch {
    $w = [pscustomobject]@{ Origin = $script:now }
    $w | Add-Member ScriptProperty ElapsedTicks { $script:now - $this.Origin }
    $w | Add-Member ScriptProperty Elapsed { [timespan]::FromTicks([int64](($script:now - $this.Origin) * 1e7 / $freq)) }
    return $w
}
function ConvertTo-Faked([string]$Text) {
    return $Text.Replace('[System.Diagnostics.Stopwatch]::GetTimestamp()', '(Get-FakeTimestamp)').Replace('[System.Diagnostics.Stopwatch]::StartNew()', '(New-FakeStopwatch)').Replace('(Get-Date).ToUniversalTime()', '(Get-FakeTimestamp)')
}
foreach ($wanted in @('Get-LaneTimestamp', 'Get-VersionProbeBudgetMs', 'Get-CodexShimDeadline')) {
    $wantedName = $wanted
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq $wantedName }, $true)
    if ($null -eq $fn) { throw "missing $wanted" }
    . ([scriptblock]::Create((ConvertTo-Faked $fn.Extent.Text)))
}
# The launcher's own lane-start statements: every top-level assignment to the names below, in file order, up to the first codex exe resolution.
$start = @(); $seenStopwatch = $false
foreach ($st in $ast.EndBlock.Statements) {
    if ($st.Extent.Text.Contains('Resolve-CodexExe -ConfiguredExe')) { if ($seenStopwatch) { break } }
    if ($st -isnot [System.Management.Automation.Language.AssignmentStatementAst]) { continue }
    if ($st.Left.Extent.Text -in @('$laneOriginTimestamp', '$startedUtc', '$sw', '$script:CodexShimDeadline')) {
        if ($st.Right.Extent.Text -ceq '$null') { continue }
        $start += (ConvertTo-Faked $st.Extent.Text); if ($st.Left.Extent.Text -ceq '$sw') { $seenStopwatch = $true }
    }
}
if (-not $seenStopwatch -or $start.Count -lt 3) { throw "the lane-start statements were not found ($($start.Count))" }
$blocks = @($start | ForEach-Object { [scriptblock]::Create($_) })
# The deadline the tier resolver, the MCP listing and the launch are held to: what is left of -TimeoutSec on $sw.
$rows = @(foreach ($case in (Get-Content -LiteralPath $Cases -Raw | ConvertFrom-Json)) {
    $TimeoutSec = [int]$case.timeoutSec; $script:now = [int64](7 * $freq); $script:CodexShimDeadline = $null
    $t0 = $script:now
    foreach ($b in $blocks) { . $b; $script:now += [int64]([double]$case.gapMs * $freq / 1000.0) }
    $script:now = [math]::Max($script:now, $t0 + [int64]([double]$case.atMs * $freq / 1000.0))
    $laneLeft = [math]::Max(0.0, [math]::Floor($TimeoutSec * 1000.0 - $sw.Elapsed.TotalMilliseconds))
    [pscustomobject]@{ laneLeftMs = $laneLeft; stampLateMs = ($startedUtc - $sw.Origin) * 1000.0 / $freq; probeLeftMs = (Get-VersionProbeBudgetMs -CapMs 2000000)
        readLeftMs = [math]::Max(0.0, [math]::Floor(((Get-CodexShimDeadline -Ms 2000000000) - (Get-LaneTimestamp)) * 1000.0 / $freq)) }
})
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress))
"""


def test_r18_a1_the_shim_budget_and_the_lane_budget_expire_together_across_a_deschedule_sweep(tmp_path):
    # Adversary pass 16 A1, its input: -TimeoutSec 1, the launcher descheduled 350 ms between the origin timestamp and the stopwatch start. The shim
    # deadline then expired 350 ms before the lane's own. The launcher's own lane-start statements run against a fake clock that moves `gap` ms
    # after EACH of them. Property: at every instant the version-probe budget, the shim-read deadline and the lane's remaining budget are equal.
    # TIMING_SWEEP: inputs = -TimeoutSec {1,2,5} x gap 0..1000 ms in 25 ms steps x read instant {0, half, budget -1, 0, +1, +1500} ms.
    cases = [{"timeoutSec": t, "gapMs": gap, "atMs": at} for t in (1, 2, 5) for gap in range(0, 1001, 25)
             for at in (0, t * 500, t * 1000 - 1, t * 1000, t * 1000 + 1, t * 1000 + 1500)]
    harness = tmp_path / "origin.ps1"; harness.write_text(_R18_ORIGIN_HARNESS, encoding="ascii")
    cases_file = tmp_path / "origin-cases.json"; cases_file.write_text(json.dumps(cases), encoding="utf-8")
    out = tmp_path / "origin-rows.json"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Launcher", str(CANDIDATE),
                           "-Cases", str(cases_file), "-Out", str(out)], capture_output=True, text=True, timeout=300)
    assert done.returncode == 0, (done.stdout, done.stderr)
    rows = json.loads(out.read_text(encoding="utf-8"))
    assert len(rows) == len(cases) == 738
    assert any(r["laneLeftMs"] > 0 for r in rows) and any(r["laneLeftMs"] == 0 for r in rows), "both sides of the bound are swept"
    bad = [(c, r) for c, r in zip(cases, rows) if not (r["laneLeftMs"] == r["probeLeftMs"] == r["readLeftMs"])]
    assert not bad, (len(bad), bad[:5])
    # Adversary pass 17 A2, its input: a 120 s pause between the stopwatch start and the UTC stamp. The receipt's start (and the containment deadline and
    # the in-flight window check-lane-model-currency.py derive from it) then sat later than the budget's origin. The stamp is never late.
    late = [(c, r) for c, r in zip(cases, rows) if r["stampLateMs"] > 0]
    assert not late, (len(late), late[:5])


def test_r18_a1_the_launcher_reads_no_clock_beside_the_lane_stopwatch_for_the_shim_budget():
    code = [l for l in CANDIDATE.read_text(encoding="utf-8").splitlines() if not l.lstrip().startswith("#")]
    assert not [l for l in code if "Stopwatch]::GetTimestamp()" in l], "every shim and probe budget reads $sw through Get-LaneTimestamp"
    assert sum(1 for l in code if l.startswith("$sw ") and "StartNew()" in l) == 1, "one lane origin"


def test_r18_a2_a_refusal_can_never_stand_beside_a_durable_promoted_receipt(tmp_path):
    # Adversary pass 16 A2, its input: right after the PROMOTED receipt landed, one reader holds promotion.json (FileShare.Read) and another holds
    # the pin (FileShare.None). The readback after that write refused with exit 16, its rewrite failed, and PROMOTED / 0 stood beside exit 16.
    move = "        [System.IO.File]::Move($evidenceTemp, $evidenceFile, $true)\n"
    promoter = _r17_promoter_copy_replacing(
        # the second reader is another process: if the promoter's own hold refuses it, that failure is the reader's, never the promoter's
        tmp_path, move, move + "        if ($evidence.exitCode -eq 0) { " + _HOLD_EVIDENCE + "; try { " + _R17_HOLD_PIN + " } catch { } }\n")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=promoter)
    assert ev["result"].startswith("PROMOTED") and ev["exitCode"] == 0, (ev["result"], ev["exitCode"])
    assert code == ev["exitCode"], (code, log)


def test_r18_a2_nothing_after_the_promoted_receipt_can_refuse():
    text = PROMOTER_SOURCE.read_text(encoding="utf-8")
    tail = text[text.index("$evidence.result = $promotedText; $evidence.exitCode = 0"):]
    lines = [l.strip() for l in tail.splitlines()[1:] if l.strip() and not l.lstrip().startswith("#")]
    assert lines[0] == "if (-not (Write-Evidence)) {" and lines[3] == "}", lines
    rest = [l for l in lines[4:] if l != "} finally { if ($null -ne $script:pinHold) { $script:pinHold.Dispose() } }"]
    assert len(rest) == 2 and rest[0].startswith("Write-Host ") and rest[1] == "exit 0", rest


def test_r18_p17_a1_another_promotion_cannot_replace_the_pin_between_the_last_readback_and_the_promoted_receipt(tmp_path):
    # Adversary pass 17 A1, its input: promotion A is paused after its last readback, promotion B publishes ITS pin at the same -PinFile, then A writes
    # PROMOTED / 0 and exits 0 over B's bytes. B's publication (a File.Move with overwrite) is played at exactly that point.
    anchor = "$evidence.result = $promotedText; $evidence.exitCode = 0"
    other = "try { [System.IO.File]::WriteAllText($PinFile + '.b', 'B'); [System.IO.File]::Move($PinFile + '.b', $PinFile, $true) } catch { Write-Host 'B-REFUSED' }; "
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=_r17_promoter_copy_replacing(tmp_path, anchor, other + anchor))
    assert code == 0 and ev["exitCode"] == 0, log
    assert pin.read_text(encoding="utf-8") != "B", "exit 0 and a PROMOTED receipt over another promotion's pin"
    assert "B-REFUSED" in log and json.loads(pin.read_text(encoding="utf-8"))["version"] == PIN_VERSION, log


_R18_PUMP_HARNESS = r"""
param([string]$Promoter, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Promoter, [ref]$null, [ref]$null)
$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Initialize-CappedStreamType' }, $true)
. ([scriptblock]::Create($fn.Extent.Text)); Initialize-CappedStreamType
Add-Type -TypeDefinition @'
using System;
using System.IO;
public sealed class FaultingReader : TextReader {
  readonly int good; readonly string fault; int reads;
  public FaultingReader(int good, string fault) { this.good = good; this.fault = fault; }
  public override int Read(char[] b, int i, int n) {
    if (reads++ < good) { b[i] = '['; b[i + 1] = ']'; return 2; }
    if (fault == "io") throw new IOException("injected"); if (fault == "disposed") throw new ObjectDisposedException("injected");
    return 0;
  }
}
'@
$rows = @(foreach ($fault in @('none', 'io', 'disposed')) { foreach ($good in 0..4) {
    $s = [MlvCappedStream]::new([FaultingReader]::new($good, $fault), 1000)
    try { [void]$s.Pump.Wait(20000) } catch { }
    [pscustomobject]@{ fault = $fault; good = $good; ok = $s.Pump.IsCompletedSuccessfully; text = $(if ($s.Pump.IsCompletedSuccessfully) { $s.Pump.Result } else { $null }) }
} })
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress))
"""


def test_r18_p17_a3_a_stream_read_that_faults_is_never_a_successful_prefix(tmp_path):
    # Adversary pass 17 A3, its input: the listing's first read returns '[]', the next read throws IOException. The capped pump swallowed the fault and
    # answered '[]', an empty inventory, so no MCP server was disabled. Only end of stream (or the cap) completes the pump.
    harness = tmp_path / "pump.ps1"; harness.write_text(_R18_PUMP_HARNESS, encoding="ascii"); out = tmp_path / "pump.json"
    done = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Promoter", str(PROMOTER_SOURCE), "-Out", str(out)],
                          capture_output=True, text=True, timeout=120)
    assert done.returncode == 0, (done.stdout, done.stderr)
    rows = json.loads(out.read_text(encoding="utf-8")); assert len(rows) == 15
    for row in rows:
        assert row["ok"] is (row["fault"] == "none") and row["text"] == ("[]" * row["good"] if row["ok"] else None), row


_R19_PROBE_HARNESS = r"""
param([string]$Launcher, [string]$Cases, [string]$Out)
$ErrorActionPreference = 'Stop'; Set-StrictMode -Version Latest
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Launcher, [ref]$null, [ref]$null)
foreach ($wanted in @('Get-CodexCliVersion', 'Get-VersionProbeBudgetMs', 'Get-CodexShimDeadline')) {
    $wantedName = $wanted
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq $wantedName }, $true)
    . ([scriptblock]::Create($fn.Extent.Text))
}
# The fake lane clock, in stopwatch ticks. The lookup is counted and answers "no such file", so a probe that is allowed to start ends right there.
$freq = [double][System.Diagnostics.Stopwatch]::Frequency
$script:now = [int64]0; $script:looked = 0
function Get-LaneTimestamp { return $script:now }
function Test-Path { $script:looked++; return $false }
$rows = @(foreach ($case in (Get-Content -LiteralPath $Cases -Raw | ConvertFrom-Json)) {
    $script:CodexShimDeadline = [int64]([double]$case.laneMs * $freq / 1000.0); $script:looked = 0
    $script:now = [int64]([double]$case.sampleMs * $freq / 1000.0)
    $budget = if ($case.sampled) { Get-VersionProbeBudgetMs -CapMs 15000 } else { 15000 }
    $script:now += [int64]([double]$case.gapMs * $freq / 1000.0)
    [void](Get-CodexCliVersion -CodexExe 'C:\stalled\codex.cmd' -TimeoutMs $budget)
    $script:looked
})
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress))
"""


def test_r19_b2_a_version_probe_whose_budget_expired_before_it_was_entered_starts_no_file_lookup(tmp_path):
    # Sol r18 blocker 2, its input: a 1000 ms lane samples 1 ms left at 999 ms, is descheduled, and enters the version helper at 1001 ms: the lookup was
    # started on the stale sample and can stall past the deadline. The real budget sample, deadline and helper run on a fake clock.
    # TIMING_SWEEP: inputs = lane budget {1000, 2000} ms x sample instant -30..+5 ms around it x deschedule 0..40 ms, 1 ms steps, for a sampled budget and for
    # a caller that passes the default cap. Property: the lookup starts exactly when the lane's budget is unspent at the helper's entry. A 0 ms budget
    # (adversary pass 17 A5, whose row this replaces) is the sample instants at or past the deadline.
    cases = [{"laneMs": lane, "sampleMs": lane + at, "gapMs": gap, "sampled": sampled}
             for lane in (1000, 2000) for at in range(-30, 6) for gap in range(0, 41) for sampled in (True, False)]
    harness = tmp_path / "probe.ps1"; harness.write_text(_R19_PROBE_HARNESS, encoding="ascii")
    cases_file = tmp_path / "probe-cases.json"; cases_file.write_text(json.dumps(cases), encoding="utf-8"); out = tmp_path / "probe-rows.json"
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Launcher", str(CANDIDATE), "-Cases", str(cases_file), "-Out", str(out)],
                       capture_output=True, text=True, timeout=300)
    assert r.returncode == 0, (r.stdout, r.stderr)
    rows = json.loads(out.read_text(encoding="utf-8")); assert len(rows) == len(cases) == 5904
    assert {"laneMs": 1000, "sampleMs": 999, "gapMs": 2, "sampled": True} in cases and set(rows) == {0, 1}
    bad = [(c, looked) for c, looked in zip(cases, rows) if looked != (1 if c["sampleMs"] + c["gapMs"] < c["laneMs"] else 0)]
    assert not bad, (len(bad), bad[:5])


# r19 (sol r18 blocker 1): a TextReader whose reads throw stands in for one stream of one named step, on whichever read route that step takes.
_R19_FAULT_READER = r"""
Add-Type -TypeDefinition @'
using System.IO;
public sealed class MlvFaultingReader : TextReader { public override int Read(char[] b, int i, int n) { throw new IOException("injected-read-fault"); } }
'@
"""


@pytest.mark.parametrize("step_name,stream", [("mcp-list", "stderr"), ("mcp-list", "stdout"), ("sandbox-probe-elevated", "stderr"),
                                              ("write-probe", "stdout"), ("write-probe-control", "stderr"), ("exec-probe:fake-model", "stdout")])
def test_r19_b1_a_stream_read_that_faults_refuses_the_promotion_and_names_the_stream(tmp_path, step_name, stream):
    # Sol r18 blocker 1, its input: `codex mcp list` answers [] on stdout, its stderr read throws IOException, the CLI exits 0. The fault counted as a
    # completed read, the step was OK with an empty stderr and the promotion went on. The other rows are the same conversion on the uncapped route.
    text = PROMOTER.read_text(encoding="utf-8"); anchor = "$CLEANUP_BUDGET_SEC = 10\n"
    source = {"stdout": "$p.StandardOutput", "stderr": "$p.StandardError"}[stream]
    old = [f"[MlvCappedStream]::new({source}, ", f"{source}.ReadToEndAsync()"]
    assert text.count(anchor) == 1 and all(text.count(o) == 1 for o in old), "the promoter's stream reads moved; update this seam"
    faulty = f"$(if ($Step -ceq '{step_name}') {{ [MlvFaultingReader]::new() }} else {{ {source} }})"
    for o in old:
        text = text.replace(o, o.replace(source, faulty))
    copy_dir = tmp_path / "promoter-copy"; copy_dir.mkdir()
    (copy_dir / PROMOTER.name).write_text(text.replace(anchor, anchor + _R19_FAULT_READER), encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy_dir / PROMOTER.name)
    assert code == 17 and f"REFUSED exit 17 -- {step_name}: stream-read-faulted: {stream} (" in log and "injected-read-fault" in log, log
    assert step[step_name]["outcome"].startswith(f"FAILED: stream-read-faulted: {stream} (") and ev["exitCode"] == 17, step[step_name]
    assert not pin.exists() and (step_name.startswith("exec-probe") or not [n for n in step if n.startswith("exec-probe")]), "no pin, and no exec probe after the fault"


@pytest.mark.parametrize("argument", ["-EvidenceDir", "-PinRoot", "-PinFile"])
def test_r18_a3_a_path_on_a_session_only_drive_is_used_by_its_saved_filesystem_path(tmp_path, argument):
    # Adversary pass 16 A3, its input: a FileSystem PSDrive that exists only in the calling PowerShell session. The guarded lookup resolves it, but the
    # evidence dir was created and resolved again through the original spelling, which System.IO cannot open: exit 2 with <root>\evidence
    # already created. Each argument in turn is spelled through the session drive; the run has to reach PROMOTED on the real directory.
    letter = _free_drive_letter()
    if letter is None:
        pytest.skip("no free drive letter on this host")
    scratch = tmp_path / "scratch"; work = tmp_path / "work"; work.mkdir()
    bin_dir = scratch / "install" / PIN_VERSION / "node_modules" / ".bin"; bin_dir.mkdir(parents=True)
    _install_fake_codex(tmp_path, bin_dir)
    leaves = {"-EvidenceDir": "evidence", "-PinRoot": "install", "-PinFile": "codex-pin.json"}
    paths = {name: (f"{letter}:\\{leaf}" if name == argument else str(scratch / leaf)) for name, leaf in leaves.items()}
    q = lambda s: "'" + str(s).replace("'", "''") + "'"
    command = (f"$null = New-PSDrive -Name {letter} -PSProvider FileSystem -Root {q(scratch)}; & {q(PROMOTER)} -Version {PIN_VERSION} "
               f"-WorkDir {q(work)} -WindowsSandbox elevated -Model fake-model " + " ".join(f"{k} {q(v)}" for k, v in paths.items())
               + "; exit $LASTEXITCODE")
    env = dict(os.environ, MLV_FAKE_CODEX_VERSION=PIN_VERSION, MLV_FAKE_CODEX_WRITE="deny", MLV_FAKE_CODEX_ORPHAN_PID=str(tmp_path / "orphan.pid"))
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-Command", command], env=env, capture_output=True, text=True, timeout=180)
    assert r.returncode == 0 and "PROMOTED codex" in r.stdout, (r.returncode, r.stdout, r.stderr)
    receipt = json.loads((scratch / "evidence" / "promotion.json").read_text(encoding="utf-8"))
    pin = json.loads((scratch / "codex-pin.json").read_text(encoding="utf-8"))
    assert receipt["exitCode"] == 0 and Path(pin["promotionEvidence"]) == scratch / "evidence" / "promotion.json", pin["promotionEvidence"]
    assert Path(receipt["exe"]) == bin_dir / "codex.cmd", receipt["exe"]


# r20 (adversary pass 19 on 9ea0b13a): A1 and A2 in the launcher's tier resolution, A3 and A4 in the promoter.
_R20_RESOLVER_HARNESS = r"""
param([string]$Launcher, [string]$Cases, [string]$Out)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Launcher, [ref]$null, [ref]$null)
function Get-StatementsFrom([string]$Name) {
    $first = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -ceq $Name }, $true)
    $all = @($first.Parent.Statements); return $all[([array]::IndexOf($all, $first))..($all.Count - 1)]
}
# A1: the launcher's own deadline statement and the resolver call that follows it. A2: its own drain statements, up to the exit code read.
$callText = (@(Get-StatementsFrom '$resolverDeadlineMs')[0..1] | ForEach-Object { $_.Extent.Text }) -join "`n"
$drainText = (@(foreach ($st in (Get-StatementsFrom '$resolverDrained')) { if ($st.Extent.Text.StartsWith('$resolverExit =')) { break }; $st.Extent.Text })) -join "`n"
$callBlock = [scriptblock]::Create($callText); $drainBlock = [scriptblock]::Create($drainText)
# The fake lane clock: every read returns now, then moves on by `step`.
$script:nowMs = 0.0; $script:stepMs = 0.0
$sw = [pscustomobject]@{}
$sw | Add-Member ScriptProperty Elapsed { $at = $script:nowMs; $script:nowMs += $script:stepMs; [pscustomobject]@{ TotalMilliseconds = $at } }
$cfg = [pscustomobject]@{ tier = 'sol' }; $PYTHON_EXE = 'python.exe'; $CODEX_TIER_RESOLVER_TIMEOUT_MS = 30000
function Resolve-CodexModelTier($Tier, $PythonExe, $Clock, $DeadlineMs) {
    $script:nowMs = $DeadlineMs + [double]$case.endMs
    if ($case.kind -ceq 'timeout') { throw "codex-tier-resolution-failed: tier 'sol' resolver timed out after 1 s" }
    if ($case.kind -ceq 'other') { throw "codex-tier-resolution-failed: tier 'sol' did not resolve: resolver timed out (quoted)" }
    return [pscustomobject]@{ Model = 'gpt-6.2-sol' }
}
function Get-Read([string]$Kind) {
    $source = [System.Threading.Tasks.TaskCompletionSource[string]]::new()
    if ($Kind -ceq 'done') { $source.SetResult('x') } elseif ($Kind -ceq 'fault') { $source.SetException([System.IO.IOException]::new('injected-read-fault')) }
    return $source.Task
}
$rows = @(foreach ($case in (Get-Content -LiteralPath $Cases -Raw | ConvertFrom-Json)) {
    $got = 'returned'
    try {
        if ($case.part -ceq 'call') {
            $TimeoutSec = [int]$case.laneSec; $script:stepMs = 0.0; $script:nowMs = [double]$case.entryMs
            . $callBlock
        } else {
            $Tier = 'sol'; $TimeoutMs = 1000.0; $DeadlineMs = 1000.0; $Clock = $sw; $resolverJob = [IntPtr]::Zero
            $resolverStdout = Get-Read 'done'; $resolverStderr = Get-Read $case.kind
            $script:stepMs = [double]$case.stepMs; $script:nowMs = [double]$case.atMs
            . $drainBlock
        }
    } catch {
        $got = if ($_.Exception -is [TimeoutException]) { 'lane-timeout' } elseif ($_.Exception.Message -clike '*output could not be read: injected-read-fault') { 'read-fault' }
            elseif ($_.Exception.Message -clike "codex-tier-resolution-failed: tier 'sol' resolver timed out*") { 'resolver-timeout' }
            elseif ($_.Exception.Message -clike 'codex-tier-resolution-failed:*') { 'resolver-failed' } else { "raw: $($_.Exception.Message)" }
    }
    $got
})
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject $rows -Compress))
"""


def _r20_resolver_rows(tmp_path, cases):
    harness = tmp_path / "resolver.ps1"; harness.write_text(_R20_RESOLVER_HARNESS, encoding="ascii")
    cases_file = tmp_path / "resolver-cases.json"; cases_file.write_text(json.dumps(cases), encoding="utf-8"); out = tmp_path / "resolver-rows.json"
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(harness), "-Launcher", str(CANDIDATE), "-Cases", str(cases_file), "-Out", str(out)],
                       capture_output=True, text=True, timeout=300)
    assert r.returncode == 0, (r.stdout[-1500:], r.stderr[-1500:])
    rows = json.loads(out.read_text(encoding="utf-8")); assert len(rows) == len(cases)
    return rows


def test_r20_a1_a_lane_budget_that_ends_in_the_tier_resolver_is_the_lane_timeout_across_the_sweep(tmp_path):
    # Adversary pass 19 A1, its inputs: -TimeoutSec 0, and a 1 s lane that reaches the resolver at 1001 ms. Both ended 127 (failed), not 124.
    # TIMING_SWEEP: inputs = lane budget {0, 1, 29, 30, 31, 60} s x resolver entry (0..2000 ms by 100, and the budget -1, 0, +1 ms) x end of the resolver
    # around its own deadline (-1 to +40 ms) x {timeout, another failure, success}. Property: the lane's timeout exactly when the lane's deadline is the
    # one that stopped the resolver or has passed when the failure is seen; the resolver's own 30 s cap and other failures inside the budget keep theirs.
    cases = [{"part": "call", "laneSec": lane, "entryMs": entry, "endMs": end, "kind": kind} for lane in (0, 1, 29, 30, 31, 60)
             for entry in sorted({*range(0, 2001, 100), max(0, lane * 1000 - 1), lane * 1000, lane * 1000 + 1})
             for end in (-1.0, -0.5, 0.0, 0.5, 1.0, 40.0) for kind in ("timeout", "other", "ok")]
    def want(c):
        lane = c["laneSec"] * 1000.0; deadline = min(c["entryMs"] + 30000.0, lane)
        if c["kind"] == "ok":
            return "returned"
        if deadline + c["endMs"] >= lane or (c["kind"] == "timeout" and deadline >= lane):
            return "lane-timeout"
        return "resolver-timeout" if c["kind"] == "timeout" else "resolver-failed"
    assert {want(c) for c in cases} == {"returned", "lane-timeout", "resolver-timeout", "resolver-failed"}, "both sides of both deadlines are swept"
    bad = [(c, got, want(c)) for c, got in zip(cases, _r20_resolver_rows(tmp_path, cases)) if got != want(c)]
    assert not bad, (len(bad), len(cases), bad[:5])


def test_r20_a2_a_faulted_resolver_read_is_not_a_timeout_across_the_deadline_sweep(tmp_path):
    # Adversary pass 19 A2. TIMING_SWEEP: inputs = the instant of the drain (970..1005 ms by 1, against a 1000 ms deadline) x the time each clock read takes
    # {0, 0.5, 1, 3} ms x stderr {done, fault, pending}. Property: a fault seen inside the deadline is a read failure; anything at or past it is a timeout.
    cases = [{"part": "drain", "atMs": at, "stepMs": step, "kind": kind} for at in range(970, 1006) for step in (0.0, 0.5, 1.0, 3.0)
             for kind in ("done", "fault", "pending")]
    def want(c):
        inside = c["atMs"] + c["stepMs"] < 1000.0   # the clock read after the drain
        return {"done": "returned", "fault": "read-fault"}.get(c["kind"], "resolver-timeout") if inside else "resolver-timeout"
    bad = [(c, got, want(c)) for c, got in zip(cases, _r20_resolver_rows(tmp_path, cases)) if got != want(c)]
    assert not bad, (len(bad), len(cases), bad[:5])


def test_r20_a2_a_resolver_whose_stderr_read_faults_fails_as_a_read_fault_with_budget_left(fixture_tree):
    # Adversary pass 19 A2, its input: the resolver exits 0 with a complete stdout, and the stderr read ends in an IOException long before the deadline.
    # The launcher reported a timeout and a child holding the pipes.
    read = "$resolverStderr = $resolverProc.StandardError.ReadToEndAsync()"
    def mutation(text):
        assert text.count(read) == 1, "the resolver's stderr read moved; update this fixture mutation"
        return text.replace(read, "$resolverStderr = [System.Threading.Tasks.Task]::FromException[string]([System.IO.IOException]::new('injected-read-fault'))")
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    r = run_lane(cmd, env, timeout=140)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode == 127 and q["state"] == "failed" and q["timedOut"] is False, (r.returncode, q["state"], q.get("failure"))
    assert q["failure"].startswith("codex-tier-resolution-failed:") and "output could not be read: injected-read-fault" in q["failure"], q["failure"]
    assert "timed out" not in q["failure"] and not (fixture_tree["root"] / "args.json").exists(), q["failure"]


def test_r20_a3_a_failed_receipt_write_does_not_claim_the_pin_another_promotion_has_replaced(tmp_path):
    # Adversary pass 19 A3, its input: promotion B publishes at the same -PinFile after A's readback, then A's next receipt write meets a reader. A said
    # its own pin IS published there. The control (no B) is test_codex_pin_promoter_refuses_when_its_final_evidence_cannot_be_written.
    anchor = '$publishedPending = "PUBLISHED codex'
    other = "[System.IO.File]::WriteAllText($PinFile + '.b', 'B'); [System.IO.File]::Move($PinFile + '.b', $PinFile, $true); " + _HOLD_EVIDENCE + "; "
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=_r17_promoter_copy_replacing(tmp_path, anchor, other + anchor))
    assert code == 16 and pin.read_text(encoding="utf-8") == "B", log
    assert "IS published" not in log and "this run's pin WAS published at" in log and "does not confirm it is still there" in log, log


@pytest.mark.parametrize("step_name,want", [("sandbox-probe-elevated", 17), ("write-probe-control", 17), ("mcp-list", 17), ("exec-probe:fake-model", 17),
                                            ("resolve-tiers", 18)])
def test_r20_a4_a_promotion_step_whose_child_cannot_be_started_is_a_recorded_refusal(tmp_path, step_name, want):
    # Adversary pass 19 A4, its input: the install vanishes after the version check. Process.Start threw past every refusal, so promotion.json stayed
    # STARTED and the script ended in a raw error. resolve-tiers is the control: its caller already refused, as exit 18, and still does.
    old = "    $psi.FileName = $Exe\n"
    new = f"    $psi.FileName = $(if ($Step -ceq '{step_name}') {{ $Exe + '.gone' }} else {{ $Exe }})\n"
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=_r17_promoter_copy_replacing(tmp_path, old, new),
                                           model=None if step_name == "resolve-tiers" else "fake-model")
    assert code == want and f"REFUSED exit {want} -- " in log, log
    assert ev["exitCode"] == want and ev["result"].startswith("REFUSED: "), (ev["result"], ev["exitCode"])
    assert step[step_name]["outcome"].startswith("FAILED: start-failed: " if want == 17 else "FAILED: "), step[step_name]
    assert not pin.exists()


# B7 (INV-6) and the hardening item: the fixture-cleanup helpers.
def test_r17_b7_a_process_created_after_the_pid_file_was_written_is_never_the_fixtures_process():
    # Sol r15 INV-6's input: pid file mtime 1000000000 ns, the number reused by a process created at 1050000000 ns (50 ms later). The old 100 ms of
    # slack took it for the fixture's own. Swept from 1 s before the write to 200 ms after it, at 1 ms steps and at +-1 ns around each edge.
    written = 1_000_000_000
    assert _pid_file_names_process(1_050_000_000, written) is False
    one_tick = 15_625_000   # the coarse clock's tick: how far a file's last-write time can lag the moment of the write
    # r17 (adversary A7): no gray zone. A creation time up to one tick after the file's last-write time is the clock's lag; anything later (the
    # adversary's 25 ms input included) is a reuse.
    assert _pid_file_names_process(1_025_000_000, written) is False
    for offset in list(range(-1_000_000_000, 200_000_001, 1_000_000)) + [one_tick - 1, one_tick, one_tick + 1, 2 * one_tick - 1, 2 * one_tick, 2 * one_tick + 1]:
        got = _pid_file_names_process(written + offset, written)
        assert got is (offset <= one_tick), offset
    assert _PID_REUSE_SLACK_NS == one_tick, "the slack covers the clock's lag and nothing more"


def _r17_sleeper():
    return subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def _r17_created_ns(pid):
    seen = []
    _end_pinned_process(pid, lambda created: seen.append(created) or False)
    assert len(seen) == 1
    return seen[0]


@pytest.mark.filterwarnings("ignore:fixture process")
def test_r19_b3_only_the_recorded_creation_time_names_the_fixtures_process_never_the_files_write_time(tmp_path):
    # Sol r18 blocker 3, its input: the process alive under the number was created 1 ms AFTER the pid file's last write, so it is a replacement. The one
    # clock tick (15.625 ms) of tolerance took it for the fixture's own and ended it. Replaces the live r17 B7 row, which pinned that tolerance. Swept:
    # the write time from an hour before the creation to an hour after it, for a file with no creation time and for one that names another process.
    child = _r17_sleeper()
    try:
        created = _r17_created_ns(child.pid)
        def text(ns):
            return datetime.fromtimestamp(ns // 1_000_000_000, timezone.utc).strftime("%Y-%m-%dT%H:%M:%S") + f".{ns % 1_000_000_000 // 100:07d}Z"
        assert _created_ns_from_utc_text(text(created)) == created
        pid_file = tmp_path / "child.pid"
        def cleanup(record, written):
            pid_file.write_text(record if isinstance(record, str) else json.dumps(record), encoding="ascii"); os.utime(pid_file, ns=(written, written))
            return _kill_fixture_pid(pid_file)
        ms = 1_000_000
        for offset in (-1 * ms, -3_600_000 * ms, -50 * ms, -16 * ms, -15 * ms, 0, 1 * ms, 50 * ms, 3_600_000 * ms):
            assert cleanup(str(child.pid), created + offset) is False, ("a number with no creation time beside it", offset)
            for off_by in (-1 * ms, -100, 100, 1 * ms):
                assert cleanup({"pid": child.pid, "createdUtc": text(created + off_by)}, created + offset) is False, (offset, off_by)
        assert child.poll() is None, "a replacement process must survive the cleanup"
        with pytest.warns(UserWarning, match="NOT TERMINATED: no recorded creation time"):
            cleanup(str(child.pid), created)
        assert cleanup({"pid": child.pid, "createdUtc": text(created)}, created - 3_600_000 * ms) is True, "the recorded process is ended, whenever the file was written"
        child.wait(timeout=30)
    finally:
        if child.poll() is None:
            child.kill()


def test_r17_hardening_a_failed_taskkill_is_reported_as_not_ended(tmp_path, monkeypatch):
    # Sol r15 hardening, its input: a nonzero taskkill result. The helper reported True whatever taskkill said.
    child = _r17_sleeper()
    real_run = subprocess.run
    try:
        monkeypatch.setattr(subprocess, "run", lambda args, **kw: subprocess.CompletedProcess(args, 1, b"", b"ERROR: Access is denied"))
        assert _end_pinned_process(child.pid, lambda created: True, tree=True) is False
        assert child.poll() is None
        monkeypatch.setattr(subprocess, "run", real_run)
        assert _end_pinned_process(child.pid, lambda created: True, tree=True) is True
        child.wait(timeout=30)
    finally:
        if child.poll() is None:
            child.kill()


def test_r17_hardening_an_impossible_calendar_date_reads_as_no_time_not_as_a_rolled_over_one():
    # Sol r15 hardening, its input: 2026-13-21T02:10:31.3058305Z raised ValueError; calendar.timegm also rolled 2026-02-30 over into March.
    # Differential: every (year, month 0..13, day 0..32) against datetime, the exact calendar oracle, for the years that matter (leap and not).
    import calendar
    assert _created_ns_from_utc_text("2026-13-21T02:10:31.3058305Z") is None
    assert _created_ns_from_utc_text("2026-02-30T19:59:00Z") is None
    for year in (1999, 2026, 2028, 2100):
        for month in range(0, 14):
            for day in range(0, 33):
                text = f"{year:04d}-{month:02d}-{day:02d}T23:59:59.9999999Z"
                try:
                    expected = calendar.timegm((year, month, day, 23, 59, 59)) * 1_000_000_000 + 999_999_900
                    datetime(year, month, day)
                except ValueError:
                    expected = None
                assert _created_ns_from_utc_text(text) == expected, text
